/* asgend-connector: create, check and test ASGEND Connectors (spec §10.5, §10.7).
 *
 *   asgend-connector new <dir> --id vendor.name [--lang python|typescript|c] [--kind panel|hook|node|capability]
 *   asgend-connector check <dir> [--json]
 *   asgend-connector test <dir> [--json] [--timeout SECONDS] [--command "shell command"]
 *
 * check validates the manifest against the SDK schema (with fix hints), the
 * transport files and integrity hash, and compares the methods the source
 * calls with the permissions the manifest requests.
 * test runs the Connector against a mock ASGEND host: it answers hello and
 * registrations (validating every call against the protocol schema), then
 * exercises what the Connector registered (hooks, file handlers, commands,
 * nodes, capabilities, sinks), checks each answer, and stops the Connector.
 * The schemas are the ones the host embeds, so a passing test means the host
 * accepts the same calls.
 */
#include "asgend_connector.h"
#include "connector_schemas.h"
#include "connector_sdk_files.h"
#include "jsonschema.h"

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <openssl/evp.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

json_object *toml_parse(const char *text, size_t length, char *err, size_t err_size);

static json_object *manifest_schema, *protocol;

/* ---------- small helpers ---------- */

static const char *get_str(json_object *o, const char *key) {
    json_object *v = NULL;
    return o && json_object_object_get_ex(o, key, &v) && json_object_is_type(v, json_type_string) ? json_object_get_string(v) : NULL;
}

static size_t alen(json_object *a) { return json_object_is_type(a, json_type_array) ? json_object_array_length(a) : 0; }

static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000L;
}

static char *read_file(const char *path, size_t *length) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    char *data = NULL;
    size_t cap = 0, used = 0, got;
    char chunk[65536];
    while ((got = fread(chunk, 1, sizeof(chunk), f)) > 0) {
        if (used + got + 1 > cap) {
            cap = (used + got + 1) * 2;
            char *grown = realloc(data, cap);
            if (!grown) { free(data); fclose(f); return NULL; }
            data = grown;
        }
        memcpy(data + used, chunk, got);
        used += got;
    }
    fclose(f);
    if (!data) data = calloc(1, 1);
    else data[used] = '\0';
    if (length) *length = used;
    return data;
}

static int write_file(const char *path, const char *text, mode_t mode) {
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode);
    if (fd < 0) return -1;
    size_t n = strlen(text);
    bool ok = write(fd, text, n) == (ssize_t)n;
    return close(fd) == 0 && ok ? 0 : -1;
}

static int sha256_file(const char *path, char out[65]) {
    size_t n = 0;
    char *data = read_file(path, &n);
    if (!data) return -1;
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    (void)EVP_Digest(data, n, digest, &len, EVP_sha256(), NULL);
    free(data);
    for (unsigned int i = 0; i < len && i < 32; ++i) (void)snprintf(out + i * 2, 3, "%02x", digest[i]);
    out[64] = '\0';
    return 0;
}

static json_object *load_manifest(const char *dir, char *path, size_t cap, char *err, size_t err_size) {
    (void)snprintf(path, cap, "%s/connector.json", dir);
    struct stat st;
    if (stat(path, &st) == 0) {
        json_object *doc = json_object_from_file(path);
        if (!doc) (void)snprintf(err, err_size, "connector.json is not valid JSON");
        return doc;
    }
    (void)snprintf(path, cap, "%s/connector.toml", dir);
    size_t n = 0;
    char *text = read_file(path, &n);
    if (!text) { (void)snprintf(err, err_size, "no connector.json or connector.toml in %s", dir); return NULL; }
    json_object *doc = toml_parse(text, n, err, err_size);
    free(text);
    return doc;
}

/* ---------- report ---------- */

typedef struct { json_object *errors, *warnings, *checks; } Report;

static void report_add(json_object *list, const char *path, const char *message, const char *hint) {
    json_object *e = json_object_new_object();
    json_object_object_add(e, "path", json_object_new_string(path && *path ? path : "/"));
    json_object_object_add(e, "message", json_object_new_string(message));
    if (hint && *hint) json_object_object_add(e, "hint", json_object_new_string(hint));
    json_object_array_add(list, e);
}

static void report_check(Report *r, const char *name, bool ok, const char *detail) {
    json_object *c = json_object_new_object();
    json_object_object_add(c, "check", json_object_new_string(name));
    json_object_object_add(c, "ok", json_object_new_boolean(ok));
    if (detail && *detail) json_object_object_add(c, "detail", json_object_new_string(detail));
    json_object_array_add(r->checks, c);
}

static int report_print(Report *r, const char *command, const char *id, bool as_json) {
    bool ok = alen(r->errors) == 0;
    for (size_t i = 0; i < alen(r->checks); ++i)
        ok = ok && json_object_get_boolean(json_object_object_get(json_object_array_get_idx(r->checks, i), "ok"));
    if (as_json) {
        json_object *out = json_object_new_object();
        json_object_object_add(out, "ok", json_object_new_boolean(ok));
        json_object_object_add(out, "command", json_object_new_string(command));
        json_object_object_add(out, "connector", json_object_new_string(id ? id : ""));
        json_object_object_add(out, "errors", json_object_get(r->errors));
        json_object_object_add(out, "warnings", json_object_get(r->warnings));
        if (alen(r->checks)) json_object_object_add(out, "checks", json_object_get(r->checks));
        puts(json_object_to_json_string_ext(out, JSON_C_TO_STRING_PRETTY | JSON_C_TO_STRING_NOSLASHESCAPE));
        json_object_put(out);
    } else {
        for (size_t i = 0; i < alen(r->checks); ++i) {
            json_object *c = json_object_array_get_idx(r->checks, i);
            printf("%s %s%s%s\n", json_object_get_boolean(json_object_object_get(c, "ok")) ? "PASS" : "FAIL", get_str(c, "check"),
                   get_str(c, "detail") ? ": " : "", get_str(c, "detail") ? get_str(c, "detail") : "");
        }
        const char *kinds[] = {"error", "warning"};
        json_object *lists[] = {r->errors, r->warnings};
        for (int k = 0; k < 2; ++k)
            for (size_t i = 0; i < alen(lists[k]); ++i) {
                json_object *e = json_object_array_get_idx(lists[k], i);
                printf("%s %s: %s\n", kinds[k], get_str(e, "path"), get_str(e, "message"));
                if (get_str(e, "hint")) printf("  fix: %s\n", get_str(e, "hint"));
            }
        printf("%s %s: %s\n", command, id ? id : "(unknown)", ok ? "ok" : "failed");
    }
    return ok ? 0 : 1;
}

/* ---------- check ---------- */

static bool permission_requested(json_object *manifest, const char *permission) {
    json_object *perms = json_object_object_get(manifest, "permissions");
    for (size_t i = 0; i < alen(perms); ++i)
        if (!strcmp(json_object_get_string(json_object_array_get_idx(perms, i)), permission)) return true;
    return false;
}

/* Concatenated source files of the Connector (for permission analysis). */
static char *collect_sources(const char *dir) {
    DIR *d = opendir(dir);
    if (!d) return NULL;
    size_t cap = 1, used = 0;
    char *all = calloc(1, 1);
    struct dirent *ent;
    while (all && (ent = readdir(d)) != NULL) {
        const char *ext = strrchr(ent->d_name, '.');
        if (!ext || (strcmp(ext, ".py") && strcmp(ext, ".ts") && strcmp(ext, ".js") && strcmp(ext, ".mjs") && strcmp(ext, ".c")))
            continue;
        if (!strcmp(ent->d_name, "asgend_connector.py") || !strcmp(ent->d_name, "asgend_connector.ts") ||
            !strcmp(ent->d_name, "asgend_connector_client.c")) continue;   /* the vendored SDK itself */
        char path[4096];
        (void)snprintf(path, sizeof(path), "%s/%s", dir, ent->d_name);
        size_t n = 0;
        char *text = read_file(path, &n);
        if (!text) continue;
        char *grown = realloc(all, cap + n + 1);
        if (grown) {
            all = grown;
            memcpy(all + used, text, n);
            used += n;
            all[used++] = '\n';
            all[used] = '\0';
            cap = used + 1;
        }
        free(text);
    }
    closedir(d);
    return all;
}

