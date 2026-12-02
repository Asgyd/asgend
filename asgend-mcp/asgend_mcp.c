/* asgend-mcp: the MCP server of ASGEND for external clients (spec §9).
 *
 * Publishes the daemon's capabilities over MCP: submit a task, its status,
 * events, answers, cancellation, artifacts, asgend.dispatch (as the function
 * `asgend_dispatch`), and read-only resources (queue health, tasks, plans,
 * MCP servers, task state, events, artifacts and workspace files).
 *
 * Protocol: MCP 2026-07-28 (stateless: server/discover, per-request _meta
 * envelope, ttlMs/cacheScope on cacheable results) and the handshake-era
 * revisions 2025-11-25 .. 2024-11-05 through initialize. Transports: stdio
 * (newline-delimited JSON-RPC) and Streamable HTTP (POST, JSON responses).
 *
 * The daemon is reached through its newline-delimited JSON RPC on the Unix
 * socket (--socket / ASGEND_SOCKET) or TCP (--host/--port, ASGEND_HOST /
 * ASGEND_PORT); the token comes from the environment variable named by
 * --token-env (default ASGEND_TOKEN), never from the command line.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <json-c/json.h>
#include <netdb.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#define SERVER_NAME "asgend-mcp"
#define SERVER_VERSION "0.5.0"
#define MODERN_VERSION "2026-07-28"
#define MAX_BODY (4 * 1024 * 1024)
#define MAX_HTTP_CONNECTIONS 32

enum {
    PARSE_ERROR = -32700, INVALID_REQUEST = -32600, METHOD_NOT_FOUND = -32601, INVALID_PARAMS = -32602,
    INTERNAL_ERROR = -32603, HEADER_MISMATCH = -32020, UNSUPPORTED_PROTOCOL_VERSION = -32022,
};

static const char *const HANDSHAKE_VERSIONS[] = {"2025-11-25", "2025-06-18", "2025-03-26", "2024-11-05"};
#define HANDSHAKE_COUNT (sizeof(HANDSHAKE_VERSIONS) / sizeof(HANDSHAKE_VERSIONS[0]))

static const char *INSTRUCTIONS =
    "ASGEND runs tasks through its orchestrator. Submit work with task_submit or run an already formalized "
    "subtask with asgend_dispatch; follow it with task_status and task_events, answer questions with "
    "task_answer. Task data, events and artifacts are also readable as asgend:// resources.";

typedef struct {
    char socket_path[108];
    char host[256];
    char port[16];
    const char *token;
} Daemon;

static Daemon daemon_target;
static char docs_dir[1024];               /* Connector SDK documentation (asgend://docs/connector-sdk/...) */
static const char *http_token;            /* bearer required on HTTP when set */
static atomic_int http_connections;

/* ---------- small helpers ---------- */

static json_object *jstr(const char *s) { return json_object_new_string(s ? s : ""); }

static const char *get_str(json_object *obj, const char *key) {
    json_object *v = NULL;
    return obj && json_object_object_get_ex(obj, key, &v) && json_object_is_type(v, json_type_string) ? json_object_get_string(v) : NULL;
}

static bool is_handshake_version(const char *v) {
    for (size_t i = 0; v && i < HANDSHAKE_COUNT; ++i) if (!strcmp(v, HANDSHAKE_VERSIONS[i])) return true;
    return false;
}

static int send_all(int fd, const char *data, size_t length) {
    size_t sent = 0;
    while (sent < length) {
        ssize_t n = send(fd, data + sent, length - sent, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        sent += (size_t)n;
    }
    return 0;
}

/* ---------- daemon RPC ---------- */

static int daemon_connect(int timeout_seconds) {
    int fd = -1;
    if (daemon_target.socket_path[0]) {
        fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        struct sockaddr_un addr = {.sun_family = AF_UNIX};
        (void)snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", daemon_target.socket_path);
        if (fd >= 0 && connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) { close(fd); fd = -1; }
    } else {
        struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM}, *list = NULL;
        if (getaddrinfo(daemon_target.host, daemon_target.port, &hints, &list) != 0) return -1;
        for (struct addrinfo *it = list; it && fd < 0; it = it->ai_next) {
            fd = socket(it->ai_family, it->ai_socktype | SOCK_CLOEXEC, it->ai_protocol);
            if (fd >= 0 && connect(fd, it->ai_addr, it->ai_addrlen) != 0) { close(fd); fd = -1; }
        }
        freeaddrinfo(list);
    }
    if (fd >= 0) {
        struct timeval tv = {.tv_sec = timeout_seconds, .tv_usec = 0};
        (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    }
    return fd;
}

/* Sends {"op":..., ...} and returns the reply object (never NULL). */
static json_object *daemon_call(json_object *request, int timeout_seconds) {
    if (daemon_target.token && *daemon_target.token)
        json_object_object_add(request, "auth_token", jstr(daemon_target.token));
    const char *text = json_object_to_json_string_ext(request, JSON_C_TO_STRING_PLAIN);
    int fd = daemon_connect(timeout_seconds);
    json_object *reply = NULL;
    if (fd < 0) {
        reply = json_object_new_object();
        json_object_object_add(reply, "ok", json_object_new_boolean(false));
        json_object_object_add(reply, "error", jstr("cannot reach the ASGEND daemon"));
        json_object_put(request);
        return reply;
    }
    size_t length = strlen(text);
    char *line = malloc(length + 2);
    if (line) {
        memcpy(line, text, length);
        line[length] = '\n';
        if (send_all(fd, line, length + 1) == 0) {
            size_t cap = 65536, used = 0;
            char *buffer = malloc(cap);
            while (buffer) {
                if (used + 1 >= cap) {
                    if (cap >= 64u * 1024u * 1024u) break;
                    char *grown = realloc(buffer, cap * 2);
                    if (!grown) break;
                    buffer = grown;
                    cap *= 2;
                }
                ssize_t n = recv(fd, buffer + used, cap - used - 1, 0);
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) break;
                used += (size_t)n;
                buffer[used] = '\0';
                if (memchr(buffer, '\n', used)) break;
            }
            if (buffer && used) {
                buffer[used] = '\0';
                char *newline = strchr(buffer, '\n');
                if (newline) *newline = '\0';
                reply = json_tokener_parse(buffer);
            }
            free(buffer);
        }
        free(line);
    }
    close(fd);
    json_object_put(request);
    if (!json_object_is_type(reply, json_type_object)) {
        json_object_put(reply);
        reply = json_object_new_object();
        json_object_object_add(reply, "ok", json_object_new_boolean(false));
        json_object_object_add(reply, "error", jstr("the ASGEND daemon returned no reply"));
    }
    json_object_object_del(reply, "auth_token");
    return reply;
}

