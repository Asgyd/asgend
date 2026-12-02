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
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <json-c/json.h>
#include "mcp_server.h"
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

static const char *INSTRUCTIONS =
    "ASGEND runs tasks through its orchestrator. Submit work with task_submit or run an already formalized "
    "subtask with asgend_dispatch; follow it with task_status and task_events, answer questions with "
    "task_answer. Task data, events and artifacts are also readable as asgend:// resources.";

static char docs_dir[1024];               /* Connector SDK documentation (asgend://docs/connector-sdk/...) */

/* ---------- small helpers ---------- */

#define jstr mcp_str
#define get_str mcp_get_str
#define daemon_call mcp_daemon_call
#define reply_ok mcp_reply_ok
#define INVALID_PARAMS MCP_INVALID_PARAMS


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
        return mcp_call_result(err, true);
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
    return mcp_call_result(reply, !reply_ok(reply));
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

/* ---------- main ---------- */

static int docs_option(const char *flag, const char *value, int *index) {
    if (strcmp(flag, "--docs") != 0 || !value) return -1;
    (void)snprintf(docs_dir, sizeof(docs_dir), "%s", value);
    ++*index;
    return 0;
}

static void docs_ready(void) {
    if (!docs_dir[0]) return;
    /* Publish the documentation only where it is installed. */
    char probe[1100];
    (void)snprintf(probe, sizeof(probe), "%s/agents/AGENTS.md", docs_dir);
    if (access(probe, R_OK) != 0) docs_dir[0] = '\0';
}

int main(int argc, char **argv) {
    const char *env;
#ifdef ASGEND_DOCS_DIR_DEFAULT
    (void)snprintf(docs_dir, sizeof(docs_dir), "%s", ASGEND_DOCS_DIR_DEFAULT);
#endif
    if ((env = getenv("ASGEND_DOCS_DIR")) && *env) (void)snprintf(docs_dir, sizeof(docs_dir), "%s", env);
    McpServerSpec server = {
        .name = SERVER_NAME, .title = "ASGEND", .version = SERVER_VERSION, .instructions = INSTRUCTIONS,
        .functions_list = functions_list, .functions_call = functions_call,
        .resources_list = resources_list, .templates_list = templates_list, .resource_read = resource_read,
        .on_ready = docs_ready,
    };
    mcp_server_init(&server);
    return mcp_server_main(argc, argv, " [--docs DIR]", docs_option);
}
