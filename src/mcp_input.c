/* MCP client primitives (spec §9): roots, sampling and elicitation.
 *
 * MCP 2026-07-28 has no server-to-client requests: a server that needs input
 * answers tools/call, prompts/get or resources/read with
 *   {"resultType":"input_required","inputRequests":{key: request},"requestState":...}
 * and the client retries the same request with "inputResponses":{key: result}.
 * Servers of earlier revisions send the same requests over the back channel.
 * Both paths are answered here:
 *   roots/list               the task workspace (the only root a server may see)
 *   sampling/createMessage   one completion from an ASGEND model (text only)
 *   elicitation/create       a form shown to the user through a task event and
 *                            answered with the mcp.elicitation.respond RPC
 */
#include "mcp_input.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MAX_PENDING 64

static void set_error(char *dst, size_t cap, const char *message) {
    if (dst && cap) (void)snprintf(dst, cap, "%s", message);
}

static const char *str(json_object *obj, const char *key) {
    json_object *value = NULL;
    return json_object_object_get_ex(obj, key, &value) && json_object_is_type(value, json_type_string)
         ? json_object_get_string(value) : NULL;
}

static void task_event(Runtime *rt, const char *type, const char *message, json_object *payload) {
    const char *task_id = llm_get_active_task();
    if (rt && task_id && *task_id) (void)db_append_task_event(rt, task_id, type, "mcp", message, payload);
}

/* ---- roots/list ---- */

static void file_uri(const char *path, char *out, size_t cap) {
    size_t used = (size_t)snprintf(out, cap, "file://");
    for (const unsigned char *p = (const unsigned char *)path; *p && used + 4 < cap; ++p) {
        if (isalnum(*p) || *p == '/' || *p == '-' || *p == '_' || *p == '.' || *p == '~') out[used++] = (char)*p;
        else { int n = snprintf(out + used, cap - used, "%%%02X", *p); if (n > 0) used += (size_t)n; }
    }
    out[used < cap ? used : cap - 1] = '\0';
}

static json_object *roots_result(Runtime *rt, const MCPServer *server) {
    char workspace[AO_MAX_PATH] = "";
    const char *task_id = llm_get_active_task();
    if (rt && task_id && *task_id) (void)db_task_workspace_path(rt, task_id, workspace, sizeof(workspace));
    const char *path = workspace[0] ? workspace : (server->workspace_root[0] ? server->workspace_root : "/");
    char uri[AO_MAX_PATH * 3 + 16];
    file_uri(path, uri, sizeof(uri));
    json_object *result = json_object_new_object(), *roots = json_object_new_array(), *root = json_object_new_object();
    json_object_object_add(root, "uri", json_object_new_string(uri));
    json_object_object_add(root, "name", json_object_new_string(workspace[0] ? "ASGEND task workspace" : "ASGEND workspace"));
    json_object_array_add(roots, root);
    json_object_object_add(result, "roots", roots);
    return result;
}

/* ---- sampling/createMessage ---- */

/* Text of a content block or array of blocks; NULL if any block is not text. */
static char *content_text(json_object *content) {
    json_object *items = content;
    bool single = json_object_is_type(content, json_type_object);
    size_t count = single ? 1 : (json_object_is_type(content, json_type_array) ? json_object_array_length(content) : 0);
    size_t cap = 1;
    for (size_t i = 0; i < count; ++i) {
        json_object *item = single ? items : json_object_array_get_idx(items, i);
        const char *type = str(item, "type"), *text = str(item, "text");
        if (!type || strcmp(type, "text") != 0 || !text) return NULL;
        cap += strlen(text) + 1;
    }
    char *out = calloc(1, cap);
    for (size_t i = 0; out && i < count; ++i) {
        json_object *item = single ? items : json_object_array_get_idx(items, i);
        if (i) strcat(out, "\n");
        strcat(out, str(item, "text"));
    }
    return out;
}