static bool resolve_command(const char *dir, const char *command, char *out, size_t cap) {
    if (strchr(command, '/')) {
        if (command[0] == '/') (void)snprintf(out, cap, "%s", command);
        else (void)snprintf(out, cap, "%s/%s", dir, command);
        return access(out, X_OK) == 0;
    }
    const char *path = getenv("PATH");
    char copy[4096];
    (void)snprintf(copy, sizeof(copy), "%s", path ? path : "/usr/bin:/bin");
    char *save = NULL;
    for (char *p = strtok_r(copy, ":", &save); p; p = strtok_r(NULL, ":", &save))
        if (snprintf(out, cap, "%s/%s", p, command) < (int)cap && access(out, X_OK) == 0) return true;
    return false;
}

static json_object *do_check(const char *dir, Report *r) {
    char path[4096], err[512] = "";
    json_object *manifest = load_manifest(dir, path, sizeof(path), err, sizeof(err));
    if (!manifest) { report_add(r->errors, "/", err, "Create connector.json with asgend-connector new, or fix its syntax."); return NULL; }
    SchemaErrors errors = {.limit = 64};
    if (schema_validate(NULL, manifest_schema, manifest, &errors)) {
        for (size_t i = 0; i < errors.count; ++i) report_add(r->errors, errors.items[i].path, errors.items[i].message, errors.items[i].hint);
        schema_errors_free(&errors);
        return manifest;
    }
    schema_errors_free(&errors);
    json_object *transport = json_object_object_get(manifest, "transport");
    const char *type = get_str(transport, "type");
    char file[4096] = "";
    if (!strcmp(type, "process")) {
        if (!resolve_command(dir, get_str(transport, "command"), file, sizeof(file)))
            report_add(r->errors, "/transport/command", "the command is not found or not executable",
                       "Use a path relative to the manifest directory (\"./run\") or a program on PATH; chmod +x scripts.");
        const char *cwd = get_str(transport, "cwd");
        char cwd_path[4096];
        struct stat st;
        if (cwd && (snprintf(cwd_path, sizeof(cwd_path), "%s/%s", dir, cwd), stat(cwd_path, &st) != 0 || !S_ISDIR(st.st_mode)))
            report_add(r->errors, "/transport/cwd", "the working directory does not exist", "cwd is relative to the manifest directory.");
    } else if (!strcmp(type, "library")) {
        (void)snprintf(file, sizeof(file), "%s/%s", dir, get_str(transport, "library"));
        if (access(file, R_OK) != 0) {
            report_add(r->errors, "/transport/library", "the library file does not exist", "Build the .so into the manifest directory.");
            file[0] = '\0';
        }
    }
    json_object *integrity = json_object_object_get(manifest, "integrity");
    char hash[65];
    if (integrity && file[0] && (sha256_file(file, hash) != 0 || strcmp(hash, get_str(integrity, "sha256")) != 0))
        report_add(r->errors, "/integrity/sha256", "the hash does not match the executable or library",
                   "Write the output of `sha256sum <file>` after every rebuild.");
    if (permission_requested(manifest, "capability.provide") && !get_str(manifest, "agent_description"))
        report_add(r->errors, "/agent_description", "a Connector that provides capabilities needs agent_description",
                   "Describe for the decision model which tasks the functions help with.");
    /* Permissions: what the source calls against what the manifest asks for. */
    char *source = collect_sources(dir);
    if (source && *source) {
        json_object *methods = json_object_object_get(protocol, "methods");
        json_object *used_permissions = json_object_new_object();
        json_object_object_foreach(methods, name, spec) {
            const char *direction = get_str(spec, "direction"), *permission = get_str(spec, "permission");
            char quoted[128];
            (void)snprintf(quoted, sizeof(quoted), "\"%s\"", name);
            bool called = strstr(source, quoted) != NULL;
            (void)snprintf(quoted, sizeof(quoted), "'%s'", name);
            called = called || strstr(source, quoted);
            if (!called || !permission || !strncmp(permission, "hooks.", 6)) continue;
            json_object_object_add(used_permissions, permission, json_object_new_boolean(true));
            if (!strcmp(direction, "connector_to_host") && !permission_requested(manifest, permission)) {
                char message[200], hint[200];
                (void)snprintf(message, sizeof(message), "the source calls %s but the manifest lacks the permission \"%s\"", name, permission);
                (void)snprintf(hint, sizeof(hint), "Add \"%s\" to permissions.", permission);
                report_add(r->errors, "/permissions", message, hint);
            }
        }
        json_object *hooks = json_object_object_get(protocol, "hooks");
        json_object_object_foreach(hooks, hook, hook_spec) {
            (void)hook_spec;
            char permission[64], quoted[64], quoted2[64];
            (void)snprintf(permission, sizeof(permission), "hooks.%s", hook);
            (void)snprintf(quoted, sizeof(quoted), "\"%s\"", hook);
            (void)snprintf(quoted2, sizeof(quoted2), "'%s'", hook);
            if (!strstr(source, quoted) && !strstr(source, quoted2)) continue;
            json_object_object_add(used_permissions, permission, json_object_new_boolean(true));
            if (!permission_requested(manifest, permission)) {
                char message[160], hint[120];
                (void)snprintf(message, sizeof(message), "the source registers the hook %s without the permission \"%s\"", hook, permission);
                (void)snprintf(hint, sizeof(hint), "Add \"%s\" to permissions.", permission);
                report_add(r->errors, "/permissions", message, hint);
            }
        }
        if (strstr(source, "\"block\"") || strstr(source, "'block'"))
            json_object_object_add(used_permissions, "orchestrator.block", json_object_new_boolean(true));
        json_object *perms = json_object_object_get(manifest, "permissions");
        for (size_t i = 0; i < alen(perms); ++i) {
            const char *p = json_object_get_string(json_object_array_get_idx(perms, i));
            /* Client permissions (task.*, files.*, ...) are used through daemon methods. */
            bool connector_permission = !strncmp(p, "ui.", 3) || !strncmp(p, "hooks.", 6) || strstr(p, ".provide") ||
                                        strstr(p, ".register") || !strcmp(p, "file.open_handler") || !strcmp(p, "orchestrator.block");
            if (connector_permission && strcmp(p, "ui.client") != 0 && !json_object_object_get(used_permissions, p)) {
                char message[160];
                (void)snprintf(message, sizeof(message), "the permission \"%s\" is requested but the source does not use it", p);
                report_add(r->warnings, "/permissions", message, "Request only what the Connector uses.");
            }
        }
        json_object_put(used_permissions);
    } else if (strcmp(type, "library") != 0) {
        report_add(r->warnings, "/", "no source files found next to the manifest; permissions were not compared", NULL);
    }
    free(source);
    return manifest;
}

/* ---------- mock host (test) ---------- */

typedef struct {
    json_object *manifest;
    char id[80];
    uint64_t granted_count;
    json_object *registered;     /* method -> array of params */
    bool hello;
    int fd;                      /* process transport; -1 for library */
    AsgendConnector plugin;
    bool library;
    char *buffer;
    size_t length, capacity;
    Report *report;
    int next_id;
} Mock;

static json_object *rpc_ok(json_object *id, json_object *result) {
    json_object *r = json_object_new_object();
    json_object_object_add(r, "jsonrpc", json_object_new_string("2.0"));
    json_object_object_add(r, "id", json_object_get(id));
    json_object_object_add(r, "result", result ? result : json_object_new_object());
    return r;
}

static json_object *rpc_err(json_object *id, int code, const char *message) {
    json_object *r = json_object_new_object(), *e = json_object_new_object();
    json_object_object_add(r, "jsonrpc", json_object_new_string("2.0"));
    json_object_object_add(r, "id", json_object_get(id));
    json_object_object_add(e, "code", json_object_new_int(code));
    json_object_object_add(e, "message", json_object_new_string(message));
    json_object_object_add(r, "error", e);
    return r;
}

static void record(Mock *m, const char *method, json_object *params) {
    json_object *list = json_object_object_get(m->registered, method);
    if (!list) { list = json_object_new_array(); json_object_object_add(m->registered, method, list); }
    json_object_array_add(list, json_object_get(params));
}

