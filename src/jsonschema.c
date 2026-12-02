/* JSON Schema subset validator. See include/jsonschema.h. */
#include "jsonschema.h"

#include <math.h>
#include <regex.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_DEPTH 64

typedef struct {
    json_object *root;
    SchemaErrors *errors;
    int depth;
} Ctx;

__attribute__((format(printf, 4, 5)))
static void add_error(Ctx *ctx, const char *path, const char *hint, const char *fmt, ...) {
    SchemaErrors *e = ctx->errors;
    size_t limit = e->limit ? e->limit : 32;
    if (e->count >= limit) return;
    if (e->count == e->capacity) {
        size_t cap = e->capacity ? e->capacity * 2 : 8;
        SchemaError *grown = realloc(e->items, cap * sizeof(*grown));
        if (!grown) return;
        e->items = grown;
        e->capacity = cap;
    }
    SchemaError *item = &e->items[e->count++];
    (void)snprintf(item->path, sizeof(item->path), "%s", path);
    va_list args;
    va_start(args, fmt);
    (void)vsnprintf(item->message, sizeof(item->message), fmt, args);
    va_end(args);
    (void)snprintf(item->hint, sizeof(item->hint), "%s", hint ? hint : "");
}

static const char *type_name(json_object *v) {
    switch (json_object_get_type(v)) {
        case json_type_null: return "null";
        case json_type_boolean: return "boolean";
        case json_type_int: return "integer";
        case json_type_double: return "number";
        case json_type_string: return "string";
        case json_type_array: return "array";
        case json_type_object: return "object";
    }
    return "unknown";
}

static bool type_matches(json_object *v, const char *t) {
    enum json_type jt = json_object_get_type(v);
    if (!strcmp(t, "null")) return jt == json_type_null;
    if (!strcmp(t, "boolean")) return jt == json_type_boolean;
    if (!strcmp(t, "string")) return jt == json_type_string;
    if (!strcmp(t, "array")) return jt == json_type_array;
    if (!strcmp(t, "object")) return jt == json_type_object;
    if (!strcmp(t, "number")) return jt == json_type_int || jt == json_type_double;
    if (!strcmp(t, "integer")) {
        if (jt == json_type_int) return true;
        if (jt != json_type_double) return false;
        double d = json_object_get_double(v);
        return isfinite(d) && floor(d) == d;
    }
    return false;
}

static bool equal(json_object *a, json_object *b) {
    enum json_type ta = json_object_get_type(a), tb = json_object_get_type(b);
    bool na = ta == json_type_int || ta == json_type_double, nb = tb == json_type_int || tb == json_type_double;
    if (na && nb) return json_object_get_double(a) == json_object_get_double(b);
    return json_object_equal(a, b) != 0;
}

static size_t utf8_length(const char *s) {
    size_t n = 0;
    for (; *s; ++s) if (((unsigned char)*s & 0xC0) != 0x80) ++n;
    return n;
}

/* path + "/" + escaped token (RFC 6901). */
static void child_path(char *out, size_t cap, const char *path, const char *token) {
    size_t used = (size_t)snprintf(out, cap, "%s/", path);
    for (const char *p = token; *p && used + 3 < cap; ++p) {
        if (*p == '~') { out[used++] = '~'; out[used++] = '0'; }
        else if (*p == '/') { out[used++] = '~'; out[used++] = '1'; }
        else out[used++] = *p;
    }
    if (used >= cap) used = cap - 1;
    out[used] = '\0';
}

static struct { char id[160]; json_object *doc; } documents[8];

int schema_register_document(const char *id, json_object *doc) {
    size_t slot = 8;
    for (size_t i = 0; i < 8; ++i) {
        if (documents[i].doc && !strcmp(documents[i].id, id)) { slot = i; break; }
        if (!documents[i].doc && slot == 8) slot = i;
    }
    if (slot == 8 || strlen(id) >= sizeof(documents[0].id)) return -1;
    (void)snprintf(documents[slot].id, sizeof(documents[slot].id), "%s", id);
    documents[slot].doc = doc;
    return 0;
}