static json_object *sampling_result(Runtime *rt, const MCPServer *server, json_object *params, char *err, size_t err_size) {
    if (!server->config.allow_sampling) { set_error(err, err_size, "sampling is disabled for this MCP server"); return NULL; }
    json_object *in = NULL;
    if (!json_object_object_get_ex(params, "messages", &in) || !json_object_is_type(in, json_type_array) || !json_object_array_length(in)) {
        set_error(err, err_size, "sampling/createMessage needs a non-empty messages array"); return NULL;
    }
    json_object *messages = json_object_new_array();
    const char *system = str(params, "systemPrompt");
    if (system && *system) {
        json_object *m = json_object_new_object();
        json_object_object_add(m, "role", json_object_new_string("system"));
        json_object_object_add(m, "content", json_object_new_string(system));
        json_object_array_add(messages, m);
    }
    for (size_t i = 0; i < json_object_array_length(in); ++i) {
        json_object *item = json_object_array_get_idx(in, i);
        const char *role = str(item, "role");
        char *text = content_text(json_object_object_get(item, "content"));
        if (!role || (strcmp(role, "user") && strcmp(role, "assistant")) || !text) {
            free(text);
            json_object_put(messages);
            set_error(err, err_size, "sampling supports user/assistant messages with text content only");
            return NULL;
        }
        json_object *m = json_object_new_object();
        json_object_object_add(m, "role", json_object_new_string(role));
        json_object_object_add(m, "content", json_object_new_string(text));
        json_object_array_add(messages, m);
        free(text);
    }
    char model[AO_MAX_ID] = "";
    const char *chosen = models_choose_task_model(rt, "fast", model, sizeof(model));
    const char *model_id = chosen && *chosen ? chosen : rt->config.default_model_id;
    char llm_err[512] = {0};
    json_object *reply = llm_chat_model(rt, model_id, false, messages, NULL, llm_err, sizeof(llm_err));
    json_object_put(messages);
    if (!reply) { set_error(err, err_size, llm_err[0] ? llm_err : "the sampling model did not answer"); return NULL; }
    const char *text = str(reply, "content");
    json_object *result = json_object_new_object(), *content = json_object_new_object();
    json_object_object_add(content, "type", json_object_new_string("text"));
    json_object_object_add(content, "text", json_object_new_string(text ? text : ""));
    json_object_object_add(result, "role", json_object_new_string("assistant"));
    json_object_object_add(result, "content", content);
    json_object_object_add(result, "model", json_object_new_string(model_id && *model_id ? model_id : "asgend"));
    json_object_object_add(result, "stopReason", json_object_new_string("endTurn"));
    json_object_put(reply);
    json_object *payload = json_object_new_object();
    json_object_object_add(payload, "server", json_object_new_string(server->config.name));
    json_object_object_add(payload, "model", json_object_new_string(model_id ? model_id : ""));
    task_event(rt, "mcp_sampling", "An MCP server sampled an ASGEND model.", payload);
    json_object_put(payload);
    return result;
}

/* ---- elicitation/create: broker between the waiting call and the user ---- */

typedef struct {
    bool used;
    bool answered;
    char id[48];
    char task_id[AO_MAX_ID];
    char server[AO_MAX_NAME];
    json_object *request;   /* {message, requestedSchema} */
    json_object *response;  /* ElicitResult once answered */
} Pending;

static pthread_mutex_t pending_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pending_cond = PTHREAD_COND_INITIALIZER;
static Pending pending[MAX_PENDING];
static unsigned long pending_serial;

static json_object *elicit_result(const char *action, json_object *content) {
    json_object *result = json_object_new_object();
    json_object_object_add(result, "action", json_object_new_string(action));
    if (content) json_object_object_add(result, "content", content);
    return result;
}

/* Content must be an object of primitive values matching the requested schema. */
static bool content_matches(json_object *schema, json_object *content, char *why, size_t why_size) {
    if (!json_object_is_type(content, json_type_object)) { set_error(why, why_size, "content must be an object"); return false; }
    json_object *properties = json_object_object_get(schema, "properties"), *required = json_object_object_get(schema, "required");
    for (size_t i = 0; json_object_is_type(required, json_type_array) && i < json_object_array_length(required); ++i) {
        const char *name = json_object_get_string(json_object_array_get_idx(required, i));
        if (name && !json_object_object_get_ex(content, name, NULL)) {
            (void)snprintf(why, why_size, "missing required field '%.80s'", name); return false;
        }
    }
    json_object_object_foreach(content, key, value) {
        json_object *property = NULL;
        if (!json_object_is_type(properties, json_type_object) || !json_object_object_get_ex(properties, key, &property)) {
            (void)snprintf(why, why_size, "field '%.80s' is not in the requested schema", key); return false;
        }
        const char *type = str(property, "type");
        bool ok = !type ||
            (!strcmp(type, "string") && json_object_is_type(value, json_type_string)) ||
            (!strcmp(type, "boolean") && json_object_is_type(value, json_type_boolean)) ||
            (!strcmp(type, "integer") && json_object_is_type(value, json_type_int)) ||
            (!strcmp(type, "number") && (json_object_is_type(value, json_type_int) || json_object_is_type(value, json_type_double))) ||
            (!strcmp(type, "array") && json_object_is_type(value, json_type_array));
        json_object *choices = json_object_object_get(property, "enum");
        if (ok && json_object_is_type(choices, json_type_array) && json_object_is_type(value, json_type_string)) {
            ok = false;
            for (size_t i = 0; i < json_object_array_length(choices) && !ok; ++i)
                ok = !strcmp(json_object_get_string(json_object_array_get_idx(choices, i)), json_object_get_string(value));
        }
        if (!ok) { (void)snprintf(why, why_size, "field '%.80s' has the wrong type or value", key); return false; }
    }
    return true;
}