static bool reply_ok(json_object *reply) {
    json_object *ok = NULL;
    return json_object_object_get_ex(reply, "ok", &ok) && json_object_get_boolean(ok);
}

/* ---------- functions (MCP tools primitive) ---------- */

typedef struct {
    const char *name;
    const char *title;
    const char *description;
    const char *schema;           /* inputSchema JSON */
    bool read_only;
} Function;

static const Function FUNCTIONS[] = {
    {"task_submit", "Submit a task",
     "Queue a task for the ASGEND orchestrator. It is classified, decomposed when needed and run by "
     "agents assembled for it. Returns task_id; follow it with task_status and task_events.",
     "{\"type\":\"object\",\"properties\":{\"task\":{\"type\":\"string\",\"description\":\"What to do\"},"
     "\"priority\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":9},"
     "\"session_id\":{\"type\":\"string\"},\"idempotency_key\":{\"type\":\"string\"}},"
     "\"required\":[\"task\"],\"additionalProperties\":false}", false},
    {"task_status", "Task status",
     "Status, result and pending question of a task.",
     "{\"type\":\"object\",\"properties\":{\"task_id\":{\"type\":\"string\"}},\"required\":[\"task_id\"],"
     "\"additionalProperties\":false}", true},
    {"task_events", "Task events",
     "Events of a task in order: classification, profile, agent steps, results.",
     "{\"type\":\"object\",\"properties\":{\"task_id\":{\"type\":\"string\"},"
     "\"after_id\":{\"type\":\"integer\",\"minimum\":0},\"limit\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":500}},"
     "\"required\":[\"task_id\"],\"additionalProperties\":false}", true},
    {"task_answer", "Answer a task question",
     "Answer the question of a task in status waiting_input; the task resumes.",
     "{\"type\":\"object\",\"properties\":{\"task_id\":{\"type\":\"string\"},\"answer\":{\"type\":\"string\"}},"
     "\"required\":[\"task_id\",\"answer\"],\"additionalProperties\":false}", false},
    {"task_cancel", "Cancel a task", "Cancel a queued or running task.",
     "{\"type\":\"object\",\"properties\":{\"task_id\":{\"type\":\"string\"}},\"required\":[\"task_id\"],"
     "\"additionalProperties\":false}", false},
    {"task_artifacts", "Task artifacts", "Files the task produced in its workspace.",
     "{\"type\":\"object\",\"properties\":{\"task_id\":{\"type\":\"string\"}},\"required\":[\"task_id\"],"
     "\"additionalProperties\":false}", true},
    {"asgend_dispatch", "Dispatch a formalized subtask",
     "asgend.dispatch: run one agent for an already formalized subtask with a contract (inputs, outputs, "
     "acceptance, constraints). Waits up to timeout_seconds and returns solved, result and compaction.",
     "{\"type\":\"object\",\"properties\":{\"subagent_id\":{\"type\":\"string\"},\"task\":{\"type\":\"string\"},"
     "\"contract\":{\"type\":\"object\",\"properties\":{\"inputs\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}},"
     "\"outputs\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}},\"acceptance\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}},"
     "\"constraints\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}}}},"
     "\"timeout_seconds\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":3600},\"priority\":{\"type\":\"integer\"}},"
     "\"required\":[\"subagent_id\",\"task\"],\"additionalProperties\":false}", false},
};
#define FUNCTION_COUNT (sizeof(FUNCTIONS) / sizeof(FUNCTIONS[0]))

static json_object *functions_list(void) {
    json_object *tools = json_object_new_array();
    for (size_t i = 0; i < FUNCTION_COUNT; ++i) {
        json_object *t = json_object_new_object();
        json_object_object_add(t, "name", jstr(FUNCTIONS[i].name));
        json_object_object_add(t, "title", jstr(FUNCTIONS[i].title));
        json_object_object_add(t, "description", jstr(FUNCTIONS[i].description));
        json_object_object_add(t, "inputSchema", json_tokener_parse(FUNCTIONS[i].schema));
        json_object *annotations = json_object_new_object();
        json_object_object_add(annotations, "readOnlyHint", json_object_new_boolean(FUNCTIONS[i].read_only));
        json_object_object_add(annotations, "openWorldHint", json_object_new_boolean(false));
        json_object_object_add(t, "annotations", annotations);
        json_object_array_add(tools, t);
    }
    return tools;
}

/* Copies the listed keys of args into a daemon request with the given op. */
static json_object *op_request(const char *op, json_object *args, const char *const *keys) {
    json_object *request = json_object_new_object();
    json_object_object_add(request, "op", jstr(op));
    for (size_t i = 0; keys[i]; ++i) {
        json_object *v = NULL;
        if (json_object_object_get_ex(args, keys[i], &v)) json_object_object_add(request, keys[i], json_object_get(v));
    }
    return request;
}