/* The mock host's answer to a Connector request. */
static json_object *mock_dispatch(Mock *m, json_object *message) {
    const char *method = get_str(message, "method");
    json_object *id = json_object_object_get(message, "id"), *params = json_object_object_get(message, "params");
    if (!params) params = json_object_new_object(); else json_object_get(params);
    json_object *response = NULL;
    json_object *spec = json_object_object_get(json_object_object_get(protocol, "methods"), method);
    char detail[400];
    if (spec) {
        json_object *schema = json_object_object_get(spec, "params");
        SchemaErrors errors = {.limit = 1};
        if (schema_validate(protocol, schema, params, &errors)) {
            (void)snprintf(detail, sizeof(detail), "%.60s: %.120s: %.200s", method, errors.items[0].path[0] ? errors.items[0].path : "(params)",
                           errors.items[0].message);
            report_add(m->report->errors, "/protocol", detail, errors.items[0].hint);
            response = rpc_err(id, -32602, detail);
        }
        schema_errors_free(&errors);
        const char *permission = get_str(spec, "permission");
        if (!response && !strcmp(method, "hooks.register")) {
            char hook_permission[64];
            (void)snprintf(hook_permission, sizeof(hook_permission), "hooks.%s", get_str(params, "hook"));
            if (!permission_requested(m->manifest, hook_permission)) {
                (void)snprintf(detail, sizeof(detail), "hooks.register %s without the permission %s", get_str(params, "hook"), hook_permission);
                report_add(m->report->errors, "/permissions", detail, "Add the hook's permission to the manifest.");
                response = rpc_err(id, -32003, detail);
            }
        } else if (!response && permission && strncmp(permission, "hooks.", 6) != 0 && !permission_requested(m->manifest, permission)) {
            (void)snprintf(detail, sizeof(detail), "%s needs the permission %s", method, permission);
            report_add(m->report->errors, "/permissions", detail, "Add it to the manifest's permissions.");
            response = rpc_err(id, -32003, detail);
        }
        if (!response && !strcmp(method, "connector.hello")) {
            bool ok = !strcmp(get_str(params, "id"), m->id) && atoi(get_str(params, "sdk_version")) == 1;
            report_check(m->report, "connector.hello", ok, ok ? "" : "the id or SDK version does not match the manifest");
            m->hello = ok;
            json_object *result = json_object_new_object(), *host = json_object_new_object();
            json_object_object_add(result, "session_id", json_object_new_string("mock-session"));
            json_object_object_add(host, "name", json_object_new_string("asgend-mock"));
            json_object_object_add(host, "version", json_object_new_string("mock"));
            json_object_object_add(host, "sdk_version", json_object_new_string("1.0.0"));
            json_object_object_add(result, "host", host);
            json_object_object_add(result, "granted", json_object_get(json_object_object_get(m->manifest, "permissions")));
            response = ok ? rpc_ok(id, result) : (json_object_put(result), rpc_err(id, -32014, "hello does not match the manifest"));
        } else if (!response && !m->hello) {
            report_add(m->report->errors, "/protocol", "a method was called before connector.hello", "Call connector.hello first.");
            response = rpc_err(id, -32013, "call connector.hello first");
        } else if (!response) {
            record(m, method, params);
            json_object *result = json_object_new_object();
            if (!strcmp(method, "ui.panel.register")) {
                char gid[200];
                (void)snprintf(gid, sizeof(gid), "%s/%s", m->id, get_str(params, "panel_id"));
                json_object_object_add(result, "panel_id", json_object_new_string(gid));
            } else if (!strcmp(method, "capability.provide")) {
                json_object_object_add(result, "function", json_object_new_string(get_str(params, "name")));
            } else if (!strcmp(method, "node.provide")) {
                json_object *ids = json_object_new_array();
                json_object *models = json_object_object_get(params, "models");
                for (size_t i = 0; i < alen(models); ++i) json_object_array_add(ids, json_object_new_string(get_str(json_object_array_get_idx(models, i), "id")));
                json_object_object_add(result, "models", ids);
            }
            response = rpc_ok(id, result);
        }
    } else {
        /* Daemon methods a client Connector may call: stub answers. */
        json_object *result = json_object_new_object();
        if (!strcmp(method, "task.submit") || !strcmp(method, "asgend.dispatch")) {
            json_object_object_add(result, "task_id", json_object_new_string("mock-task"));
        } else if (!strcmp(method, "task.status")) {
            json_object_object_add(result, "status", json_object_new_string("completed"));
            json_object_object_add(result, "result", json_tokener_parse("{\"agent_results\":[{\"result\":\"mock result\"}]}"));
        } else if (!strcmp(method, "task.events")) {
            json_object_object_add(result, "events", json_object_new_array());
        } else if (!strcmp(method, "events.subscribe")) {
            json_object_object_add(result, "subscribed", json_object_new_boolean(true));
        }
        response = rpc_ok(id, result);
        record(m, method, params);
    }
    json_object_put(params);
    if (!json_object_object_get_ex(message, "id", NULL)) { json_object_put(response); return NULL; }
    return response;
}

static int mock_send(Mock *m, json_object *message) {
    const char *text = json_object_to_json_string_ext(message, JSON_C_TO_STRING_PLAIN);
    size_t n = strlen(text);
    char *line = malloc(n + 2);
    if (!line) return -1;
    memcpy(line, text, n);
    line[n] = '\n';
    int rc = 0;
    for (size_t sent = 0; sent < n + 1;) {
        ssize_t w = send(m->fd, line + sent, n + 1 - sent, MSG_NOSIGNAL);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) { rc = -1; break; }
        sent += (size_t)w;
    }
    free(line);
    return rc;
}

/* Next message within the deadline; NULL on timeout (*closed false) or EOF. */
static json_object *mock_read(Mock *m, long long deadline, bool *closed) {
    *closed = false;
    for (;;) {
        char *newline = m->buffer ? memchr(m->buffer, '\n', m->length) : NULL;
        if (newline) {
            *newline = '\0';
            json_object *message = json_tokener_parse(m->buffer);
            size_t consumed = (size_t)(newline - m->buffer) + 1;
            memmove(m->buffer, newline + 1, m->length - consumed);
            m->length -= consumed;
            if (message) return message;
            report_add(m->report->errors, "/protocol", "the Connector wrote a line that is not JSON", "Write one JSON object per line on stdout; log to stderr.");
            continue;
        }
        long long left = deadline - now_ms();
        if (left <= 0) return NULL;
        struct pollfd pfd = {.fd = m->fd, .events = POLLIN};
        int rc = poll(&pfd, 1, (int)left);
        if (rc <= 0) continue;
        if (m->length + 65536 > m->capacity) {
            size_t cap = m->capacity ? m->capacity * 2 : 131072;
            char *grown = realloc(m->buffer, cap);
            if (!grown) { *closed = true; return NULL; }
            m->buffer = grown;
            m->capacity = cap;
        }
        ssize_t got = recv(m->fd, m->buffer + m->length, m->capacity - m->length, 0);
        if (got <= 0) { *closed = true; return NULL; }
        m->length += (size_t)got;
    }
}

/* Serve Connector requests until `quiet_ms` pass without messages. */
static bool mock_settle(Mock *m, int quiet_ms, long long hard_deadline) {
    for (;;) {
        bool closed = false;
        long long deadline = now_ms() + quiet_ms;
        if (deadline > hard_deadline) deadline = hard_deadline;
        json_object *message = mock_read(m, deadline, &closed);
        if (!message) return !closed;
        if (get_str(message, "method")) {
            json_object *response = mock_dispatch(m, message);
            if (response) { (void)mock_send(m, response); json_object_put(response); }
        }
        json_object_put(message);
    }
}

/* Library transport: the host vtable of the mock. */
static Mock *library_mock;

static char *mock_host_call(void *ctx, const char *message_json) {
    (void)ctx;
    json_object *message = json_tokener_parse(message_json);
    json_object *response = message ? mock_dispatch(library_mock, message) : rpc_err(NULL, -32700, "parse error");
    json_object_put(message);
    if (!response) return NULL;
    char *text = strdup(json_object_to_json_string_ext(response, JSON_C_TO_STRING_PLAIN));
    json_object_put(response);
    return text;
}

