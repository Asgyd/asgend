/* TOML 1.0 subset reader/writer for ASGEND configuration (DECISIONS D-003).
 *
 * The document is converted into the same json-c object model that the JSON
 * configuration uses, so one validator serves both formats.
 * Supported: comments, bare/quoted/dotted keys, [tables], [[arrays of tables]],
 * basic/literal/multi-line strings, integers (dec/hex/oct/bin, '_'), floats,
 * booleans, arrays, inline tables. Date/time values are returned as strings.
 */
#include "runtime.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *text;
    size_t length;
    size_t pos;
    int line;
    int column;
    char *err;
    size_t err_size;
    bool failed;
} TomlParser;

__attribute__((format(printf, 2, 3)))
static void toml_fail(TomlParser *p, const char *format, ...) {
    if (p->failed) return;
    p->failed = true;
    if (!p->err || !p->err_size) return;
    int n = snprintf(p->err, p->err_size, "TOML %d:%d: ", p->line, p->column);
    if (n < 0 || (size_t)n >= p->err_size) return;
    va_list args;
    va_start(args, format);
    (void)vsnprintf(p->err + n, p->err_size - (size_t)n, format, args);
    va_end(args);
}

static int peek(const TomlParser *p) { return p->pos < p->length ? (unsigned char)p->text[p->pos] : -1; }
static int peek_at(const TomlParser *p, size_t offset) {
    return p->pos + offset < p->length ? (unsigned char)p->text[p->pos + offset] : -1;
}
static bool starts(const TomlParser *p, const char *s) {
    size_t n = strlen(s);
    return p->pos + n <= p->length && memcmp(p->text + p->pos, s, n) == 0;
}

static void advance(TomlParser *p, size_t n) {
    for (size_t i = 0; i < n && p->pos < p->length; ++i) {
        if (p->text[p->pos++] == '\n') { ++p->line; p->column = 1; } else ++p->column;
    }
}

static void skip_spaces(TomlParser *p) {
    while (peek(p) == ' ' || peek(p) == '\t') advance(p, 1);
}

static void skip_comment(TomlParser *p) {
    if (peek(p) != '#') return;
    while (peek(p) >= 0 && peek(p) != '\n') advance(p, 1);
}

/* Whitespace, comments and newlines (used between array items and statements). */
static void skip_blank(TomlParser *p) {
    for (;;) {
        skip_spaces(p);
        skip_comment(p);
        if (peek(p) == '\r' && peek_at(p, 1) == '\n') advance(p, 2);
        else if (peek(p) == '\n') advance(p, 1);
        else return;
    }
}

/* After a statement only a comment and the end of line are allowed. */
static void expect_line_end(TomlParser *p) {
    skip_spaces(p);
    skip_comment(p);
    if (peek(p) == '\r' && peek_at(p, 1) == '\n') advance(p, 2);
    else if (peek(p) == '\n') advance(p, 1);
    else if (peek(p) >= 0) toml_fail(p, "expected end of line");
}

/* ---- strings ------------------------------------------------------------ */

typedef struct {
    char *data;
    size_t length;
    size_t capacity;
} Text;

static bool text_put(Text *t, const char *bytes, size_t n) {
    if (t->length + n + 1 > t->capacity) {
        size_t capacity = t->capacity ? t->capacity * 2 : 64;
        while (capacity < t->length + n + 1) capacity *= 2;
        char *grown = realloc(t->data, capacity);
        if (!grown) return false;
        t->data = grown;
        t->capacity = capacity;
    }
    memcpy(t->data + t->length, bytes, n);
    t->length += n;
    t->data[t->length] = '\0';
    return true;
}