/* Checks required string arguments and that no unknown keys are present. */
static const char *check_args(const Function *fn, json_object *args) {
    static _Thread_local char why[160];
    json_object *schema = json_tokener_parse(fn->schema);
    json_object *props = json_object_object_get(schema, "properties"), *req = json_object_object_get(schema, "required");
    const char *problem = NULL;
    for (size_t i = 0; !problem && req && i < json_object_array_length(req); ++i) {
        const char *key = json_object_get_string(json_object_array_get_idx(req, i));
        json_object *v = json_object_object_get(args, key);
        if (!json_object_is_type(v, json_type_string) || !*json_object_get_string(v)) {
            (void)snprintf(why, sizeof(why), "argument '%s' is required and must be a non-empty string", key);
            problem = why;
        }
    }
    if (!problem) {
        json_object_object_foreach(args, key, value) {
            (void)value;
            if (!json_object_object_get(props, key)) {
                (void)snprintf(why, sizeof(why), "unknown argument '%.100s'", key);
                problem = why;
                break;
            }
        }
    }
    json_object_put(schema);
    return problem;
}

static json_object *call_result(json_object *structured, bool is_error) {
    json_object *result = json_object_new_object(), *content = json_object_new_array(), *block = json_object_new_object();
    json_object_object_add(block, "type", jstr("text"));
    json_object_object_add(block, "text", jstr(json_object_to_json_string_ext(structured, JSON_C_TO_STRING_PLAIN)));
    json_object_array_add(content, block);
    json_object_object_add(result, "content", content);
    json_object_object_add(result, "structuredContent", structured);
    json_object_object_add(result, "isError", json_object_new_boolean(is_error));
    return result;
}

/* Returns a CallToolResult; *rpc_error is set for protocol errors (unknown function). */
static json_object *functions_call(json_object *params, int *rpc_error, const char **rpc_message) {
    const char *name = get_str(params, "name");
    json_object *args = json_object_object_get(params, "arguments");
    if (!args) args = json_object_new_object(); else json_object_get(args);
    if (!json_object_is_type(args, json_type_object)) {
        json_object_put(args);
        *rpc_error = INVALID_PARAMS; *rpc_message = "arguments must be an object";
        return NULL;
    }
    const Function *fn = NULL;
    for (size_t i = 0; name && i < FUNCTION_COUNT; ++i) if (!strcmp(FUNCTIONS[i].name, name)) fn = &FUNCTIONS[i];
    if (!fn) {
        json_object_put(args);
        *rpc_error = INVALID_PARAMS; *rpc_message = "unknown function";
        return NULL;
    }
    const char *problem = check_args(fn, args);
    if (problem) {
        json_object *err = json_object_new_object();
        json_object_object_add(err, "ok", json_object_new_boolean(false));
        json_object_object_add(err, "error", jstr(problem));
        json_object_put(args);
        return call_result(err, true);
    }
    static const char *const task_keys[] = {"task", "priority", "session_id", "idempotency_key", NULL};
    static const char *const id_keys[] = {"task_id", NULL};
    static const char *const event_keys[] = {"task_id", "after_id", "limit", NULL};
    static const char *const answer_keys[] = {"task_id", "answer", NULL};
    static const char *const dispatch_keys[] = {"subagent_id", "task", "contract", "timeout_seconds", "priority", NULL};
    json_object *request = NULL;
    int timeout = 30;
    if (!strcmp(fn->name, "task_submit")) request = op_request("submit", args, task_keys);
    else if (!strcmp(fn->name, "task_status")) request = op_request("status", args, id_keys);
    else if (!strcmp(fn->name, "task_events")) request = op_request("events", args, event_keys);
    else if (!strcmp(fn->name, "task_answer")) request = op_request("answer", args, answer_keys);
    else if (!strcmp(fn->name, "task_cancel")) request = op_request("cancel", args, id_keys);
    else if (!strcmp(fn->name, "task_artifacts")) request = op_request("artifact_list", args, id_keys);
    else {
        request = op_request("dispatch", args, dispatch_keys);
        json_object *t = json_object_object_get(args, "timeout_seconds");
        timeout = (t ? json_object_get_int(t) : 600) + 30;
    }
    json_object_put(args);
    json_object *reply = daemon_call(request, timeout);
    return call_result(reply, !reply_ok(reply));
}

/* ---------- resources ---------- */

typedef struct { const char *uri; const char *name; const char *description; const char *op; } StaticResource;

static const StaticResource RESOURCES[] = {
    {"asgend://health", "health", "Queue and daemon health.", "health"},
    {"asgend://tasks", "tasks", "Recent tasks with their status.", "list_tasks"},
    {"asgend://plans", "plans", "Project to-dos and goals (global scope).", "plan_list"},
    {"asgend://mcp/servers", "mcp-servers", "MCP servers the daemon uses and their health.", "mcp_status"},
};
#define RESOURCE_COUNT (sizeof(RESOURCES) / sizeof(RESOURCES[0]))

static const struct { const char *template; const char *name; const char *description; } TEMPLATES[] = {
    {"asgend://task/{task_id}", "task", "Status and result of a task."},
    {"asgend://task/{task_id}/events", "task-events", "Events of a task."},
    {"asgend://task/{task_id}/artifacts", "task-artifacts", "Artifacts of a task."},
    {"asgend://task/{task_id}/file/{path}", "task-file", "A text file of the task workspace."},
    {"asgend://docs/connector-sdk/{path}", "connector-sdk-docs",
     "Connector SDK documentation; start with agents/AGENTS.md or agents/llms.txt."},
};