static void mock_host_free(void *ctx, char *text) { (void)ctx; free(text); }

/* Host -> Connector request: the result, or NULL with why. */
static json_object *mock_request(Mock *m, const char *method, json_object *params, int timeout_ms, char *why, size_t why_size) {
    json_object *message = json_object_new_object();
    char id[24];
    (void)snprintf(id, sizeof(id), "mock-%d", ++m->next_id);
    json_object_object_add(message, "jsonrpc", json_object_new_string("2.0"));
    json_object_object_add(message, "id", json_object_new_string(id));
    json_object_object_add(message, "method", json_object_new_string(method));
    json_object_object_add(message, "params", params);
    json_object *response = NULL;
    if (m->library) {
        char *answer = m->plugin.handle(m->plugin.ctx, json_object_to_json_string_ext(message, JSON_C_TO_STRING_PLAIN));
        if (answer) { response = json_tokener_parse(answer); if (m->plugin.free_string) m->plugin.free_string(m->plugin.ctx, answer); }
    } else if (mock_send(m, message) == 0) {
        long long deadline = now_ms() + timeout_ms;
        while (!response) {
            bool closed = false;
            json_object *got = mock_read(m, deadline, &closed);
            if (!got) break;
            if (get_str(got, "method")) {
                json_object *answer = mock_dispatch(m, got);
                if (answer) { (void)mock_send(m, answer); json_object_put(answer); }
                json_object_put(got);
            } else if (get_str(got, "id") && !strcmp(get_str(got, "id"), id)) response = got;
            else json_object_put(got);
        }
    }
    json_object_put(message);
    if (!response) { (void)snprintf(why, why_size, "no answer within %d ms", timeout_ms); return NULL; }
    json_object *error = json_object_object_get(response, "error"), *result = json_object_object_get(response, "result");
    json_object *out = NULL;
    if (error) (void)snprintf(why, why_size, "error answer: %s", get_str(error, "message") ? get_str(error, "message") : "");
    else if (!result) (void)snprintf(why, why_size, "the answer has no result");
    else {
        json_object *schema = json_object_object_get(json_object_object_get(json_object_object_get(protocol, "methods"), method), "result");
        SchemaErrors errors = {.limit = 1};
        if (schema && schema_validate(protocol, schema, result, &errors))
            (void)snprintf(why, why_size, "invalid answer: %.120s: %.200s", errors.items[0].path[0] ? errors.items[0].path : "(result)", errors.items[0].message);
        else out = json_object_get(result);
        schema_errors_free(&errors);
    }
    json_object_put(response);
    return out;
}

/* A minimal argument object from a JSON Schema (required properties only). */
static json_object *sample_from_schema(json_object *schema) {
    const char *type = get_str(schema, "type");
    json_object *e = json_object_object_get(schema, "enum");
    if (alen(e)) return json_object_get(json_object_array_get_idx(e, 0));
    if (!type || !strcmp(type, "object")) {
        json_object *out = json_object_new_object(), *props = json_object_object_get(schema, "properties");
        json_object *required = json_object_object_get(schema, "required");
        for (size_t i = 0; i < alen(required); ++i) {
            const char *key = json_object_get_string(json_object_array_get_idx(required, i));
            json_object_object_add(out, key, sample_from_schema(json_object_object_get(props, key)));
        }
        return out;
    }
    if (!strcmp(type, "string")) return json_object_new_string("sample text for the test");
    if (!strcmp(type, "integer")) return json_object_new_int(json_object_object_get(schema, "minimum") ? json_object_get_int(json_object_object_get(schema, "minimum")) : 1);
    if (!strcmp(type, "number")) return json_object_new_double(1.0);
    if (!strcmp(type, "boolean")) return json_object_new_boolean(true);
    if (!strcmp(type, "array")) return json_object_new_array();
    return NULL;
}

static const char *SAMPLE_PAYLOADS[][2] = {
    {"pre_classify", "{\"task\":\"Summarize the release notes\",\"session_id\":\"s1\"}"},
    {"post_classify", "{\"task\":\"Summarize the release notes\",\"classification\":{\"class\":\"medium\",\"type\":\"analysis\",\"tier\":\"medium\"}}"},
    {"pre_select", "{\"task\":\"Summarize the release notes\",\"classification\":{\"class\":\"medium\",\"type\":\"analysis\",\"tier\":\"medium\"}}"},
    {"post_select", "{\"task\":\"Summarize the release notes\",\"profile\":{\"model_id\":\"m\",\"capabilities\":[]}}"},
    {"pre_dispatch", "{\"subtask_id\":\"step-1\",\"title\":\"Read\",\"task\":\"Read the notes\",\"tier\":\"fast\",\"contract\":{\"inputs\":[],\"outputs\":[],\"acceptance\":[],\"constraints\":[]}}"},
    {"post_agent", "{\"subtask_id\":\"step-1\",\"solved\":true,\"result\":\"done\",\"compaction\":\"done\"}"},
    {"on_error", "{\"error\":\"sample failure\"}"},
    {"on_complete", "{\"status\":\"completed\",\"agent_results\":[]}"},
};