static json_object *elicitation_result(Runtime *rt, const MCPServer *server, json_object *params, char *err, size_t err_size) {
    const char *mode = str(params, "mode");
    const char *message = str(params, "message");
    const char *task_id = llm_get_active_task();
    json_object *payload = json_object_new_object();
    json_object_object_add(payload, "server", json_object_new_string(server->config.name));
    json_object_object_add(payload, "message", json_object_new_string(message ? message : ""));
    if (!server->config.allow_elicitation || server->config.elicitation_timeout_seconds == 0 || !task_id || !*task_id ||
        (mode && !strcmp(mode, "url"))) {
        /* URL mode needs a browser outside the agent; a disabled or task-less call cannot ask anyone. */
        if (mode && !strcmp(mode, "url")) json_object_object_add(payload, "url", json_object_get(json_object_object_get(params, "url")));
        task_event(rt, "mcp_elicitation_declined", "An MCP server asked for user input that ASGEND cannot collect here; declined.", payload);
        json_object_put(payload);
        return elicit_result("decline", NULL);
    }
    if (!message || !json_object_is_type(json_object_object_get(params, "requestedSchema"), json_type_object)) {
        json_object_put(payload);
        set_error(err, err_size, "elicitation/create needs message and requestedSchema");
        return NULL;
    }
    pthread_mutex_lock(&pending_mutex);
    Pending *slot = NULL;
    for (size_t i = 0; i < MAX_PENDING && !slot; ++i) if (!pending[i].used) slot = &pending[i];
    if (!slot) {
        pthread_mutex_unlock(&pending_mutex);
        json_object_put(payload);
        return elicit_result("cancel", NULL);
    }
    memset(slot, 0, sizeof(*slot));
    slot->used = true;
    (void)snprintf(slot->id, sizeof(slot->id), "el-%lx-%lu", (unsigned long)time(NULL), ++pending_serial);
    (void)snprintf(slot->task_id, sizeof(slot->task_id), "%s", task_id);
    (void)snprintf(slot->server, sizeof(slot->server), "%s", server->config.name);
    slot->request = json_object_new_object();
    json_object_object_add(slot->request, "message", json_object_new_string(message));
    json_object_object_add(slot->request, "requestedSchema", json_object_get(json_object_object_get(params, "requestedSchema")));
    char id[48];
    (void)snprintf(id, sizeof(id), "%s", slot->id);
    pthread_mutex_unlock(&pending_mutex);

    json_object_object_add(payload, "elicitation_id", json_object_new_string(id));
    json_object_object_add(payload, "requestedSchema", json_object_get(json_object_object_get(params, "requestedSchema")));
    json_object_object_add(payload, "timeout_seconds", json_object_new_int(server->config.elicitation_timeout_seconds));
    task_event(rt, "mcp_elicitation_requested", "An MCP server asks the user to fill in a form.", payload);
    json_object_put(payload);

    struct timespec deadline;
    (void)clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += server->config.elicitation_timeout_seconds;
    json_object *response = NULL;
    const char *outcome = "cancel";
    pthread_mutex_lock(&pending_mutex);
    for (;;) {
        Pending *mine = NULL;
        for (size_t i = 0; i < MAX_PENDING && !mine; ++i) if (pending[i].used && !strcmp(pending[i].id, id)) mine = &pending[i];
        if (!mine) break;
        if (mine->answered) {
            response = mine->response;
            mine->response = NULL;
            outcome = "answered";
        }
        bool cancelled = db_task_cancelled(rt, mine->task_id) > 0;
        struct timespec now;
        (void)clock_gettime(CLOCK_REALTIME, &now);
        bool expired = now.tv_sec > deadline.tv_sec || (now.tv_sec == deadline.tv_sec && now.tv_nsec >= deadline.tv_nsec);
        if (response || cancelled || expired) {
            if (!response) outcome = cancelled ? "task cancelled" : "timed out";
            json_object_put(mine->request);
            json_object_put(mine->response);
            memset(mine, 0, sizeof(*mine));
            break;
        }
        struct timespec step = now;
        step.tv_nsec += 500000000L;
        if (step.tv_nsec >= 1000000000L) { step.tv_sec += 1; step.tv_nsec -= 1000000000L; }
        (void)pthread_cond_timedwait(&pending_cond, &pending_mutex, &step);
    }
    pthread_mutex_unlock(&pending_mutex);
    json_object *done = json_object_new_object();
    json_object_object_add(done, "elicitation_id", json_object_new_string(id));
    json_object_object_add(done, "outcome", json_object_new_string(response ? str(response, "action") : outcome));
    task_event(rt, "mcp_elicitation_completed", "The MCP form request is closed.", done);
    json_object_put(done);
    return response ? response : elicit_result("cancel", NULL);
}