/* Documentation published as resources (spec §10.7): the entry points. */
static const struct { const char *path; const char *name; const char *description; } DOC_RESOURCES[] = {
    {"agents/AGENTS.md", "connector-sdk-agents", "How an agent writes an ASGEND Connector: start here."},
    {"agents/llms.txt", "connector-sdk-llms", "Index of the Connector SDK documentation for language models."},
    {"agents/llms-full.txt", "connector-sdk-llms-full", "The whole Connector SDK documentation in one file."},
    {"agents/errors.md", "connector-sdk-errors", "Connector error codes with causes and fixes."},
    {"reference/protocol.md", "connector-sdk-protocol", "Connector protocol reference: methods, hooks, events, permissions."},
};
#define DOC_RESOURCE_COUNT (sizeof(DOC_RESOURCES) / sizeof(DOC_RESOURCES[0]))

static const char *doc_mime(const char *path) {
    const char *ext = strrchr(path, '.');
    return ext && !strcmp(ext, ".json") ? "application/json" : ext && !strcmp(ext, ".txt") ? "text/plain" : "text/markdown";
}

/* A documentation file below docs_dir; NULL when absent or outside. */
static char *read_doc(const char *relative) {
    if (!docs_dir[0] || !*relative || relative[0] == '/' || strstr(relative, "..") || strlen(relative) > 512) return NULL;
    for (const char *c = relative; *c; ++c)
        if (!(isalnum((unsigned char)*c) || strchr("/._-", *c))) return NULL;
    char path[1600];
    (void)snprintf(path, sizeof(path), "%s/%s", docs_dir, relative);
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    char *text = NULL;
    size_t cap = 0, used = 0, got;
    char chunk[65536];
    while ((got = fread(chunk, 1, sizeof(chunk), f)) > 0 && used < 4u * 1024u * 1024u) {
        char *grown = realloc(text, used + got + 1);
        if (!grown) break;
        text = grown;
        memcpy(text + used, chunk, got);
        used += got;
        cap = used + 1;
    }
    fclose(f);
    if (!text) text = calloc(1, 1);
    else text[used] = '\0';
    (void)cap;
    return text;
}
#define TEMPLATE_COUNT (sizeof(TEMPLATES) / sizeof(TEMPLATES[0]))

static json_object *resources_list(void) {
    json_object *list = json_object_new_array();
    for (size_t i = 0; i < RESOURCE_COUNT; ++i) {
        json_object *r = json_object_new_object();
        json_object_object_add(r, "uri", jstr(RESOURCES[i].uri));
        json_object_object_add(r, "name", jstr(RESOURCES[i].name));
        json_object_object_add(r, "description", jstr(RESOURCES[i].description));
        json_object_object_add(r, "mimeType", jstr("application/json"));
        json_object_array_add(list, r);
    }
    for (size_t i = 0; docs_dir[0] && i < DOC_RESOURCE_COUNT; ++i) {
        json_object *r = json_object_new_object();
        char uri[256];
        (void)snprintf(uri, sizeof(uri), "asgend://docs/connector-sdk/%s", DOC_RESOURCES[i].path);
        json_object_object_add(r, "uri", jstr(uri));
        json_object_object_add(r, "name", jstr(DOC_RESOURCES[i].name));
        json_object_object_add(r, "description", jstr(DOC_RESOURCES[i].description));
        json_object_object_add(r, "mimeType", jstr(doc_mime(DOC_RESOURCES[i].path)));
        json_object_array_add(list, r);
    }
    return list;
}

static json_object *templates_list(void) {
    json_object *list = json_object_new_array();
    for (size_t i = 0; i < TEMPLATE_COUNT; ++i) {
        json_object *r = json_object_new_object();
        json_object_object_add(r, "uriTemplate", jstr(TEMPLATES[i].template));
        json_object_object_add(r, "name", jstr(TEMPLATES[i].name));
        json_object_object_add(r, "description", jstr(TEMPLATES[i].description));
        json_object_object_add(r, "mimeType", jstr(strstr(TEMPLATES[i].template, "/docs/") ? "text/markdown" :
                                                    strstr(TEMPLATES[i].template, "/file/") ? "text/plain" : "application/json"));
        json_object_array_add(list, r);
    }
    return list;
}

static void percent_decode(char *s) {
    char *out = s;
    for (char *p = s; *p; ++p) {
        if (*p == '%' && isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2])) {
            char hex[3] = {p[1], p[2], 0};
            *out++ = (char)strtol(hex, NULL, 16);
            p += 2;
        } else *out++ = *p;
    }
    *out = '\0';
}