static void exercise(Mock *m, Report *r, const char *dir) {
    char why[400];
    json_object *ping = mock_request(m, "connector.ping", json_object_new_object(), 3000, why, sizeof(why));
    report_check(r, "connector.ping", ping != NULL, ping ? "" : why);
    json_object_put(ping);
    json_object *hooks = json_object_object_get(m->registered, "hooks.register");
    for (size_t i = 0; i < alen(hooks); ++i) {
        const char *hook = get_str(json_object_array_get_idx(hooks, i), "hook");
        const char *payload = "{}";
        for (size_t k = 0; k < sizeof(SAMPLE_PAYLOADS) / sizeof(SAMPLE_PAYLOADS[0]); ++k)
            if (!strcmp(SAMPLE_PAYLOADS[k][0], hook)) payload = SAMPLE_PAYLOADS[k][1];
        json_object *params = json_object_new_object();
        json_object_object_add(params, "hook", json_object_new_string(hook));
        json_object_object_add(params, "task_id", json_object_new_string("mock-task"));
        json_object_object_add(params, "payload", json_tokener_parse(payload));
        json_object *timeout_obj = json_object_object_get(json_object_array_get_idx(hooks, i), "timeout_ms");
        long long started = now_ms();
        json_object *answer = mock_request(m, "hook.invoke", params, timeout_obj ? json_object_get_int(timeout_obj) : 2000, why, sizeof(why));
        bool ok = answer != NULL;
        if (answer && !strcmp(get_str(answer, "action"), "modify")) {
            json_object *patch_schema = json_object_object_get(json_object_object_get(json_object_object_get(protocol, "hooks"), hook), "patch");
            json_object *patch = json_object_object_get(answer, "patch");
            SchemaErrors errors = {.limit = 1};
            if (!patch || schema_validate(protocol, patch_schema, patch, &errors)) {
                ok = false;
                (void)snprintf(why, sizeof(why), "invalid patch: %s", errors.count ? errors.items[0].message : "missing");
            }
            schema_errors_free(&errors);
        }
        if (answer && !strcmp(get_str(answer, "action"), "block") && !permission_requested(m->manifest, "orchestrator.block")) {
            ok = false;
            (void)snprintf(why, sizeof(why), "answered block without the permission orchestrator.block");
        }
        char name[80], detail[480];
        (void)snprintf(name, sizeof(name), "hook %s", hook);
        (void)snprintf(detail, sizeof(detail), "%s (%lld ms)", ok ? get_str(answer, "action") : why, now_ms() - started);
        report_check(r, name, ok, detail);
        json_object_put(answer);
    }
    json_object *handlers = json_object_object_get(m->registered, "file.open_handler.register");
    for (size_t i = 0; i < alen(handlers); ++i) {
        json_object *h = json_object_array_get_idx(handlers, i);
        json_object *exts = json_object_object_get(h, "extensions");
        const char *ext = alen(exts) ? json_object_get_string(json_object_array_get_idx(exts, 0)) : ".txt";
        char path[4096];
        (void)snprintf(path, sizeof(path), "%s/asgend-connector-test-%d%s", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp", (int)getpid(), ext);
        FILE *f = fopen(path, "w");
        if (f) { fputs("sample file content\n", f); fclose(f); }
        json_object *params = json_object_new_object();
        json_object_object_add(params, "handler_id", json_object_new_string(get_str(h, "handler_id")));
        json_object_object_add(params, "panel_id", json_object_new_string(get_str(h, "panel_id")));
        json_object_object_add(params, "path", json_object_new_string(path));
        json_object *answer = mock_request(m, "file.open", params, 10000, why, sizeof(why));
        char name[120];
        (void)snprintf(name, sizeof(name), "file.open %s", ext);
        report_check(r, name, answer != NULL, answer ? "" : why);
        json_object_put(answer);
        (void)unlink(path);
    }
    json_object *commands = json_object_object_get(m->registered, "ui.command.register");
    for (size_t i = 0; i < alen(commands); ++i) {
        const char *command = get_str(json_object_array_get_idx(commands, i), "command");
        json_object *params = json_object_new_object();
        json_object_object_add(params, "command", json_object_new_string(command));
        json_object_object_add(params, "args", json_object_new_string("test"));
        json_object *answer = mock_request(m, "ui.command.run", params, 10000, why, sizeof(why));
        char name[80];
        (void)snprintf(name, sizeof(name), "ui.command.run %s", command);
        report_check(r, name, answer != NULL, answer ? get_str(answer, "text") : why);
        json_object_put(answer);
    }
    json_object *nodes = json_object_object_get(m->registered, "node.provide");
    for (size_t i = 0; i < alen(nodes); ++i) {
        json_object *node = json_object_array_get_idx(nodes, i);
        if (strcmp(get_str(node, "protocol"), "connector") != 0) continue;
        json_object *models = json_object_object_get(node, "models");
        for (size_t k = 0; k < alen(models); ++k) {
            const char *model = get_str(json_object_array_get_idx(models, k), "id");
            json_object *params = json_object_new_object();
            json_object_object_add(params, "model", json_object_new_string(model));
            json_object_object_add(params, "messages", json_tokener_parse(
                "[{\"role\":\"system\",\"content\":\"You are a test.\"},{\"role\":\"user\",\"content\":\"hello there\"}]"));
            json_object *answer = mock_request(m, "node.complete", params, 30000, why, sizeof(why));
            char name[120];
            (void)snprintf(name, sizeof(name), "node.complete %s", model);
            report_check(r, name, answer != NULL, answer ? get_str(answer, "content") : why);
            json_object_put(answer);
        }
    }
    json_object *capabilities = json_object_object_get(m->registered, "capability.provide");
    for (size_t i = 0; i < alen(capabilities); ++i) {
        json_object *cap = json_object_array_get_idx(capabilities, i);
        json_object *params = json_object_new_object();
        json_object_object_add(params, "name", json_object_new_string(get_str(cap, "name")));
        json_object_object_add(params, "arguments", sample_from_schema(json_object_object_get(cap, "input_schema")));
        json_object_object_add(params, "task_id", json_object_new_string("mock-task"));
        json_object *answer = mock_request(m, "capability.invoke", params, 30000, why, sizeof(why));
        char name[120];
        (void)snprintf(name, sizeof(name), "capability.invoke %s", get_str(cap, "name"));
        report_check(r, name, answer != NULL, answer ? "" : why);
        json_object_put(answer);
    }
    if (permission_requested(m->manifest, "ui.surface")) {
        json_object *panels = json_object_object_get(m->registered, "ui.panel.register");
        for (size_t i = 0; i < alen(panels); ++i) {
            const char *panel = get_str(json_object_array_get_idx(panels, i), "panel_id");
            const char *methods[] = {"ui.surface.describe", "ui.surface.capture"};
            for (int k = 0; k < 2; ++k) {
                json_object *params = json_object_new_object();
                json_object_object_add(params, "panel_id", json_object_new_string(panel));
                json_object_object_add(params, "width", json_object_new_int(800));
                json_object_object_add(params, "height", json_object_new_int(600));
                json_object_object_add(params, "theme", json_object_new_string("dark"));
                json_object *answer = mock_request(m, methods[k], params, 10000, why, sizeof(why));
                char name[120];
                (void)snprintf(name, sizeof(name), "%s %s", methods[k], panel);
                /* capture is optional: a Connector may leave it to the host's renderer */
                bool optional_missing = !answer && k == 1 && strstr(why, "no handler");
                report_check(r, name, answer != NULL || optional_missing, answer ? "" : optional_missing ? "not provided (optional)" : why);
                json_object_put(answer);
            }
        }
    }
    json_object *sinks = json_object_object_get(m->registered, "sink.register");
    for (size_t i = 0; i < alen(sinks); ++i) {
        json_object *params = json_object_new_object();
        json_object_object_add(params, "sink_id", json_object_new_string(get_str(json_object_array_get_idx(sinks, i), "sink_id")));
        json_object_object_add(params, "task_id", json_object_new_string("mock-task"));
        json_object_object_add(params, "status", json_object_new_string("completed"));
        json_object_object_add(params, "result", json_tokener_parse("{\"agent_results\":[{\"result\":\"done\"}]}"));
        json_object *answer = mock_request(m, "sink.deliver", params, 10000, why, sizeof(why));
        char name[120];
        (void)snprintf(name, sizeof(name), "sink.deliver %s", get_str(json_object_array_get_idx(sinks, i), "sink_id"));
        report_check(r, name, answer != NULL, answer ? "" : why);
        json_object_put(answer);
    }
    (void)dir;
}

/* The panels a Connector shows after start (and after opening a file):
   registrations with their updates applied, plus offscreen descriptions. */
static json_object *collect_panels(Mock *m, const char *open_file) {
    char why[400];
    json_object *registered = json_object_object_get(m->registered, "ui.panel.register");
    json_object *panels = json_object_new_array();
    for (size_t i = 0; i < alen(registered); ++i) {
        json_object *copy = NULL;
        (void)json_object_deep_copy(json_object_array_get_idx(registered, i), &copy, NULL);
        json_object_array_add(panels, copy);
    }
    json_object *handlers = json_object_object_get(m->registered, "file.open_handler.register");
    const char *ext = open_file ? strrchr(open_file, '.') : NULL;
    for (size_t i = 0; open_file && ext && i < alen(handlers); ++i) {
        json_object *h = json_object_array_get_idx(handlers, i), *exts = json_object_object_get(h, "extensions");
        bool match = false;
        for (size_t k = 0; k < alen(exts) && !match; ++k) match = !strcasecmp(json_object_get_string(json_object_array_get_idx(exts, k)), ext);
        if (!match) continue;
        json_object *params = json_object_new_object();
        json_object_object_add(params, "handler_id", json_object_new_string(get_str(h, "handler_id")));
        json_object_object_add(params, "panel_id", json_object_new_string(get_str(h, "panel_id")));
        json_object_object_add(params, "path", json_object_new_string(open_file));
        json_object *answer = mock_request(m, "file.open", params, 10000, why, sizeof(why));
        report_check(m->report, "file.open", answer != NULL, answer ? "" : why);
        if (answer) {
            json_object *update = json_object_new_object();
            json_object_object_add(update, "panel_id", json_object_new_string(get_str(h, "panel_id")));
            json_object_object_foreach(answer, key, value) json_object_object_add(update, key, json_object_get(value));
            json_object *updates = json_object_object_get(m->registered, "ui.panel.update");
            if (!updates) { updates = json_object_new_array(); json_object_object_add(m->registered, "ui.panel.update", updates); }
            json_object_array_add(updates, update);
        }
        json_object_put(answer);
        break;
    }
    json_object *updates = json_object_object_get(m->registered, "ui.panel.update");
    for (size_t u = 0; u < alen(updates); ++u) {
        json_object *update = json_object_array_get_idx(updates, u);
        for (size_t i = 0; i < alen(panels); ++i) {
            json_object *panel = json_object_array_get_idx(panels, i);
            if (strcmp(get_str(panel, "panel_id"), get_str(update, "panel_id")) != 0) continue;
            bool content = get_str(update, "text") || get_str(update, "html") || get_str(update, "url");
            if (content) { json_object_object_del(panel, "text"); json_object_object_del(panel, "html"); json_object_object_del(panel, "url"); }
            json_object_object_foreach(update, key, value) if (strcmp(key, "panel_id") != 0) json_object_object_add(panel, key, json_object_get(value));
            if (get_str(update, "html")) json_object_object_add(panel, "kind", json_object_new_string("html"));
            else if (get_str(update, "text")) json_object_object_add(panel, "kind", json_object_new_string("text"));
            else if (get_str(update, "url")) json_object_object_add(panel, "kind", json_object_new_string("url"));
        }
    }
    for (size_t i = 0; permission_requested(m->manifest, "ui.surface") && i < alen(panels); ++i) {
        json_object *panel = json_object_array_get_idx(panels, i);
        json_object *params = json_object_new_object();
        json_object_object_add(params, "panel_id", json_object_new_string(get_str(panel, "panel_id")));
        json_object_object_add(params, "width", json_object_new_int(800));
        json_object_object_add(params, "height", json_object_new_int(600));
        json_object *answer = mock_request(m, "ui.surface.describe", params, 10000, why, sizeof(why));
        if (answer) json_object_object_add(panel, "description", answer);
    }
    return panels;
}

static int do_test_or_panels(const char *dir, Report *r, int timeout_s, const char *command_override, char *id_out, size_t id_cap,
                             const char *open_file, json_object **panels_out);

static int do_test(const char *dir, Report *r, int timeout_s, const char *command_override, char *id_out, size_t id_cap) {
    return do_test_or_panels(dir, r, timeout_s, command_override, id_out, id_cap, NULL, NULL);
}

static int do_test_or_panels(const char *dir, Report *r, int timeout_s, const char *command_override, char *id_out, size_t id_cap,
                             const char *open_file, json_object **panels_out) {
    json_object *manifest = do_check(dir, r);
    if (!manifest || alen(r->errors)) { json_object_put(manifest); return -1; }
    Mock m = {.manifest = manifest, .registered = json_object_new_object(), .report = r, .fd = -1};
    (void)snprintf(m.id, sizeof(m.id), "%s", get_str(manifest, "id"));
    (void)snprintf(id_out, id_cap, "%s", m.id);
    json_object *transport = json_object_object_get(manifest, "transport");
    const char *type = get_str(transport, "type");
    long long hard = now_ms() + (long long)timeout_s * 1000;
    pid_t pid = -1;
    void *lib = NULL;
    if (!strcmp(type, "library")) {
        char path[4096];
        (void)snprintf(path, sizeof(path), "%s/%s", dir, get_str(transport, "library"));
        lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
        asgend_connector_init_fn init = lib ? (asgend_connector_init_fn)(uintptr_t)dlsym(lib, "asgend_connector_init") : NULL;
        static AsgendHost host;
        host = (AsgendHost){.abi_version = ASGEND_CONNECTOR_ABI_VERSION, .host_ctx = &m, .call = mock_host_call, .free_string = mock_host_free};
        library_mock = &m;
        m.library = true;
        int rc = init ? init(&host, &m.plugin) : -1;
        report_check(r, "asgend_connector_init", rc == 0 && m.plugin.handle && m.plugin.abi_version == ASGEND_CONNECTOR_ABI_VERSION,
                     !lib ? dlerror() : !init ? "no asgend_connector_init symbol" : rc != 0 ? "init returned an error" : "");
        if (rc != 0 || !m.plugin.handle) { if (lib) dlclose(lib); json_object_put(m.registered); json_object_put(manifest); return -1; }
    } else {
        if (!strcmp(type, "external") && !command_override) {
            report_add(r->warnings, "/transport", "external transport: pass --command to start the Connector for the test", NULL);
            json_object_put(m.registered);
            json_object_put(manifest);
            return 0;
        }
        int sv[2];
        if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) { report_add(r->errors, "/", "socketpair failed", NULL); return -1; }
        char exe[4096] = "";
        if (!command_override && !resolve_command(dir, get_str(transport, "command"), exe, sizeof(exe))) return -1;
        char absolute[4096];
        if (exe[0] && exe[0] != '/' && realpath(exe, absolute)) (void)snprintf(exe, sizeof(exe), "%s", absolute);   /* before chdir */
        json_object *args = json_object_object_get(transport, "args");
        pid = fork();
        if (pid == 0) {
            (void)setsid();
            dup2(sv[1], 0);
            dup2(sv[1], 1);
            if (chdir(dir) != 0) _exit(126);
            setenv("ASGEND_CONNECTOR_TRANSPORT", "stdio", 1);
            setenv("ASGEND_CONNECTOR_ID", m.id, 1);
            json_object *env = json_object_object_get(transport, "env");
            if (json_object_is_type(env, json_type_object)) {
                json_object_object_foreach(env, key, value) setenv(key, json_object_get_string(value), 1);
            }
            if (command_override) execl("/bin/sh", "sh", "-c", command_override, (char *)NULL);
            char **argv = calloc(alen(args) + 2, sizeof(char *));
            argv[0] = exe;
            for (size_t i = 0; i < alen(args); ++i) argv[i + 1] = (char *)json_object_get_string(json_object_array_get_idx(args, i));
            execv(exe, argv);
            _exit(127);
        }
        close(sv[1]);
        m.fd = sv[0];
    }
    /* Registrations: serve until the Connector has been quiet for a moment. */
    if (!m.library) {
        bool alive = mock_settle(&m, 800, hard);
        report_check(r, "start and register", alive && m.hello, !m.hello ? "no connector.hello" : alive ? "" : "the Connector exited");
    }
    if (m.hello && panels_out) {
        *panels_out = collect_panels(&m, open_file);
        json_object *status = json_object_object_get(m.registered, "ui.status.set");
        json_object *out = json_object_new_object();
        json_object_object_add(out, "panels", *panels_out);
        json_object_object_add(out, "status_items", status ? json_object_get(status) : json_object_new_array());
        *panels_out = out;
    } else if (m.hello) exercise(&m, r, dir);
    char why[400];
    json_object *bye = mock_request(&m, "connector.shutdown", json_object_new_object(), 3000, why, sizeof(why));
    report_check(r, "connector.shutdown", bye != NULL, bye ? "" : why);
    json_object_put(bye);
    if (pid > 0) {
        int status = 0;
        bool exited = false;
        for (int i = 0; i < 50 && !exited; ++i) {
            exited = waitpid(pid, &status, WNOHANG) == pid;
            if (!exited) { struct timespec t = {0, 100000000L}; nanosleep(&t, NULL); }
        }
        if (!exited) { kill(-pid, SIGKILL); (void)waitpid(pid, &status, 0); }
        report_check(r, "exits after shutdown", exited, exited ? "" : "still running 5 s after connector.shutdown");
        close(m.fd);
    }
    if (m.library) {
        if (m.plugin.stop) m.plugin.stop(m.plugin.ctx);
        if (lib) dlclose(lib);
    }
    json_object *summary = json_object_new_object();
    json_object_object_foreach(m.registered, method, list) json_object_object_add(summary, method, json_object_new_int((int)alen(list)));
    report_check(r, "registrations", true, json_object_to_json_string_ext(summary, JSON_C_TO_STRING_PLAIN));
    json_object_put(summary);
    free(m.buffer);
    json_object_put(m.registered);
    json_object_put(manifest);
    return 0;
}

