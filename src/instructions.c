/* Instruction templates and validated decision-model calls (spec §4.3). */
#include "orchestration.h"
#include "instruction_templates.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define INSTRUCTION_MAX_BYTES (256U * 1024U)

static void set_error(char *dst, size_t cap, const char *message) {
    if (dst && cap) (void)snprintf(dst, cap, "%s", message);
}

static const char *embedded_instruction(const char *name) {
    for (const EmbeddedFile *f = EMBEDDED_INSTRUCTIONS; f->path; ++f)
        if (strcmp(f->path, name) == 0) return f->data;
    return NULL;
}

/* Create parent directories of `relative` below `base`. */
static int make_parents(const char *base, const char *relative) {
    char path[AO_MAX_PATH];
    if (snprintf(path, sizeof(path), "%s/%s", base, relative) >= (int)sizeof(path)) return -1;
    char *slash = strrchr(path, '/');
    if (!slash) return 0;
    *slash = '\0';
    return path_mkdirs(path, 0700);
}

static int write_new_file(const char *path, const char *data) {
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return errno == EEXIST ? 0 : -1;
    size_t length = strlen(data), offset = 0;
    while (offset < length) {
        ssize_t n = write(fd, data + offset, length - offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { (void)close(fd); (void)unlink(path); return -1; }
        offset += (size_t)n;
    }
    if (fsync(fd) != 0 || close(fd) != 0) { (void)unlink(path); return -1; }
    return 0;
}

int instructions_seed(Runtime *rt, char *err, size_t err_size) {
    if (!rt || !rt->config.instructions_dir[0]) { set_error(err, err_size, "instructions directory is not configured"); return -1; }
    return instructions_seed_dir(rt->config.instructions_dir, err, err_size);
}

int instructions_seed_dir(const char *dir, char *err, size_t err_size) {
    if (path_mkdirs(dir, 0700) != 0) {
        if (err && err_size) (void)snprintf(err, err_size, "cannot create %s: %s", dir, strerror(errno));
        return -1;
    }
    for (const EmbeddedFile *f = EMBEDDED_INSTRUCTIONS; f->path; ++f) {
        char path[AO_MAX_PATH];
        if (snprintf(path, sizeof(path), "%s/%s", dir, f->path) >= (int)sizeof(path)) {
            set_error(err, err_size, "instruction path is too long"); return -1;
        }
        struct stat st;
        if (lstat(path, &st) == 0) {
            if (!S_ISREG(st.st_mode)) {
                if (err && err_size) (void)snprintf(err, err_size, "instruction must be a regular non-symlink file: %s", path);
                return -1;
            }
            continue; /* never overwrite the user's edits */
        }
        if (make_parents(dir, f->path) != 0 || write_new_file(path, f->data) != 0) {
            if (err && err_size) (void)snprintf(err, err_size, "cannot seed instruction %s: %s", path, strerror(errno));
            return -1;
        }
    }
    return 0;
}

static char *read_regular_file(const char *path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 || (uintmax_t)st.st_size > INSTRUCTION_MAX_BYTES) {
        (void)close(fd); return NULL;
    }
    char *data = malloc((size_t)st.st_size + 1);
    size_t used = 0;
    while (data && used < (size_t)st.st_size) {
        ssize_t n = read(fd, data + used, (size_t)st.st_size - used);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        used += (size_t)n;
    }
    (void)close(fd);
    if (!data) return NULL;
    data[used] = '\0';
    return data;
}

char *instructions_load(Runtime *rt, const char *name) {
    if (!name || !*name || strstr(name, "..")) return NULL;
    if (rt && rt->config.instructions_dir[0]) {
        char path[AO_MAX_PATH];
        if (snprintf(path, sizeof(path), "%s/%s", rt->config.instructions_dir, name) < (int)sizeof(path)) {
            char *text = read_regular_file(path);
            if (text) return text;
        }
    }
    const char *builtin = embedded_instruction(name);
    return builtin ? string_duplicate(builtin) : NULL;
}

char *template_render(const char *text, const char *const *keys, const char *const *values, size_t count) {
    if (!text) return NULL;
    size_t cap = strlen(text) + 1;
    /* Each placeholder may expand once per occurrence; size the buffer exactly. */
    for (const char *p = strstr(text, "{{"); p; p = strstr(p + 2, "{{"))
        for (size_t i = 0; i < count; ++i) {
            size_t klen = strlen(keys[i]);
            if (strncmp(p + 2, keys[i], klen) == 0 && strncmp(p + 2 + klen, "}}", 2) == 0)
                cap += strlen(values[i] ? values[i] : "");
        }
    char *out = malloc(cap);
    if (!out) return NULL;
    size_t used = 0;
    const char *p = text;
    while (*p) {
        bool replaced = false;
        if (p[0] == '{' && p[1] == '{') {
            for (size_t i = 0; i < count; ++i) {
                size_t klen = strlen(keys[i]);
                if (strncmp(p + 2, keys[i], klen) == 0 && strncmp(p + 2 + klen, "}}", 2) == 0) {
                    const char *value = values[i] ? values[i] : "";
                    size_t vlen = strlen(value);
                    memcpy(out + used, value, vlen);
                    used += vlen;
                    p += klen + 4;
                    replaced = true;
                    break;
                }
            }
        }
        if (!replaced) out[used++] = *p++;
    }
    out[used] = '\0';
    return out;
}