static json_object *resource_read(const char *uri, int *rpc_error, const char **rpc_message) {
    if (uri && !strncmp(uri, "asgend://docs/connector-sdk/", 28)) {
        char relative[600];
        (void)snprintf(relative, sizeof(relative), "%s", uri + 28);
        percent_decode(relative);
        char *text = read_doc(relative);
        if (!text) { *rpc_error = INVALID_PARAMS; *rpc_message = "resource not found"; return NULL; }
        json_object *content = json_object_new_object(), *contents = json_object_new_array(), *result = json_object_new_object();
        json_object_object_add(content, "uri", jstr(uri));
        json_object_object_add(content, "mimeType", jstr(doc_mime(relative)));
        json_object_object_add(content, "text", jstr(text));
        free(text);
        json_object_array_add(contents, content);
        json_object_object_add(result, "contents", contents);
        return result;
    }
    json_object *request = NULL;
    const char *mime = "application/json";
    bool file = false;
    for (size_t i = 0; uri && i < RESOURCE_COUNT && !request; ++i) {
        if (strcmp(uri, RESOURCES[i].uri) != 0) continue;
        request = json_object_new_object();
        json_object_object_add(request, "op", jstr(RESOURCES[i].op));
        if (!strcmp(RESOURCES[i].op, "plan_list")) json_object_object_add(request, "scope_id", jstr("global"));
        if (!strcmp(RESOURCES[i].op, "list_tasks")) json_object_object_add(request, "limit", json_object_new_int(100));
    }
    if (!request && uri && !strncmp(uri, "asgend://task/", 14)) {
        char id[128], rest[1024] = "";
        const char *p = uri + 14, *slash = strchr(p, '/');
        size_t n = slash ? (size_t)(slash - p) : strlen(p);
        if (n && n < sizeof(id)) {
            memcpy(id, p, n);
            id[n] = '\0';
            percent_decode(id);
            if (slash) (void)snprintf(rest, sizeof(rest), "%s", slash);
            request = json_object_new_object();
            json_object_object_add(request, "task_id", jstr(id));
            if (!rest[0]) json_object_object_add(request, "op", jstr("status"));
            else if (!strcmp(rest, "/events")) {
                json_object_object_add(request, "op", jstr("events"));
                json_object_object_add(request, "limit", json_object_new_int(500));
            } else if (!strcmp(rest, "/artifacts")) json_object_object_add(request, "op", jstr("artifact_list"));
            else if (!strncmp(rest, "/file/", 6) && rest[6]) {
                percent_decode(rest);
                json_object_object_add(request, "op", jstr("workspace_read"));
                json_object_object_add(request, "path", jstr(rest + 6));
                mime = "text/plain";
                file = true;
            } else { json_object_put(request); request = NULL; }
        }
    }
    if (!request) {
        /* -32602 with the URI, as the resources spec asks for an unknown resource. */
        *rpc_error = INVALID_PARAMS; *rpc_message = "resource not found";
        return NULL;
    }
    json_object *reply = daemon_call(request, 30);
    if (!reply_ok(reply)) {
        const char *why = get_str(reply, "error");
        static _Thread_local char message[256];
        (void)snprintf(message, sizeof(message), "resource unavailable: %.200s", why ? why : "daemon error");
        json_object_put(reply);
        *rpc_error = INVALID_PARAMS; *rpc_message = message;
        return NULL;
    }
    json_object *content = json_object_new_object();
    json_object_object_add(content, "uri", jstr(uri));
    json_object_object_add(content, "mimeType", jstr(mime));
    if (file) json_object_object_add(content, "text", jstr(get_str(reply, "content")));
    else {
        json_object_object_del(reply, "ok");
        if (!strcmp(uri, "asgend://health")) {
            /* External clients see the queue, not the model registry (it may hold node credentials). */
            static const char *const keep[] = {"tasks_by_status", "workers", "draining", "active_connections", "protocol", NULL};
            json_object *summary = json_object_new_object();
            for (size_t i = 0; keep[i]; ++i) {
                json_object *v = json_object_object_get(reply, keep[i]);
                if (v) json_object_object_add(summary, keep[i], json_object_get(v));
            }
            json_object_put(reply);
            reply = summary;
        }
        json_object_object_add(content, "text", jstr(json_object_to_json_string_ext(reply, JSON_C_TO_STRING_PLAIN)));
    }
    json_object_put(reply);
    json_object *contents = json_object_new_array();
    json_object_array_add(contents, content);
    json_object *result = json_object_new_object();
    json_object_object_add(result, "contents", contents);
    return result;
}

/* ---------- protocol ---------- */

typedef struct {
    bool legacy;                 /* stdio connection that completed initialize */
    char legacy_version[16];
} Session;

static json_object *capabilities(void) {
    json_object *caps = json_object_new_object(), *tools = json_object_new_object(), *resources = json_object_new_object();
    json_object_object_add(tools, "listChanged", json_object_new_boolean(false));
    json_object_object_add(resources, "listChanged", json_object_new_boolean(false));
    json_object_object_add(resources, "subscribe", json_object_new_boolean(false));
    json_object_object_add(caps, "tools", tools);
    json_object_object_add(caps, "resources", resources);
    return caps;
}

static json_object *server_info(void) {
    json_object *info = json_object_new_object();
    json_object_object_add(info, "name", jstr(SERVER_NAME));
    json_object_object_add(info, "title", jstr("ASGEND"));
    json_object_object_add(info, "version", jstr(SERVER_VERSION));
    return info;
}

static json_object *error_response(json_object *id, int code, const char *message, json_object *data) {
    json_object *response = json_object_new_object(), *error = json_object_new_object();
    json_object_object_add(response, "jsonrpc", jstr("2.0"));
    json_object_object_add(response, "id", id ? json_object_get(id) : NULL);
    json_object_object_add(error, "code", json_object_new_int(code));
    json_object_object_add(error, "message", jstr(message));
    if (data) json_object_object_add(error, "data", data);
    json_object_object_add(response, "error", error);
    return response;
}

static json_object *unsupported_version(json_object *id, const char *requested) {
    json_object *data = json_object_new_object(), *supported = json_object_new_array();
    json_object_array_add(supported, jstr(MODERN_VERSION));
    for (size_t i = 0; i < HANDSHAKE_COUNT; ++i) json_object_array_add(supported, jstr(HANDSHAKE_VERSIONS[i]));
    json_object_object_add(data, "supported", supported);
    json_object_object_add(data, "requested", jstr(requested));
    return error_response(id, UNSUPPORTED_PROTOCOL_VERSION, "Unsupported protocol version", data);
}

/* Handles one JSON-RPC message. Returns the response (NULL for notifications).
   headers: lowercase HTTP header values or NULL on stdio. */
typedef struct { const char *protocol_version; const char *method; const char *name; } HttpHeaders;