static bool text_codepoint(Text *t, unsigned long cp) {
    char buf[4];
    size_t n;
    if (cp < 0x80) { buf[0] = (char)cp; n = 1; }
    else if (cp < 0x800) { buf[0] = (char)(0xC0 | (cp >> 6)); buf[1] = (char)(0x80 | (cp & 0x3F)); n = 2; }
    else if (cp < 0x10000) {
        buf[0] = (char)(0xE0 | (cp >> 12)); buf[1] = (char)(0x80 | ((cp >> 6) & 0x3F)); buf[2] = (char)(0x80 | (cp & 0x3F)); n = 3;
    } else {
        buf[0] = (char)(0xF0 | (cp >> 18)); buf[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        buf[2] = (char)(0x80 | ((cp >> 6) & 0x3F)); buf[3] = (char)(0x80 | (cp & 0x3F)); n = 4;
    }
    return text_put(t, buf, n);
}

static bool parse_escape(TomlParser *p, Text *out) {
    advance(p, 1); /* backslash */
    int c = peek(p);
    static const char from[] = "btnfr\"\\", to[] = "\b\t\n\f\r\"\\";
    const char *hit = c > 0 ? strchr(from, c) : NULL;
    if (hit) { advance(p, 1); return text_put(out, &to[hit - from], 1); }
    if (c == 'u' || c == 'U') {
        size_t digits = c == 'u' ? 4 : 8;
        unsigned long cp = 0;
        advance(p, 1);
        for (size_t i = 0; i < digits; ++i) {
            int h = peek(p);
            if (!isxdigit(h)) { toml_fail(p, "invalid unicode escape"); return false; }
            cp = cp * 16 + (unsigned long)(isdigit(h) ? h - '0' : (tolower(h) - 'a' + 10));
            advance(p, 1);
        }
        if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) { toml_fail(p, "invalid unicode scalar"); return false; }
        return text_codepoint(out, cp);
    }
    toml_fail(p, "invalid escape sequence");
    return false;
}

/* Parses any of the four string forms; returns malloc'd UTF-8. */
static char *parse_string(TomlParser *p) {
    Text out = {0};
    bool literal = peek(p) == '\'';
    bool multiline = starts(p, literal ? "'''" : "\"\"\"");
    const char *close = literal ? (multiline ? "'''" : "'") : (multiline ? "\"\"\"" : "\"");
    advance(p, multiline ? 3 : 1);
    if (multiline) { /* a newline right after the opening delimiter is trimmed */
        if (peek(p) == '\r' && peek_at(p, 1) == '\n') advance(p, 2);
        else if (peek(p) == '\n') advance(p, 1);
    }
    (void)text_put(&out, "", 0);
    for (;;) {
        int c = peek(p);
        if (c < 0) { toml_fail(p, "unterminated string"); break; }
        if (starts(p, close)) {
            advance(p, strlen(close));
            /* up to two extra quotes may directly precede a multi-line closing delimiter */
            while (multiline && peek(p) == close[0] && out.length < SIZE_MAX) { (void)text_put(&out, close, 1); advance(p, 1); }
            return out.data;
        }
        if (!multiline && (c == '\n' || c == '\r')) { toml_fail(p, "newline in single-line string"); break; }
        if (!literal && c == '\\') {
            if (multiline) { /* line-ending backslash trims following whitespace */
                size_t look = p->pos + 1;
                while (look < p->length && (p->text[look] == ' ' || p->text[look] == '\t')) ++look;
                if (look < p->length && (p->text[look] == '\n' || p->text[look] == '\r')) {
                    advance(p, look - p->pos);
                    while (peek(p) == ' ' || peek(p) == '\t' || peek(p) == '\n' || peek(p) == '\r') advance(p, 1);
                    continue;
                }
            }
            if (!parse_escape(p, &out)) break;
            continue;
        }
        char byte = (char)c;
        if (!text_put(&out, &byte, 1)) { toml_fail(p, "out of memory"); break; }
        advance(p, 1);
    }
    free(out.data);
    return NULL;
}

/* ---- keys --------------------------------------------------------------- */

#define TOML_MAX_KEY_PARTS 16

typedef struct {
    char *parts[TOML_MAX_KEY_PARTS];
    size_t count;
} KeyPath;

static void key_free(KeyPath *key) {
    for (size_t i = 0; i < key->count; ++i) free(key->parts[i]);
    key->count = 0;
}

static bool is_bare_key_char(int c) { return isalnum(c) || c == '_' || c == '-'; }