static json_object *parse_whole_object(const char *text, size_t length) {
    if (!text || length == 0 || length > INT_MAX) return NULL;
    json_tokener *tok = json_tokener_new();
    if (!tok) return NULL;
    json_object *parsed = json_tokener_parse_ex(tok, text, (int)length);
    bool ok = json_tokener_get_error(tok) == json_tokener_success && parsed;
    size_t end = (size_t)json_tokener_get_parse_end(tok);
    json_tokener_free(tok);
    while (ok && end < length && (text[end] == ' ' || text[end] == '\t' || text[end] == '\r' || text[end] == '\n')) ++end;
    if (!ok || end != length || !json_object_is_type(parsed, json_type_object)) {
        json_object_put(parsed);
        return NULL;
    }
    return parsed;
}

json_object *json_object_from_model_text(const char *text) {
    if (!text) return NULL;
    while (*text == ' ' || *text == '\t' || *text == '\r' || *text == '\n') ++text;
    if (strncmp(text, "```", 3) == 0) {
        const char *start = strchr(text, '\n');
        const char *end = start ? strstr(start, "```") : NULL;
        return end ? parse_whole_object(start + 1, (size_t)(end - start - 1)) : NULL;
    }
    return parse_whole_object(text, strlen(text));
}

bool decision_model_available(Runtime *rt) {
    return rt && model_configured_enabled(rt, rt->config.decision_model_id, true);
}

static json_object *message(const char *role, const char *content) {
    json_object *m = json_object_new_object();
    if (!m) return NULL;
    json_object_object_add(m, "role", json_object_new_string(role));
    json_object_object_add(m, "content", json_object_new_string(content ? content : ""));
    return m;
}

json_object *decision_json(Runtime *rt, const char *instruction, const char *prompt, int max_attempts,
                           DecisionValidator validate, void *ctx, DecisionOutcome *outcome) {
    char system[256];
    (void)snprintf(system, sizeof(system),
                   "You are the ASGEND decision model. Instruction: %s. Answer with one JSON object and nothing else.",
                   instruction ? instruction : "decision");
    return model_json(rt, rt ? rt->config.decision_model_id : NULL, true, system, prompt, max_attempts, validate, ctx, outcome);
}

json_object *model_json(Runtime *rt, const char *model_id, bool decision, const char *system, const char *prompt,
                        int max_attempts, DecisionValidator validate, void *ctx, DecisionOutcome *outcome) {
    DecisionOutcome local = {0};
    DecisionOutcome *out = outcome ? outcome : &local;
    *out = (DecisionOutcome){0};
    if (!rt || !system || !prompt || max_attempts < 1) { set_error(out->error, sizeof(out->error), "invalid model call"); return NULL; }
    json_object *messages = json_object_new_array();
    if (!messages) { set_error(out->error, sizeof(out->error), "out of memory"); return NULL; }
    json_object_array_add(messages, message("system", system));
    json_object_array_add(messages, message("user", prompt));
    json_object *answer = NULL;
    llm_set_stream_context("orchestrator");
    for (int attempt = 1; attempt <= max_attempts && !answer; ++attempt) {
        out->attempts = attempt;
        char llm_err[384] = {0};
        json_object *reply = llm_chat_model(rt, model_id, decision, messages, NULL, llm_err, sizeof(llm_err));
        if (!reply) { set_error(out->error, sizeof(out->error), llm_err[0] ? llm_err : "model request failed"); break; }
        out->model_used = true;
        json_object *content = NULL;
        const char *text = json_object_object_get_ex(reply, "content", &content) && json_object_is_type(content, json_type_string)
                         ? json_object_get_string(content) : "";
        json_object *candidate = json_object_from_model_text(text);
        char why[384] = {0};
        if (!candidate) set_error(why, sizeof(why), "the answer is not a single JSON object");
        else if (validate && !validate(candidate, ctx, why, sizeof(why))) { json_object_put(candidate); candidate = NULL; }
        if (candidate) {
            answer = candidate;
        } else {
            set_error(out->error, sizeof(out->error), why[0] ? why : "invalid answer");
            char retry[512];
            (void)snprintf(retry, sizeof(retry),
                           "The previous answer was invalid: %s. Return only a corrected JSON object that matches the schema.", out->error);
            json_object_array_add(messages, message("assistant", text));
            json_object_array_add(messages, message("user", retry));
        }
        json_object_put(reply);
    }
    llm_set_stream_context("assistant");
    json_object_put(messages);
    out->valid = answer != NULL;
    if (answer) out->error[0] = '\0';
    return answer;
}