/* ---------- new ---------- */

#define PY_MAIN \
    "#!/usr/bin/env python3\n" \
    "\"\"\"%s: an ASGEND Connector (Python). Run `asgend-connector test .` after each change.\"\"\"\n" \
    "from asgend_connector import Connector\n\n" \
    "conn = Connector(\"%s\")\n\n%s\n" \
    "conn.start()\n%s" \
    "conn.wait()\n"

#define TS_MAIN \
    "// %s: an ASGEND Connector (TypeScript). Run `asgend-connector test .` after each change.\n" \
    "import { Connector } from \"./asgend_connector.ts\";\n\n" \
    "const conn = new Connector(\"%s\");\n\n%s\n" \
    "await conn.start();\n%s" \
    "await conn.wait();\n"

#define C_MAIN \
    "/* %s: an ASGEND Connector (C). Build with `make`, then `asgend-connector test .`. */\n" \
    "#include \"asgend_connector_client.h\"\n\n#include <stdio.h>\n#include <string.h>\n\n%s\n" \
    "int main(void) {\n" \
    "    char err[256] = \"\";\n" \
    "    AcConnector *c = ac_open(\"%s\", err, sizeof(err));\n" \
    "    if (!c) { fprintf(stderr, \"%%s\\n\", err); return 1; }\n%s" \
    "    json_object *hello = ac_start(c, err, sizeof(err));\n" \
    "    if (!hello) { fprintf(stderr, \"%%s\\n\", err); return 1; }\n" \
    "    json_object_put(hello);\n%s" \
    "    int rc = ac_run(c);\n    ac_close(c);\n    return rc;\n}\n"