static json_object *handle_message(Session *session, json_object *message, const HttpHeaders *headers, int *http_status) {
    *http_status = 200;
    if (!json_object_is_type(message, json_type_object)) { *http_status = 400; return error_response(NULL, INVALID_REQUEST, "invalid request", NULL); }
    json_object *id = json_object_object_get(message, "id");
    const char *method = get_str(message, "method");
    bool has_id = json_object_object_get_ex(message, "id", NULL);
    if (!method) {
        if (has_id) return NULL;   /* a response: this server sends no requests */
        *http_status = 400;
        return error_response(NULL, INVALID_REQUEST, "missing method", NULL);
    }
    if (!has_id) { *http_status = 202; return NULL; }   /* notifications: initialized, cancelled */
    json_object *params = json_object_object_get(message, "params");
    json_object *meta = json_object_object_get(params, "_meta");
    const char *version = get_str(meta, "io.modelcontextprotocol/protocolVersion");

    /* The era of this request: an explicit envelope makes it modern. */
    bool modern = version != NULL || (!session->legacy && strcmp(method, "initialize") != 0 &&
                                      !(headers && is_handshake_version(headers->protocol_version)));
    if (modern) {
        if (!json_object_is_type(meta, json_type_object) || !version ||
            !json_object_object_get_ex(meta, "io.modelcontextprotocol/clientCapabilities", NULL)) {
            *http_status = 400;
            return error_response(id, INVALID_PARAMS, "params._meta must carry io.modelcontextprotocol/protocolVersion and "
                                  "io.modelcontextprotocol/clientCapabilities", NULL);
        }
        if (headers) {
            const char *name_key = !strcmp(method, "tools/call") || !strcmp(method, "prompts/get") ? "name"
                                 : !strcmp(method, "resources/read") ? "uri" : NULL;
            const char *body_name = name_key ? get_str(params, name_key) : NULL;
            if ((headers->protocol_version && strcmp(headers->protocol_version, version) != 0) ||
                (headers->method && strcmp(headers->method, method) != 0) ||
                (body_name && headers->name && strcmp(headers->name, body_name) != 0)) {
                *http_status = 400;
                return error_response(id, HEADER_MISMATCH, "HTTP headers do not match the request body", NULL);
            }
        }
        if (strcmp(version, MODERN_VERSION) != 0) { *http_status = 400; return unsupported_version(id, version); }
    }

    json_object *result = NULL;
    int rpc_error = 0;
    const char *rpc_message = NULL;
    bool cacheable = false;
    if (!strcmp(method, "server/discover")) {
        result = json_object_new_object();
        json_object *versions = json_object_new_array();
        json_object_array_add(versions, jstr(MODERN_VERSION));
        json_object_object_add(result, "supportedVersions", versions);
        json_object_object_add(result, "capabilities", capabilities());
        json_object_object_add(result, "instructions", jstr(INSTRUCTIONS));
        json_object *rmeta = json_object_new_object();
        json_object_object_add(rmeta, "io.modelcontextprotocol/serverInfo", server_info());
        json_object_object_add(result, "_meta", rmeta);
        cacheable = true;
    } else if (!strcmp(method, "initialize") && !modern) {
        const char *requested = get_str(params, "protocolVersion");
        const char *chosen = is_handshake_version(requested) ? requested : HANDSHAKE_VERSIONS[0];
        session->legacy = true;
        (void)snprintf(session->legacy_version, sizeof(session->legacy_version), "%s", chosen);
        result = json_object_new_object();
        json_object_object_add(result, "protocolVersion", jstr(chosen));
        json_object_object_add(result, "capabilities", capabilities());
        json_object_object_add(result, "serverInfo", server_info());
        json_object_object_add(result, "instructions", jstr(INSTRUCTIONS));
    } else if (!strcmp(method, "ping") && !modern) {
        result = json_object_new_object();
    } else if (!strcmp(method, "tools/list")) {
        result = json_object_new_object();
        json_object_object_add(result, "tools", functions_list());
        cacheable = true;
    } else if (!strcmp(method, "tools/call")) {
        result = functions_call(params, &rpc_error, &rpc_message);
    } else if (!strcmp(method, "resources/list")) {
        result = json_object_new_object();
        json_object_object_add(result, "resources", resources_list());
        cacheable = true;
    } else if (!strcmp(method, "resources/templates/list")) {
        result = json_object_new_object();
        json_object_object_add(result, "resourceTemplates", templates_list());
        cacheable = true;
    } else if (!strcmp(method, "resources/read")) {
        result = resource_read(get_str(params, "uri"), &rpc_error, &rpc_message);
        /* Task state changes as it runs: immediately stale, private. */
        cacheable = result != NULL;
    } else {
        rpc_error = METHOD_NOT_FOUND;
        rpc_message = "method not found";
    }
    if (!result) {
        if (rpc_error == METHOD_NOT_FOUND) *http_status = 404;
        else if (rpc_error == INVALID_PARAMS) *http_status = 400;
        return error_response(id, rpc_error ? rpc_error : INTERNAL_ERROR, rpc_message ? rpc_message : "internal error", NULL);
    }
    if (modern) {
        json_object_object_add(result, "resultType", jstr("complete"));
        if (cacheable) {
            /* Static catalogs may be cached a minute; resource contents never. */
            bool catalog = strcmp(method, "resources/read") != 0;
            json_object_object_add(result, "ttlMs", json_object_new_int(catalog ? 60000 : 0));
            json_object_object_add(result, "cacheScope", jstr("private"));
        }
    }
    json_object *response = json_object_new_object();
    json_object_object_add(response, "jsonrpc", jstr("2.0"));
    json_object_object_add(response, "id", json_object_get(id));
    json_object_object_add(response, "result", result);
    return response;
}

/* ---------- stdio transport ---------- */