json_object *schema_resolve(json_object *root, const char *ref) {
    if (ref && ref[0] != '#') {
        const char *hash = strchr(ref, '#');
        size_t id_len = hash ? (size_t)(hash - ref) : strlen(ref);
        for (size_t i = 0; i < 8; ++i)
            if (documents[i].doc && strlen(documents[i].id) == id_len && !strncmp(documents[i].id, ref, id_len))
                return schema_resolve(documents[i].doc, hash ? hash : "#");
        return NULL;
    }
    if (!root || !ref || ref[0] != '#') return NULL;
    json_object *node = root;
    const char *p = ref + 1;
    while (*p == '/') {
        ++p;
        char token[128];
        size_t n = 0;
        while (*p && *p != '/' && n + 1 < sizeof(token)) {
            if (p[0] == '~' && p[1] == '0') { token[n++] = '~'; p += 2; }
            else if (p[0] == '~' && p[1] == '1') { token[n++] = '/'; p += 2; }
            else token[n++] = *p++;
        }
        token[n] = '\0';
        json_object *next = NULL;
        if (json_object_is_type(node, json_type_object)) {
            if (!json_object_object_get_ex(node, token, &next)) return NULL;
        } else if (json_object_is_type(node, json_type_array)) {
            char *end = NULL;
            long index = strtol(token, &end, 10);
            if (*end || index < 0 || (size_t)index >= json_object_array_length(node)) return NULL;
            next = json_object_array_get_idx(node, (size_t)index);
        } else return NULL;
        node = next;
    }
    return *p ? NULL : node;
}

static void validate(Ctx *ctx, json_object *schema, json_object *v, const char *path, const char *hint);

static size_t validate_into(Ctx *ctx, json_object *schema, json_object *v, const char *path, const char *hint, SchemaErrors *into) {
    SchemaErrors *saved = ctx->errors;
    into->limit = 16;
    ctx->errors = into;
    validate(ctx, schema, v, path, hint);
    ctx->errors = saved;
    return into->count;
}