typedef struct { const char *kind, *permissions, *py_handlers, *py_after, *ts_handlers, *ts_after, *c_handlers, *c_setup, *c_after; } Kind;

static const Kind KINDS[] = {
    {"panel", "\"ui.panel\", \"ui.command\"",
     "@conn.on(\"ui.command.run\")\ndef run(params):\n    return {\"text\": f\"Hello, {params['args'] or 'world'}!\"}\n",
     "conn.call(\"ui.panel.register\", {\"panel_id\": \"main\", \"title\": \"My panel\", \"kind\": \"text\", \"text\": \"Hello\"})\n"
     "conn.call(\"ui.command.register\", {\"command\": \"/hi\", \"description\": \"Say hello\"})\n",
     "conn.on(\"ui.command.run\", (params: { args: string }) => ({ text: `Hello, ${params.args || \"world\"}!` }));\n",
     "await conn.call(\"ui.panel.register\", { panel_id: \"main\", title: \"My panel\", kind: \"text\", text: \"Hello\" });\n"
     "await conn.call(\"ui.command.register\", { command: \"/hi\", description: \"Say hello\" });\n",
     "static json_object *on_command(AcConnector *c, json_object *params, void *user, int *code, char *message, size_t size) {\n"
     "    (void)c; (void)params; (void)user; (void)code; (void)message; (void)size;\n"
     "    json_object *result = json_object_new_object();\n"
     "    json_object_object_add(result, \"text\", json_object_new_string(\"Hello!\"));\n    return result;\n}\n",
     "    ac_on(c, \"ui.command.run\", on_command, NULL);\n",
     "    json_object_put(ac_call(c, \"ui.panel.register\", json_tokener_parse(\"{\\\"panel_id\\\":\\\"main\\\",\\\"title\\\":\\\"My panel\\\",\\\"kind\\\":\\\"text\\\",\\\"text\\\":\\\"Hello\\\"}\"), NULL, err, sizeof(err)));\n"
     "    json_object_put(ac_call(c, \"ui.command.register\", json_tokener_parse(\"{\\\"command\\\":\\\"/hi\\\",\\\"description\\\":\\\"Say hello\\\"}\"), NULL, err, sizeof(err)));\n"},
    {"hook", "\"hooks.pre_classify\"",
     "@conn.hook(\"pre_classify\")\ndef check(task_id, payload):\n    # Return None to continue, or {\"action\": \"modify\", \"patch\": {\"task\": ...}}.\n    return None\n",
     "",
     "conn.hook(\"pre_classify\", (_taskId, payload: { task: string }) => {\n  // Return null to continue, or { action: \"modify\", patch: { task: ... } }.\n  return null;\n});\n",
     "",
     "static json_object *check(AcConnector *c, const char *task_id, json_object *payload, void *user) {\n"
     "    (void)c; (void)task_id; (void)payload; (void)user;\n    return NULL;   /* continue */\n}\n",
     "    ac_hook(c, \"pre_classify\", 0, 0, check, NULL);\n", ""},
    {"node", "\"node.provide\"",
     "@conn.on(\"node.complete\")\ndef complete(params):\n    return {\"content\": \"answer from my node\"}\n",
     "conn.call(\"node.provide\", {\"node_id\": \"main\", \"protocol\": \"connector\", \"models\": [{\"id\": \"my-model\", \"tier\": \"fast\"}]})\n",
     "conn.on(\"node.complete\", () => ({ content: \"answer from my node\" }));\n",
     "await conn.call(\"node.provide\", { node_id: \"main\", protocol: \"connector\", models: [{ id: \"my-model\", tier: \"fast\" }] });\n",
     "static json_object *complete(AcConnector *c, json_object *params, void *user, int *code, char *message, size_t size) {\n"
     "    (void)c; (void)params; (void)user; (void)code; (void)message; (void)size;\n"
     "    json_object *result = json_object_new_object();\n"
     "    json_object_object_add(result, \"content\", json_object_new_string(\"answer from my node\"));\n    return result;\n}\n",
     "    ac_on(c, \"node.complete\", complete, NULL);\n",
     "    json_object_put(ac_call(c, \"node.provide\", json_tokener_parse(\"{\\\"node_id\\\":\\\"main\\\",\\\"protocol\\\":\\\"connector\\\",\\\"models\\\":[{\\\"id\\\":\\\"my-model\\\",\\\"tier\\\":\\\"fast\\\"}]}\"), NULL, err, sizeof(err)));\n"},
    {"capability", "\"capability.provide\"",
     "@conn.on(\"capability.invoke\")\ndef invoke(params):\n    return {\"ok\": True, \"result\": {\"length\": len(params[\"arguments\"][\"text\"])}}\n",
     "conn.call(\"capability.provide\", {\"name\": \"text_length\", \"description\": \"Length of a text in characters.\",\n"
     "                                 \"input_schema\": {\"type\": \"object\", \"properties\": {\"text\": {\"type\": \"string\"}}, \"required\": [\"text\"]}})\n",
     "conn.on(\"capability.invoke\", (params: { arguments: { text: string } }) => ({ ok: true, result: { length: params.arguments.text.length } }));\n",
     "await conn.call(\"capability.provide\", { name: \"text_length\", description: \"Length of a text in characters.\",\n"
     "  input_schema: { type: \"object\", properties: { text: { type: \"string\" } }, required: [\"text\"] } });\n",
     "static json_object *invoke(AcConnector *c, json_object *params, void *user, int *code, char *message, size_t size) {\n"
     "    (void)c; (void)user; (void)code; (void)message; (void)size;\n"
     "    const char *text = json_object_get_string(json_object_object_get(json_object_object_get(params, \"arguments\"), \"text\"));\n"
     "    json_object *result = json_object_new_object(), *value = json_object_new_object();\n"
     "    json_object_object_add(value, \"length\", json_object_new_int((int)strlen(text ? text : \"\")));\n"
     "    json_object_object_add(result, \"ok\", json_object_new_boolean(1));\n"
     "    json_object_object_add(result, \"result\", value);\n    return result;\n}\n",
     "    ac_on(c, \"capability.invoke\", invoke, NULL);\n",
     "    json_object_put(ac_call(c, \"capability.provide\", json_tokener_parse(\"{\\\"name\\\":\\\"text_length\\\",\\\"description\\\":\\\"Length of a text in characters.\\\",\\\"input_schema\\\":{\\\"type\\\":\\\"object\\\",\\\"properties\\\":{\\\"text\\\":{\\\"type\\\":\\\"string\\\"}},\\\"required\\\":[\\\"text\\\"]}}\"), NULL, err, sizeof(err)));\n"},
};