static int run_stdio(void) {
    Session session = {0};
    char *line = NULL;
    size_t cap = 0;
    ssize_t n;
    while ((n = getline(&line, &cap, stdin)) >= 0) {
        if (n > MAX_BODY) continue;
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = '\0';
        if (!n) continue;
        json_object *message = json_tokener_parse(line);
        int status = 0;
        json_object *response = message ? handle_message(&session, message, NULL, &status)
                                        : error_response(NULL, PARSE_ERROR, "parse error", NULL);
        if (response) {
            const char *text = json_object_to_json_string_ext(response, JSON_C_TO_STRING_PLAIN);
            fputs(text, stdout);
            fputc('\n', stdout);
            fflush(stdout);
            json_object_put(response);
        }
        json_object_put(message);
    }
    free(line);
    return 0;
}

/* ---------- Streamable HTTP transport ---------- */

static void http_reply(int fd, int status, const char *content_type, const char *body, const char *extra_headers) {
    const char *reason = status == 200 ? "OK" : status == 202 ? "Accepted" : status == 400 ? "Bad Request" :
                         status == 401 ? "Unauthorized" : status == 403 ? "Forbidden" : status == 404 ? "Not Found" :
                         status == 405 ? "Method Not Allowed" : status == 413 ? "Payload Too Large" : "Error";
    char head[512];
    size_t length = body ? strlen(body) : 0;
    int n = snprintf(head, sizeof(head), "HTTP/1.1 %d %s\r\n%s%s%sContent-Length: %zu\r\nConnection: close\r\n%s\r\n",
                     status, reason, content_type ? "Content-Type: " : "", content_type ? content_type : "",
                     content_type ? "\r\n" : "", length, extra_headers ? extra_headers : "");
    if (n > 0 && send_all(fd, head, (size_t)n) == 0 && length) (void)send_all(fd, body, length);
}

static const char *header_value(const char *headers, const char *name, char *out, size_t cap) {
    size_t name_len = strlen(name);
    for (const char *line = headers; line && *line;) {
        const char *end = strstr(line, "\r\n");
        if (!end) break;
        if ((size_t)(end - line) > name_len && !strncasecmp(line, name, name_len) && line[name_len] == ':') {
            const char *v = line + name_len + 1;
            while (*v == ' ' || *v == '\t') ++v;
            size_t len = (size_t)(end - v);
            if (len >= cap) len = cap - 1;
            memcpy(out, v, len);
            out[len] = '\0';
            return out;
        }
        line = end + 2;
    }
    return NULL;
}

static bool origin_allowed(const char *origin) {
    /* DNS-rebinding protection: browsers send Origin; only loopback origins pass. */
    if (!origin) return true;
    const char *allowed[] = {"http://127.0.0.1", "http://localhost", "http://[::1]", "https://127.0.0.1", "https://localhost"};
    for (size_t i = 0; i < sizeof(allowed) / sizeof(allowed[0]); ++i) {
        size_t n = strlen(allowed[i]);
        if (!strncasecmp(origin, allowed[i], n) && (origin[n] == '\0' || origin[n] == ':')) return true;
    }
    return false;
}