static bool parse_key(TomlParser *p, KeyPath *key) {
    key->count = 0;
    for (;;) {
        skip_spaces(p);
        char *part = NULL;
        int c = peek(p);
        if (c == '"' || c == '\'') {
            if (starts(p, "\"\"\"") || starts(p, "'''")) { toml_fail(p, "multi-line strings are not valid keys"); return false; }
            part = parse_string(p);
        } else if (c >= 0 && is_bare_key_char(c)) {
            size_t start = p->pos;
            while (peek(p) >= 0 && is_bare_key_char(peek(p))) advance(p, 1);
            part = strndup(p->text + start, p->pos - start);
        } else {
            toml_fail(p, "expected a key");
        }
        if (!part) { key_free(key); return false; }
        if (key->count == TOML_MAX_KEY_PARTS) { free(part); key_free(key); toml_fail(p, "key is nested too deeply"); return false; }
        key->parts[key->count++] = part;
        skip_spaces(p);
        if (peek(p) != '.') return true;
        advance(p, 1);
    }
}

/* Descend (creating tables) through all but the last key part. */
static json_object *descend(TomlParser *p, json_object *table, const KeyPath *key, size_t depth) {
    for (size_t i = 0; i < depth; ++i) {
        json_object *next = NULL;
        if (json_object_object_get_ex(table, key->parts[i], &next)) {
            if (json_object_is_type(next, json_type_array) && json_object_array_length(next) > 0)
                next = json_object_array_get_idx(next, json_object_array_length(next) - 1);
            if (!json_object_is_type(next, json_type_object)) { toml_fail(p, "key '%s' is not a table", key->parts[i]); return NULL; }
        } else {
            next = json_object_new_object();
            json_object_object_add(table, key->parts[i], next);
        }
        table = next;
    }
    return table;
}

/* ---- values ------------------------------------------------------------- */

static json_object *parse_value(TomlParser *p);

static json_object *parse_array(TomlParser *p) {
    json_object *array = json_object_new_array();
    advance(p, 1);
    for (;;) {
        skip_blank(p);
        if (peek(p) == ']') { advance(p, 1); return array; }
        json_object *value = parse_value(p);
        if (!value) break;
        json_object_array_add(array, value);
        skip_blank(p);
        if (peek(p) == ',') { advance(p, 1); continue; }
        if (peek(p) == ']') { advance(p, 1); return array; }
        toml_fail(p, "expected ',' or ']' in array");
        break;
    }
    json_object_put(array);
    return NULL;
}

static bool assign(TomlParser *p, json_object *table, KeyPath *key, json_object *value);

static json_object *parse_inline_table(TomlParser *p) {
    json_object *table = json_object_new_object();
    advance(p, 1);
    skip_spaces(p);
    if (peek(p) == '}') { advance(p, 1); return table; }
    for (;;) {
        KeyPath key;
        if (!parse_key(p, &key)) break;
        skip_spaces(p);
        if (peek(p) != '=') { key_free(&key); toml_fail(p, "expected '=' in inline table"); break; }
        advance(p, 1);
        skip_spaces(p);
        json_object *value = parse_value(p);
        bool ok = value && assign(p, table, &key, value);
        key_free(&key);
        if (!ok) break;
        skip_spaces(p);
        if (peek(p) == ',') { advance(p, 1); continue; }
        if (peek(p) == '}') { advance(p, 1); return table; }
        toml_fail(p, "expected ',' or '}' in inline table");
        break;
    }
    json_object_put(table);
    return NULL;
}

static bool looks_like_datetime(const TomlParser *p) {
    const char *s = p->text + p->pos;
    size_t left = p->length - p->pos;
    return (left >= 10 && isdigit((unsigned char)s[0]) && isdigit((unsigned char)s[3]) && s[4] == '-') ||
           (left >= 8 && isdigit((unsigned char)s[0]) && isdigit((unsigned char)s[1]) && s[2] == ':');
}