int mcp_elicitation_respond(const char *elicitation_id, const char *action, json_object *content, char *err, size_t err_size) {
    if (!elicitation_id || !action || (strcmp(action, "accept") && strcmp(action, "decline") && strcmp(action, "cancel"))) {
        set_error(err, err_size, "elicitation_id and action (accept, decline or cancel) are required"); return -1;
    }
    pthread_mutex_lock(&pending_mutex);
    Pending *slot = NULL;
    for (size_t i = 0; i < MAX_PENDING && !slot; ++i) if (pending[i].used && !strcmp(pending[i].id, elicitation_id)) slot = &pending[i];
    if (!slot || slot->answered) {
        pthread_mutex_unlock(&pending_mutex);
        set_error(err, err_size, slot ? "this elicitation is already answered" : "unknown or expired elicitation_id");
        return -1;
    }
    char why[160] = {0};
    if (!strcmp(action, "accept") && !content_matches(json_object_object_get(slot->request, "requestedSchema"), content, why, sizeof(why))) {
        pthread_mutex_unlock(&pending_mutex);
        set_error(err, err_size, why);
        return -1;
    }
    slot->response = elicit_result(action, !strcmp(action, "accept") ? json_object_get(content) : NULL);
    slot->answered = true;
    pthread_cond_broadcast(&pending_cond);
    pthread_mutex_unlock(&pending_mutex);
    return 0;
}

json_object *mcp_elicitations_pending(const char *task_id) {
    json_object *list = json_object_new_array();
    pthread_mutex_lock(&pending_mutex);
    for (size_t i = 0; list && i < MAX_PENDING; ++i) {
        if (!pending[i].used || pending[i].answered || (task_id && *task_id && strcmp(task_id, pending[i].task_id))) continue;
        json_object *item = json_object_new_object();
        json_object_object_add(item, "elicitation_id", json_object_new_string(pending[i].id));
        json_object_object_add(item, "task_id", json_object_new_string(pending[i].task_id));
        json_object_object_add(item, "server", json_object_new_string(pending[i].server));
        json_object_object_add(item, "message", json_object_get(json_object_object_get(pending[i].request, "message")));
        json_object_object_add(item, "requestedSchema", json_object_get(json_object_object_get(pending[i].request, "requestedSchema")));
        json_object_array_add(list, item);
    }
    pthread_mutex_unlock(&pending_mutex);
    return list;
}

/* ---- dispatch ---- */

json_object *mcp_input_answer(Runtime *rt, const MCPServer *server, const char *method, json_object *params,
                              char *err, size_t err_size) {
    if (!method) { set_error(err, err_size, "input request without method"); return NULL; }
    if (!strcmp(method, "roots/list")) return roots_result(rt, server);
    if (!strcmp(method, "sampling/createMessage")) return sampling_result(rt, server, params, err, err_size);
    if (!strcmp(method, "elicitation/create")) return elicitation_result(rt, server, params, err, err_size);
    if (err && err_size) (void)snprintf(err, err_size, "unsupported input request '%.80s'", method);
    return NULL;
}

json_object *mcp_input_fulfill(Runtime *rt, const MCPServer *server, json_object *input_requests, char *err, size_t err_size) {
    json_object *responses = json_object_new_object();
    if (!responses) { set_error(err, err_size, "out of memory"); return NULL; }
    if (!json_object_is_type(input_requests, json_type_object)) return responses;
    json_object_object_foreach(input_requests, key, request) {
        json_object *answer = mcp_input_answer(rt, server, str(request, "method"), json_object_object_get(request, "params"), err, err_size);
        if (!answer) { json_object_put(responses); return NULL; }
        json_object_object_add(responses, key, answer);
    }
    return responses;
}

json_object *mcp_client_capabilities(const MCPServerConfig *config) {
    json_object *caps = json_object_new_object();
    if (!caps) return NULL;
    json_object_object_add(caps, "roots", json_object_new_object());
    if (config->allow_sampling) json_object_object_add(caps, "sampling", json_object_new_object());
    if (config->allow_elicitation) {
        json_object *elicitation = json_object_new_object();
        json_object_object_add(elicitation, "form", json_object_new_object());
        json_object_object_add(caps, "elicitation", elicitation);
    }
    return caps;
}