static void validate(Ctx *ctx, json_object *schema, json_object *v, const char *path, const char *inherited_hint) {
    if (json_object_is_type(schema, json_type_boolean)) {
        if (!json_object_get_boolean(schema)) add_error(ctx, path, inherited_hint, "value is not allowed here");
        return;
    }
    if (!json_object_is_type(schema, json_type_object)) return;
    if (++ctx->depth > MAX_DEPTH) { add_error(ctx, path, NULL, "schema nesting is too deep"); --ctx->depth; return; }
    json_object *kw = NULL;
    const char *hint = json_object_object_get_ex(schema, "x-hint", &kw) ? json_object_get_string(kw) : inherited_hint;

    if (json_object_object_get_ex(schema, "$ref", &kw)) {
        const char *ref = json_object_get_string(kw);
        json_object *target = schema_resolve(ctx->root, ref);
        if (!target) add_error(ctx, path, hint, "unresolvable schema reference %s", ref);
        else if (ref[0] != '#') {
            /* Inside another document, its own "#/..." references apply. */
            json_object *saved_root = ctx->root;
            const char *hash = strchr(ref, '#');
            size_t id_len = hash ? (size_t)(hash - ref) : strlen(ref);
            for (size_t i = 0; i < 8; ++i)
                if (documents[i].doc && strlen(documents[i].id) == id_len && !strncmp(documents[i].id, ref, id_len))
                    ctx->root = documents[i].doc;
            validate(ctx, target, v, path, hint);
            ctx->root = saved_root;
        } else validate(ctx, target, v, path, hint);
    }

    if (json_object_object_get_ex(schema, "type", &kw)) {
        bool ok = false;
        char wanted[128] = "";
        if (json_object_is_type(kw, json_type_string)) {
            ok = type_matches(v, json_object_get_string(kw));
            (void)snprintf(wanted, sizeof(wanted), "%s", json_object_get_string(kw));
        } else if (json_object_is_type(kw, json_type_array)) {
            size_t used = 0;
            for (size_t i = 0; i < json_object_array_length(kw); ++i) {
                const char *t = json_object_get_string(json_object_array_get_idx(kw, i));
                ok = ok || type_matches(v, t);
                int n = snprintf(wanted + used, sizeof(wanted) - used, "%s%s", i ? " or " : "", t);
                if (n > 0 && (size_t)n < sizeof(wanted) - used) used += (size_t)n;
            }
        }
        if (!ok) {
            add_error(ctx, path, hint, "expected %s, got %s", wanted, type_name(v));
            --ctx->depth;
            return;
        }
    }
    if (json_object_object_get_ex(schema, "const", &kw) && !equal(kw, v))
        add_error(ctx, path, hint, "must be %s", json_object_to_json_string_ext(kw, JSON_C_TO_STRING_PLAIN));
    if (json_object_object_get_ex(schema, "enum", &kw) && json_object_is_type(kw, json_type_array)) {
        bool found = false;
        for (size_t i = 0; i < json_object_array_length(kw) && !found; ++i) found = equal(json_object_array_get_idx(kw, i), v);
        if (!found) {
            const char *list = json_object_to_json_string_ext(kw, JSON_C_TO_STRING_PLAIN);
            add_error(ctx, path, hint, "must be one of %.200s", list);
        }
    }

    enum json_type jt = json_object_get_type(v);
    if (jt == json_type_string) {
        const char *s = json_object_get_string(v);
        size_t len = utf8_length(s);
        char limit[32];
        if (json_object_object_get_ex(schema, "minLength", &kw) && len < (size_t)json_object_get_int64(kw)) {
            (void)snprintf(limit, sizeof(limit), "%lld", (long long)json_object_get_int64(kw));
            add_error(ctx, path, hint, "must be at least %s characters long", limit);
        }
        if (json_object_object_get_ex(schema, "maxLength", &kw) && len > (size_t)json_object_get_int64(kw)) {
            (void)snprintf(limit, sizeof(limit), "%lld", (long long)json_object_get_int64(kw));
            add_error(ctx, path, hint, "must be at most %s characters long", limit);
        }
        if (json_object_object_get_ex(schema, "pattern", &kw)) {
            regex_t re;
            if (regcomp(&re, json_object_get_string(kw), REG_EXTENDED | REG_NOSUB) == 0) {
                if (regexec(&re, s, 0, NULL, 0) != 0)
                    add_error(ctx, path, hint, "must match the pattern %.200s", json_object_get_string(kw));
                regfree(&re);
            }
        }
    }
    if (jt == json_type_int || jt == json_type_double) {
        double d = json_object_get_double(v);
        char limit[48];
        if (json_object_object_get_ex(schema, "minimum", &kw) && d < json_object_get_double(kw)) {
            (void)snprintf(limit, sizeof(limit), "%g", json_object_get_double(kw));
            add_error(ctx, path, hint, "must be >= %s", limit);
        }
        if (json_object_object_get_ex(schema, "maximum", &kw) && d > json_object_get_double(kw)) {
            (void)snprintf(limit, sizeof(limit), "%g", json_object_get_double(kw));
            add_error(ctx, path, hint, "must be <= %s", limit);
        }
    }
    if (jt == json_type_array) {
        size_t n = json_object_array_length(v);
        char limit[32];
        if (json_object_object_get_ex(schema, "minItems", &kw) && n < (size_t)json_object_get_int64(kw)) {
            (void)snprintf(limit, sizeof(limit), "%lld", (long long)json_object_get_int64(kw));
            add_error(ctx, path, hint, "must have at least %s items", limit);
        }
        if (json_object_object_get_ex(schema, "maxItems", &kw) && n > (size_t)json_object_get_int64(kw)) {
            (void)snprintf(limit, sizeof(limit), "%lld", (long long)json_object_get_int64(kw));
            add_error(ctx, path, hint, "must have at most %s items", limit);
        }
        if (json_object_object_get_ex(schema, "uniqueItems", &kw) && json_object_get_boolean(kw)) {
            for (size_t i = 0; i < n; ++i)
                for (size_t j = i + 1; j < n; ++j)
                    if (equal(json_object_array_get_idx(v, i), json_object_array_get_idx(v, j))) {
                        add_error(ctx, path, hint, "items must be unique (duplicate %.200s)",
                                  json_object_to_json_string_ext(json_object_array_get_idx(v, j), JSON_C_TO_STRING_PLAIN));
                        i = n;
                        break;
                    }
        }
        if (json_object_object_get_ex(schema, "items", &kw)) {
            for (size_t i = 0; i < n; ++i) {
                char index[24], item[300];
                (void)snprintf(index, sizeof(index), "%zu", i);
                child_path(item, sizeof(item), path, index);
                validate(ctx, kw, json_object_array_get_idx(v, i), item, hint);
            }
        }
    }
    if (jt == json_type_object) {
        json_object *props = NULL, *additional = NULL;
        size_t member_count = (size_t)json_object_object_length(v);
        char limit[32];
        if (json_object_object_get_ex(schema, "minProperties", &kw) && member_count < (size_t)json_object_get_int64(kw)) {
            (void)snprintf(limit, sizeof(limit), "%lld", (long long)json_object_get_int64(kw));
            add_error(ctx, path, hint, "must have at least %s properties", limit);
        }
        if (json_object_object_get_ex(schema, "maxProperties", &kw) && member_count > (size_t)json_object_get_int64(kw)) {
            (void)snprintf(limit, sizeof(limit), "%lld", (long long)json_object_get_int64(kw));
            add_error(ctx, path, hint, "must have at most %s properties", limit);
        }
        (void)json_object_object_get_ex(schema, "properties", &props);
        if (json_object_object_get_ex(schema, "required", &kw) && json_object_is_type(kw, json_type_array)) {
            for (size_t i = 0; i < json_object_array_length(kw); ++i) {
                const char *key = json_object_get_string(json_object_array_get_idx(kw, i));
                if (!json_object_object_get_ex(v, key, NULL)) {
                    json_object *prop = props ? json_object_object_get(props, key) : NULL, *prop_hint = NULL;
                    const char *h = prop && json_object_object_get_ex(prop, "x-hint", &prop_hint) ? json_object_get_string(prop_hint) : hint;
                    add_error(ctx, path, h, "missing required property \"%s\"", key);
                }
            }
        }
        bool have_additional = json_object_object_get_ex(schema, "additionalProperties", &additional);
        json_object_object_foreach(v, key, value) {
            char item[300];
            child_path(item, sizeof(item), path, key);
            json_object *prop = props ? json_object_object_get(props, key) : NULL;
            if (prop) validate(ctx, prop, value, item, hint);
            else if (have_additional) {
                if (json_object_is_type(additional, json_type_boolean) && !json_object_get_boolean(additional))
                    add_error(ctx, item, hint, "unknown property \"%s\"", key);
                else validate(ctx, additional, value, item, hint);
            }
        }
    }

    if (json_object_object_get_ex(schema, "allOf", &kw) && json_object_is_type(kw, json_type_array))
        for (size_t i = 0; i < json_object_array_length(kw); ++i) validate(ctx, json_object_array_get_idx(kw, i), v, path, hint);
    bool any = json_object_object_get_ex(schema, "anyOf", &kw) && json_object_is_type(kw, json_type_array);
    json_object *one_of = NULL;
    bool one = json_object_object_get_ex(schema, "oneOf", &one_of) && json_object_is_type(one_of, json_type_array);
    for (int pass = 0; pass < 2; ++pass) {
        json_object *branches = pass == 0 ? (any ? kw : NULL) : (one ? one_of : NULL);
        if (!branches) continue;
        size_t matches = 0, best_count = (size_t)-1;
        SchemaErrors best = {0};
        for (size_t i = 0; i < json_object_array_length(branches); ++i) {
            SchemaErrors branch = {0};
            size_t count = validate_into(ctx, json_object_array_get_idx(branches, i), v, path, hint, &branch);
            if (count == 0) ++matches;
            if (count && count < best_count) { schema_errors_free(&best); best = branch; best_count = count; }
            else schema_errors_free(&branch);
        }
        if (matches == 0) {
            /* Report the branch that came closest: its errors are the useful ones. */
            for (size_t i = 0; i < best.count; ++i)
                add_error(ctx, best.items[i].path, best.items[i].hint[0] ? best.items[i].hint : NULL, "%s", best.items[i].message);
            if (!best.count) add_error(ctx, path, hint, "does not match any allowed form");
        } else if (pass == 1 && matches > 1) {
            add_error(ctx, path, hint, "matches more than one allowed form");
        }
        schema_errors_free(&best);
    }
    --ctx->depth;
}

size_t schema_validate(json_object *root, json_object *schema, json_object *instance, SchemaErrors *errors) {
    Ctx ctx = {.root = root ? root : schema, .errors = errors, .depth = 0};
    size_t before = errors->count;
    validate(&ctx, schema, instance, "", NULL);
    return errors->count - before;
}

void schema_errors_free(SchemaErrors *errors) {
    if (!errors) return;
    free(errors->items);
    errors->items = NULL;
    errors->count = errors->capacity = 0;
}

bool schema_check(json_object *root, json_object *schema, json_object *instance, char *why, size_t why_size) {
    SchemaErrors errors = {.limit = 1};
    bool ok = schema_validate(root, schema, instance, &errors) == 0;
    if (!ok && why && why_size)
        (void)snprintf(why, why_size, "%s%s%s", errors.items[0].path[0] ? errors.items[0].path : "(root)", ": ", errors.items[0].message);
    schema_errors_free(&errors);
    return ok;
}