static json_object *parse_number(TomlParser *p) {
    char digits[128];
    size_t n = 0, start = p->pos;
    while (peek(p) >= 0 && (isalnum(peek(p)) || strchr("+-._", peek(p)))) {
        if (peek(p) != '_') {
            if (n + 1 >= sizeof(digits)) { toml_fail(p, "number is too long"); return NULL; }
            digits[n++] = (char)peek(p);
        } else if (p->pos == start || !isxdigit(peek_at(p, 1)) || !isxdigit((unsigned char)p->text[p->pos - 1])) {
            toml_fail(p, "'_' must be between digits");
            return NULL;
        }
        advance(p, 1);
    }
    digits[n] = '\0';
    if (!strcmp(digits, "inf") || !strcmp(digits, "+inf") || !strcmp(digits, "-inf") ||
        !strcmp(digits, "nan") || !strcmp(digits, "+nan") || !strcmp(digits, "-nan")) {
        toml_fail(p, "inf/nan are not supported in configuration");
        return NULL;
    }
    char *end = NULL;
    errno = 0;
    int base = 10;
    const char *body = digits;
    if (digits[0] == '0' && digits[1] && strchr("xob", digits[1])) {
        base = digits[1] == 'x' ? 16 : digits[1] == 'o' ? 8 : 2;
        body = digits + 2;
    }
    bool is_float = base == 10 && strpbrk(digits, ".eE") != NULL;
    if (is_float) {
        double value = strtod(digits, &end);
        if (errno || !end || *end || !isfinite(value)) { toml_fail(p, "invalid float '%s'", digits); return NULL; }
        return json_object_new_double(value);
    }
    long long value = strtoll(body, &end, base);
    if (errno || !end || *end || end == body) { toml_fail(p, "invalid integer '%s'", digits); return NULL; }
    if (base == 10 && digits[0] == '0' && digits[1]) { toml_fail(p, "leading zeros are not allowed"); return NULL; }
    return json_object_new_int64(value);
}

static json_object *parse_value(TomlParser *p) {
    int c = peek(p);
    if (c == '"' || c == '\'') {
        char *s = parse_string(p);
        if (!s) return NULL;
        json_object *value = json_object_new_string(s);
        free(s);
        return value;
    }
    if (c == '[') return parse_array(p);
    if (c == '{') return parse_inline_table(p);
    if (starts(p, "true") && !is_bare_key_char(peek_at(p, 4))) { advance(p, 4); return json_object_new_boolean(1); }
    if (starts(p, "false") && !is_bare_key_char(peek_at(p, 5))) { advance(p, 5); return json_object_new_boolean(0); }
    if (looks_like_datetime(p)) {
        size_t start = p->pos;
        while (peek(p) >= 0 && (isalnum(peek(p)) || strchr("-:.+ ", peek(p)))) {
            if (peek(p) == ' ' && !(isdigit(peek_at(p, 1)))) break;
            advance(p, 1);
        }
        return json_object_new_string_len(p->text + start, (int)(p->pos - start));
    }
    if (c >= 0 && (isdigit(c) || c == '+' || c == '-' || c == 'i' || c == 'n')) return parse_number(p);
    toml_fail(p, "expected a value");
    return NULL;
}

/* table[key] = value, creating intermediate tables; duplicate keys are errors. */
static bool assign(TomlParser *p, json_object *table, KeyPath *key, json_object *value) {
    json_object *target = descend(p, table, key, key->count - 1);
    const char *last = key->parts[key->count - 1];
    if (!target || json_object_object_get_ex(target, last, NULL)) {
        if (target) toml_fail(p, "duplicate key '%s'", last);
        json_object_put(value);
        return false;
    }
    json_object_object_add(target, last, value);
    return true;
}

/* [a.b] or [[a.b]] header; returns the table that following keys fill. */
static json_object *parse_header(TomlParser *p, json_object *root) {
    bool array = starts(p, "[[");
    advance(p, array ? 2 : 1);
    KeyPath key;
    if (!parse_key(p, &key)) return NULL;
    skip_spaces(p);
    if (!starts(p, array ? "]]" : "]")) { key_free(&key); toml_fail(p, "unterminated table header"); return NULL; }
    advance(p, array ? 2 : 1);
    json_object *parent = descend(p, root, &key, key.count - 1);
    json_object *table = NULL;
    const char *last = key.parts[key.count - 1];
    if (parent) {
        json_object *existing = NULL;
        bool exists = json_object_object_get_ex(parent, last, &existing);
        if (array) {
            if (!exists) { existing = json_object_new_array(); json_object_object_add(parent, last, existing); }
            if (!json_object_is_type(existing, json_type_array)) toml_fail(p, "'%s' is not an array of tables", last);
            else { table = json_object_new_object(); json_object_array_add(existing, table); }
        } else if (exists) {
            if (json_object_is_type(existing, json_type_object)) table = existing;
            else toml_fail(p, "'%s' is already defined as a value", last);
        } else {
            table = json_object_new_object();
            json_object_object_add(parent, last, table);
        }
    }
    key_free(&key);
    if (table) expect_line_end(p);
    return p->failed ? NULL : table;
}