static void *http_connection(void *arg) {
    int fd = (int)(intptr_t)arg;
    struct timeval tv = {.tv_sec = 30, .tv_usec = 0};
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    size_t cap = 16384, used = 0;
    char *buffer = malloc(cap + 1);
    char *body = NULL;
    size_t header_len = 0, content_length = 0;
    while (buffer) {
        ssize_t n = recv(fd, buffer + used, cap - used, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        used += (size_t)n;
        buffer[used] = '\0';
        if (!header_len) {
            char *end = strstr(buffer, "\r\n\r\n");
            if (!end) { if (used == cap) break; continue; }
            header_len = (size_t)(end - buffer) + 4;
            char value[32];
            content_length = header_value(strchr(buffer, '\n') + 1, "Content-Length", value, sizeof(value)) ? strtoul(value, NULL, 10) : 0;
            if (content_length > MAX_BODY) { http_reply(fd, 413, NULL, NULL, NULL); goto done; }
            if (header_len + content_length > cap) {
                char *grown = realloc(buffer, header_len + content_length + 1);
                if (!grown) goto done;
                buffer = grown;
                cap = header_len + content_length;
            }
        }
        if (header_len && used >= header_len + content_length) break;
    }
    if (!buffer || !header_len || used < header_len + content_length) goto done;
    buffer[header_len - 2] = '\0';
    body = buffer + header_len;
    body[content_length] = '\0';
    const char *headers = strchr(buffer, '\n') + 1;
    char origin[256], auth[1024], protocol[32], method_header[128], name_header[1024], accept[256];
    if (!origin_allowed(header_value(headers, "Origin", origin, sizeof(origin)))) { http_reply(fd, 403, NULL, NULL, NULL); goto done; }
    if (http_token) {
        const char *given = header_value(headers, "Authorization", auth, sizeof(auth));
        if (!given || strncasecmp(given, "Bearer ", 7) != 0 || strcmp(given + 7, http_token) != 0) {
            http_reply(fd, 401, "application/json", "{\"error\":\"unauthorized\"}", "WWW-Authenticate: Bearer\r\n");
            goto done;
        }
    }
    if (strncmp(buffer, "POST ", 5) != 0) {
        /* No server-initiated stream: this server sends nothing outside responses. */
        http_reply(fd, 405, NULL, NULL, "Allow: POST\r\n");
        goto done;
    }
    (void)header_value(headers, "Accept", accept, sizeof(accept));
    HttpHeaders hh = {
        .protocol_version = header_value(headers, "MCP-Protocol-Version", protocol, sizeof(protocol)),
        .method = header_value(headers, "Mcp-Method", method_header, sizeof(method_header)),
        .name = header_value(headers, "Mcp-Name", name_header, sizeof(name_header)),
    };
    json_object *message = json_tokener_parse(body);
    Session session = {0};   /* stateless: no session spans requests */
    int status = 200;
    json_object *response = message ? handle_message(&session, message, &hh, &status)
                                    : (status = 400, error_response(NULL, PARSE_ERROR, "parse error", NULL));
    if (response) {
        http_reply(fd, status, "application/json", json_object_to_json_string_ext(response, JSON_C_TO_STRING_PLAIN), NULL);
        json_object_put(response);
    } else http_reply(fd, 202, NULL, NULL, NULL);
    json_object_put(message);
done:
    free(buffer);
    close(fd);
    atomic_fetch_sub(&http_connections, 1);
    return NULL;
}

static int run_http(const char *bind_address, int port) {
    int listener = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    int one = 1;
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    if (listener < 0 || inet_pton(AF_INET, bind_address, &addr.sin_addr) != 1 ||
        setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) != 0 ||
        bind(listener, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(listener, 64) != 0) {
        fprintf(stderr, "asgend-mcp: cannot listen on %s:%d: %s\n", bind_address, port, strerror(errno));
        return 1;
    }
    fprintf(stderr, "asgend-mcp: Streamable HTTP on http://%s:%d/mcp\n", bind_address, port);
    for (;;) {
        int fd = accept4(listener, NULL, NULL, SOCK_CLOEXEC);
        if (fd < 0) { if (errno == EINTR) continue; break; }
        if (atomic_fetch_add(&http_connections, 1) >= MAX_HTTP_CONNECTIONS) {
            atomic_fetch_sub(&http_connections, 1);
            http_reply(fd, 503, NULL, NULL, "Retry-After: 1\r\n");
            close(fd);
            continue;
        }
        pthread_t thread;
        if (pthread_create(&thread, NULL, http_connection, (void *)(intptr_t)fd) != 0) {
            atomic_fetch_sub(&http_connections, 1);
            close(fd);
            continue;
        }
        (void)pthread_detach(thread);
    }
    close(listener);
    return 1;
}

/* ---------- main ---------- */

static void usage(void) {
    fprintf(stderr,
        "usage: asgend-mcp [stdio | http [--bind ADDR] [--port N] [--http-token-env NAME]]\n"
        "                  [--socket PATH | --host HOST --port-daemon N] [--token-env NAME] [--docs DIR]\n"
        "Defaults: stdio; daemon from ASGEND_SOCKET or ASGEND_HOST/ASGEND_PORT (127.0.0.1:8765);\n"
        "daemon token from $ASGEND_TOKEN; HTTP binds 127.0.0.1:8770.\n");
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    const char *mode = "stdio", *bind_address = "127.0.0.1", *token_env = "ASGEND_TOKEN", *http_token_env = NULL;
    int http_port = 8770;
    const char *env;
#ifdef ASGEND_DOCS_DIR_DEFAULT
    (void)snprintf(docs_dir, sizeof(docs_dir), "%s", ASGEND_DOCS_DIR_DEFAULT);
#endif
    if ((env = getenv("ASGEND_DOCS_DIR")) && *env) (void)snprintf(docs_dir, sizeof(docs_dir), "%s", env);
    if ((env = getenv("ASGEND_SOCKET")) && *env) (void)snprintf(daemon_target.socket_path, sizeof(daemon_target.socket_path), "%s", env);
    (void)snprintf(daemon_target.host, sizeof(daemon_target.host), "%s", (env = getenv("ASGEND_HOST")) && *env ? env : "127.0.0.1");
    (void)snprintf(daemon_target.port, sizeof(daemon_target.port), "%s", (env = getenv("ASGEND_PORT")) && *env ? env : "8765");
    for (int i = 1; i < argc; ++i) {
        const char *a = argv[i];
        bool has_value = i + 1 < argc;
        if (!strcmp(a, "stdio") || !strcmp(a, "http")) mode = a;
        else if (!strcmp(a, "--bind") && has_value) bind_address = argv[++i];
        else if (!strcmp(a, "--port") && has_value) http_port = atoi(argv[++i]);
        else if (!strcmp(a, "--http-token-env") && has_value) http_token_env = argv[++i];
        else if (!strcmp(a, "--socket") && has_value) (void)snprintf(daemon_target.socket_path, sizeof(daemon_target.socket_path), "%s", argv[++i]);
        else if (!strcmp(a, "--host") && has_value) { (void)snprintf(daemon_target.host, sizeof(daemon_target.host), "%s", argv[++i]); daemon_target.socket_path[0] = '\0'; }
        else if (!strcmp(a, "--port-daemon") && has_value) { (void)snprintf(daemon_target.port, sizeof(daemon_target.port), "%s", argv[++i]); daemon_target.socket_path[0] = '\0'; }
        else if (!strcmp(a, "--token-env") && has_value) token_env = argv[++i];
        else if (!strcmp(a, "--docs") && has_value) (void)snprintf(docs_dir, sizeof(docs_dir), "%s", argv[++i]);
        else { usage(); return a[0] == '-' && (!strcmp(a, "-h") || !strcmp(a, "--help")) ? 0 : 2; }
    }
    daemon_target.token = getenv(token_env);
    if (docs_dir[0]) {
        /* Publish the documentation only where it is installed. */
        char probe[1100];
        (void)snprintf(probe, sizeof(probe), "%s/agents/AGENTS.md", docs_dir);
        if (access(probe, R_OK) != 0) docs_dir[0] = '\0';
    }
    if (http_token_env) {
        http_token = getenv(http_token_env);
        if (!http_token || !*http_token) { fprintf(stderr, "asgend-mcp: %s is not set\n", http_token_env); return 2; }
    }
    if (!strcmp(mode, "http")) {
        if (http_port <= 0 || http_port > 65535) { usage(); return 2; }
        bool loopback = !strcmp(bind_address, "127.0.0.1") || !strncmp(bind_address, "127.", 4);
        if (!loopback && !http_token) {
            fprintf(stderr, "asgend-mcp: a non-loopback --bind needs --http-token-env\n");
            return 2;
        }
        return run_http(bind_address, http_port);
    }
    return run_stdio();
}