static int do_new(const char *dir, const char *id, const char *lang, const char *kind_name) {
    const Kind *kind = NULL;
    for (size_t i = 0; i < sizeof(KINDS) / sizeof(KINDS[0]); ++i) if (!strcmp(KINDS[i].kind, kind_name)) kind = &KINDS[i];
    if (!kind) { fprintf(stderr, "unknown --kind %s (panel, hook, node, capability)\n", kind_name); return 2; }
    if (mkdir(dir, 0755) != 0 && errno != EEXIST) { fprintf(stderr, "cannot create %s: %s\n", dir, strerror(errno)); return 1; }
    char path[4096], manifest[2048], *main_text = NULL;
    const char *command = !strcmp(lang, "python") ? "\"command\": \"python3\", \"args\": [\"main.py\"]"
                        : !strcmp(lang, "typescript") ? "\"command\": \"node\", \"args\": [\"main.ts\"]" : "\"command\": \"./connector\"";
    (void)snprintf(manifest, sizeof(manifest),
        "{\n  \"id\": \"%s\",\n  \"name\": \"%s\",\n  \"description\": \"Describe what the Connector does.\",\n%s"
        "  \"version\": \"0.1.0\",\n  \"sdk_version\": \"1.0\",\n  \"transport\": {\"type\": \"process\", %s},\n  \"permissions\": [%s]\n}\n",
        id, id, !strcmp(kind->kind, "capability") ? "  \"agent_description\": \"Say which tasks the functions help with.\",\n" : "",
        command, kind->permissions);
    (void)snprintf(path, sizeof(path), "%s/connector.json", dir);
    if (write_file(path, manifest, 0644) != 0) { fprintf(stderr, "%s exists or cannot be written\n", path); return 1; }
    int rc = 0;
    if (!strcmp(lang, "python")) {
        rc |= asprintf(&main_text, PY_MAIN, id, id, kind->py_handlers, kind->py_after) < 0;
        (void)snprintf(path, sizeof(path), "%s/main.py", dir);
        rc |= write_file(path, main_text, 0755);
        (void)snprintf(path, sizeof(path), "%s/asgend_connector.py", dir);
        rc |= write_file(path, SDK_PYTHON, 0644);
    } else if (!strcmp(lang, "typescript")) {
        rc |= asprintf(&main_text, TS_MAIN, id, id, kind->ts_handlers, kind->ts_after) < 0;
        (void)snprintf(path, sizeof(path), "%s/main.ts", dir);
        rc |= write_file(path, main_text, 0644);
        (void)snprintf(path, sizeof(path), "%s/asgend_connector.ts", dir);
        rc |= write_file(path, SDK_TYPESCRIPT, 0644);
        (void)snprintf(path, sizeof(path), "%s/package.json", dir);
        rc |= write_file(path, "{\"private\": true, \"type\": \"module\"}\n", 0644);
    } else if (!strcmp(lang, "c")) {
        rc |= asprintf(&main_text, C_MAIN, id, kind->c_handlers, id, kind->c_setup, kind->c_after) < 0;
        (void)snprintf(path, sizeof(path), "%s/main.c", dir);
        rc |= write_file(path, main_text, 0644);
        (void)snprintf(path, sizeof(path), "%s/asgend_connector_client.c", dir);
        rc |= write_file(path, SDK_C_SOURCE, 0644);
        (void)snprintf(path, sizeof(path), "%s/asgend_connector_client.h", dir);
        rc |= write_file(path, SDK_C_HEADER, 0644);
        (void)snprintf(path, sizeof(path), "%s/Makefile", dir);
        rc |= write_file(path, "CFLAGS ?= -O2 -Wall -Wextra\n"
                               "connector: main.c asgend_connector_client.c asgend_connector_client.h\n"
                               "\t$(CC) $(CFLAGS) $(shell pkg-config --cflags json-c) -o $@ main.c asgend_connector_client.c $(shell pkg-config --libs json-c)\n", 0644);
    } else {
        fprintf(stderr, "unknown --lang %s (python, typescript, c)\n", lang);
        return 2;
    }
    free(main_text);
    if (rc) { fprintf(stderr, "could not write the template (do the files exist already?)\n"); return 1; }
    printf("Created %s Connector %s in %s.\nNext: edit the code, then run:\n  asgend-connector check %s\n  asgend-connector test %s\n",
           lang, id, dir, dir, dir);
    if (!strcmp(lang, "c")) printf("  (build first: make -C %s)\n", dir);
    return 0;
}

/* ---------- main ---------- */

static int usage(void) {
    fputs("usage: asgend-connector new <dir> --id vendor.name [--lang python|typescript|c] [--kind panel|hook|node|capability]\n"
          "       asgend-connector check <dir> [--json]\n"
          "       asgend-connector test <dir> [--json] [--timeout SECONDS] [--command \"shell command\"]\n"
          "       asgend-connector panels <dir> [--open FILE] [--command \"shell command\"]   (JSON of the Connector's panels)\n", stderr);
    return 2;
}

int main(int argc, char **argv) {
    if (argc < 3) return usage();
    signal(SIGPIPE, SIG_IGN);
    manifest_schema = json_tokener_parse(SCHEMA_MANIFEST);
    protocol = json_tokener_parse(SCHEMA_PROTOCOL);
    if (!manifest_schema || !protocol || schema_register_document("asgend://connector-sdk/schemas/protocol.json", protocol) != 0) {
        fprintf(stderr, "embedded schemas are invalid\n");
        return 1;
    }
    const char *command = argv[1], *dir = argv[2];
    bool as_json = false;
    const char *id = NULL, *lang = "python", *kind = "panel", *override = NULL, *open_file = NULL;
    int timeout = 30;
    for (int i = 3; i < argc; ++i) {
        if (!strcmp(argv[i], "--json")) as_json = true;
        else if (!strcmp(argv[i], "--id") && i + 1 < argc) id = argv[++i];
        else if (!strcmp(argv[i], "--lang") && i + 1 < argc) lang = argv[++i];
        else if (!strcmp(argv[i], "--kind") && i + 1 < argc) kind = argv[++i];
        else if (!strcmp(argv[i], "--timeout") && i + 1 < argc) timeout = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--command") && i + 1 < argc) override = argv[++i];
        else if (!strcmp(argv[i], "--open") && i + 1 < argc) open_file = argv[++i];
        else return usage();
    }
    int rc;
    if (!strcmp(command, "new")) {
        if (!id) return usage();
        json_object *probe = json_object_new_object();
        json_object_object_add(probe, "id", json_object_new_string(id));
        json_object *id_schema = json_object_object_get(json_object_object_get(manifest_schema, "properties"), "id");
        char why[300];
        bool ok = schema_check(NULL, id_schema, json_object_object_get(probe, "id"), why, sizeof(why));
        json_object_put(probe);
        if (!ok) { fprintf(stderr, "invalid --id: %s (use a dotted lowercase id such as example.hello)\n", why); return 2; }
        rc = do_new(dir, id, lang, kind);
    } else if (!strcmp(command, "check") || !strcmp(command, "test")) {
        Report report = {json_object_new_array(), json_object_new_array(), json_object_new_array()};
        char connector_id[80] = "";
        if (!strcmp(command, "check")) {
            json_object *manifest = do_check(dir, &report);
            (void)snprintf(connector_id, sizeof(connector_id), "%s", manifest && get_str(manifest, "id") ? get_str(manifest, "id") : "");
            json_object_put(manifest);
        } else {
            (void)do_test(dir, &report, timeout > 0 ? timeout : 30, override, connector_id, sizeof(connector_id));
        }
        rc = report_print(&report, command, connector_id, as_json);
        json_object_put(report.errors);
        json_object_put(report.warnings);
        json_object_put(report.checks);
    } else if (!strcmp(command, "panels")) {
        /* JSON of the panels a Connector shows (asgend-mcp-ui renders them offscreen). */
        Report report = {json_object_new_array(), json_object_new_array(), json_object_new_array()};
        char connector_id[80] = "";
        json_object *panels = NULL;
        (void)do_test_or_panels(dir, &report, timeout > 0 ? timeout : 30, override, connector_id, sizeof(connector_id), open_file, &panels);
        json_object *out = panels ? panels : json_object_new_object();
        bool ok = alen(report.errors) == 0 && panels;
        json_object_object_add(out, "ok", json_object_new_boolean(ok));
        json_object_object_add(out, "connector", json_object_new_string(connector_id));
        json_object_object_add(out, "errors", json_object_get(report.errors));
        json_object_object_add(out, "checks", json_object_get(report.checks));
        puts(json_object_to_json_string_ext(out, JSON_C_TO_STRING_PLAIN | JSON_C_TO_STRING_NOSLASHESCAPE));
        json_object_put(out);
        rc = ok ? 0 : 1;
        json_object_put(report.errors);
        json_object_put(report.warnings);
        json_object_put(report.checks);
    } else rc = usage();
    json_object_put(manifest_schema);
    json_object_put(protocol);
    return rc;
}