json_object *toml_parse(const char *text, size_t length, char *err, size_t err_size) {
    TomlParser p = {.text = text, .length = length, .line = 1, .column = 1, .err = err, .err_size = err_size};
    if (err && err_size) err[0] = '\0';
    if (length >= 3 && memcmp(text, "\xEF\xBB\xBF", 3) == 0) p.pos = 3;
    json_object *root = json_object_new_object();
    json_object *current = root;
    while (!p.failed) {
        skip_blank(&p);
        if (peek(&p) < 0) break;
        if (peek(&p) == '[') {
            current = parse_header(&p, root);
            continue;
        }
        KeyPath key;
        if (!parse_key(&p, &key)) break;
        skip_spaces(&p);
        if (peek(&p) != '=') { key_free(&key); toml_fail(&p, "expected '=' after key"); break; }
        advance(&p, 1);
        skip_spaces(&p);
        json_object *value = parse_value(&p);
        bool ok = value && assign(&p, current, &key, value);
        key_free(&key);
        if (ok) expect_line_end(&p);
    }
    if (p.failed) { json_object_put(root); return NULL; }
    return root;
}

/* ---- writer ------------------------------------------------------------- */

static bool bare_key(const char *key) {
    if (!*key) return false;
    for (const char *c = key; *c; ++c) if (!is_bare_key_char((unsigned char)*c)) return false;
    return true;
}

static void put_string(Text *out, const char *s) {
    (void)text_put(out, "\"", 1);
    for (const unsigned char *c = (const unsigned char *)s; *c; ++c) {
        char esc[8];
        if (*c == '"' || *c == '\\') { esc[0] = '\\'; esc[1] = (char)*c; (void)text_put(out, esc, 2); }
        else if (*c == '\n') (void)text_put(out, "\\n", 2);
        else if (*c == '\t') (void)text_put(out, "\\t", 2);
        else if (*c == '\r') (void)text_put(out, "\\r", 2);
        else if (*c < 0x20 || *c == 0x7F) { (void)snprintf(esc, sizeof(esc), "\\u%04X", *c); (void)text_put(out, esc, 6); }
        else (void)text_put(out, (const char *)c, 1);
    }
    (void)text_put(out, "\"", 1);
}

static void put_key(Text *out, const char *key) {
    if (bare_key(key)) (void)text_put(out, key, strlen(key));
    else put_string(out, key);
}

static void put_inline(Text *out, json_object *value) {
    switch (json_object_get_type(value)) {
        case json_type_boolean: (void)text_put(out, json_object_get_boolean(value) ? "true" : "false", json_object_get_boolean(value) ? 4 : 5); break;
        case json_type_int: { char n[32]; (void)snprintf(n, sizeof(n), "%lld", (long long)json_object_get_int64(value)); (void)text_put(out, n, strlen(n)); break; }
        case json_type_double: {
            char n[64];
            (void)snprintf(n, sizeof(n), "%.17g", json_object_get_double(value));
            if (!strpbrk(n, ".eE")) strcat(n, ".0");
            (void)text_put(out, n, strlen(n));
            break;
        }
        case json_type_string: put_string(out, json_object_get_string(value)); break;
        case json_type_array:
            (void)text_put(out, "[", 1);
            for (size_t i = 0; i < json_object_array_length(value); ++i) {
                if (i) (void)text_put(out, ", ", 2);
                put_inline(out, json_object_array_get_idx(value, i));
            }
            (void)text_put(out, "]", 1);
            break;
        case json_type_object: {
            (void)text_put(out, "{", 1);
            bool first = true;
            json_object_object_foreach(value, key, child) {
                if (!child) continue;
                if (!first) (void)text_put(out, ", ", 2);
                first = false;
                put_key(out, key);
                (void)text_put(out, " = ", 3);
                put_inline(out, child);
            }
            (void)text_put(out, "}", 1);
            break;
        }
        default: break; /* null has no TOML form; callers skip it */
    }
}

static bool is_table_array(json_object *value) {
    if (!json_object_is_type(value, json_type_array) || json_object_array_length(value) == 0) return false;
    for (size_t i = 0; i < json_object_array_length(value); ++i)
        if (!json_object_is_type(json_object_array_get_idx(value, i), json_type_object)) return false;
    return true;
}

static void put_path(Text *out, const char *prefix, const char *key) {
    if (prefix && *prefix) { (void)text_put(out, prefix, strlen(prefix)); (void)text_put(out, ".", 1); }
    put_key(out, key);
}

static void put_table(Text *out, json_object *table, const char *prefix);

static void put_table_body(Text *out, json_object *table) {
    json_object_object_foreach(table, key, value) {
        if (!value || json_object_is_type(value, json_type_object) || is_table_array(value)) continue;
        put_key(out, key);
        (void)text_put(out, " = ", 3);
        put_inline(out, value);
        (void)text_put(out, "\n", 1);
    }
}

static void put_table(Text *out, json_object *table, const char *prefix) {
    json_object_object_foreach(table, key, value) {
        if (!value) continue;
        Text path = {0};
        (void)text_put(&path, "", 0);
        put_path(&path, prefix, key);
        if (json_object_is_type(value, json_type_object)) {
            (void)text_put(out, "\n[", 2);
            (void)text_put(out, path.data, path.length);
            (void)text_put(out, "]\n", 2);
            put_table_body(out, value);
            put_table(out, value, path.data);
        } else if (is_table_array(value)) {
            for (size_t i = 0; i < json_object_array_length(value); ++i) {
                json_object *item = json_object_array_get_idx(value, i);
                (void)text_put(out, "\n[[", 3);
                (void)text_put(out, path.data, path.length);
                (void)text_put(out, "]]\n", 3);
                put_table_body(out, item);
                put_table(out, item, path.data);
            }
        }
        free(path.data);
    }
}

char *toml_serialize(json_object *root) {
    if (!json_object_is_type(root, json_type_object)) return NULL;
    Text out = {0};
    (void)text_put(&out, "", 0);
    put_table_body(&out, root);
    put_table(&out, root, "");
    return out.data;
}

/* ---- documents ---------------------------------------------------------- */

static bool has_toml_extension(const char *path) {
    size_t n = strlen(path);
    return n > 5 && strcmp(path + n - 5, ".toml") == 0;
}

json_object *config_document_read(const char *path, char *err, size_t err_size) {
    if (err && err_size) err[0] = '\0';
    if (!path || !*path) return NULL;
    if (!has_toml_extension(path)) {
        json_object *doc = json_object_from_file(path);
        if (!doc && err && err_size) (void)snprintf(err, err_size, "cannot read JSON document %s", path);
        return doc;
    }
    FILE *file = fopen(path, "rb");
    if (!file) {
        if (err && err_size) (void)snprintf(err, err_size, "cannot open %s: %s", path, strerror(errno));
        return NULL;
    }
    Text text = {0};
    char chunk[8192];
    size_t got;
    bool too_large = false;
    while ((got = fread(chunk, 1, sizeof(chunk), file)) > 0) {
        if (text.length + got > 4U * 1024U * 1024U) { too_large = true; break; }
        if (!text_put(&text, chunk, got)) break;
    }
    fclose(file);
    json_object *doc = NULL;
    char parse_err[512] = "";
    if (too_large) (void)snprintf(parse_err, sizeof(parse_err), "file exceeds 4 MiB");
    else doc = toml_parse(text.data ? text.data : "", text.length, parse_err, sizeof(parse_err));
    free(text.data);
    if (!doc && err && err_size) (void)snprintf(err, err_size, "%s: %s", path, parse_err);
    return doc;
}

char *config_document_serialize(const char *path, json_object *doc) {
    if (path && has_toml_extension(path)) return toml_serialize(doc);
    const char *json = json_object_to_json_string_ext(doc, JSON_C_TO_STRING_PRETTY | JSON_C_TO_STRING_NOSLASHESCAPE);
    return json ? strdup(json) : NULL;
}
