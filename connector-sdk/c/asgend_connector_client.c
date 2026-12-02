/* ASGEND Connector SDK for C. See asgend_connector_client.h. */
#define _GNU_SOURCE
#include "asgend_connector_client.h"

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define AC_MAX_HANDLERS 32
#define AC_MAX_HOOKS 8

struct AcConnector {
    char id[65];
    int in_fd, out_fd;
    char *buffer;
    size_t length, capacity;
    unsigned long next_id;
    bool shutdown;
    struct { char method[64]; AcHandler fn; void *user; } handlers[AC_MAX_HANDLERS];
    size_t handler_count;
    struct { char hook[24]; int priority, timeout_ms; AcHook fn; void *user; } hooks[AC_MAX_HOOKS];
    size_t hook_count;
};

static void set_err(char *err, size_t size, const char *message) {
    if (err && size) (void)snprintf(err, size, "%s", message);
}

AcConnector *ac_open(const char *connector_id, char *err, size_t err_size) {
    AcConnector *c = calloc(1, sizeof(*c));
    if (!c) { set_err(err, err_size, "out of memory"); return NULL; }
    (void)snprintf(c->id, sizeof(c->id), "%s", connector_id);
    const char *transport = getenv("ASGEND_CONNECTOR_TRANSPORT");
    if (transport && !strcmp(transport, "stdio")) {
        c->in_fd = 0;
        c->out_fd = 1;
        return c;
    }
    const char *path = getenv("ASGEND_SOCKET");
    if (!path || !*path) { free(c); set_err(err, err_size, "no transport: run under the host or set ASGEND_SOCKET"); return NULL; }
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    (void)snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
    if (fd < 0 || connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        if (fd >= 0) close(fd);
        free(c);
        set_err(err, err_size, strerror(errno));
        return NULL;
    }
    c->in_fd = c->out_fd = fd;
    return c;
}

int ac_on(AcConnector *c, const char *method, AcHandler fn, void *user) {
    if (c->handler_count >= AC_MAX_HANDLERS) return -1;
    (void)snprintf(c->handlers[c->handler_count].method, sizeof(c->handlers[0].method), "%s", method);
    c->handlers[c->handler_count].fn = fn;
    c->handlers[c->handler_count].user = user;
    c->handler_count++;
    return 0;
}

int ac_hook(AcConnector *c, const char *hook, int priority, int timeout_ms, AcHook fn, void *user) {
    if (c->hook_count >= AC_MAX_HOOKS) return -1;
    (void)snprintf(c->hooks[c->hook_count].hook, sizeof(c->hooks[0].hook), "%s", hook);
    c->hooks[c->hook_count].priority = priority;
    c->hooks[c->hook_count].timeout_ms = timeout_ms;
    c->hooks[c->hook_count].fn = fn;
    c->hooks[c->hook_count].user = user;
    c->hook_count++;
    return 0;
}

static int send_message(AcConnector *c, json_object *message) {
    const char *text = json_object_to_json_string_ext(message, JSON_C_TO_STRING_PLAIN);
    size_t n = strlen(text);
    for (size_t sent = 0; sent < n;) {
        ssize_t w = write(c->out_fd, text + sent, n - sent);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return -1;
        sent += (size_t)w;
    }
    return write(c->out_fd, "\n", 1) == 1 ? 0 : -1;
}

/* Next line as JSON, or NULL when the connection closed. */
static json_object *read_message(AcConnector *c) {
    for (;;) {
        char *newline = c->buffer ? memchr(c->buffer, '\n', c->length) : NULL;
        if (newline) {
            *newline = '\0';
            json_object *message = json_tokener_parse(c->buffer);
            size_t consumed = (size_t)(newline - c->buffer) + 1;
            memmove(c->buffer, newline + 1, c->length - consumed);
            c->length -= consumed;
            if (message) return message;
            continue;
        }
        if (c->length + 4096 > c->capacity) {
            size_t capacity = c->capacity ? c->capacity * 2 : 65536;
            char *grown = realloc(c->buffer, capacity);
            if (!grown) return NULL;
            c->buffer = grown;
            c->capacity = capacity;
        }
        ssize_t got = read(c->in_fd, c->buffer + c->length, c->capacity - c->length);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return NULL;
        c->length += (size_t)got;
    }
}

static json_object *error_answer(json_object *id, int code, const char *message) {
    json_object *response = json_object_new_object(), *error = json_object_new_object();
    json_object_object_add(response, "jsonrpc", json_object_new_string("2.0"));
    json_object_object_add(response, "id", json_object_get(id));
    json_object_object_add(error, "code", json_object_new_int(code));
    json_object_object_add(error, "message", json_object_new_string(message));
    json_object_object_add(response, "error", error);
    return response;
}

static json_object *hook_answer(AcConnector *c, json_object *params) {
    const char *hook = json_object_get_string(json_object_object_get(params, "hook"));
    for (size_t i = 0; hook && i < c->hook_count; ++i) {
        if (strcmp(c->hooks[i].hook, hook) != 0) continue;
        json_object *answer = c->hooks[i].fn(c, json_object_get_string(json_object_object_get(params, "task_id")),
                                             json_object_object_get(params, "payload"), c->hooks[i].user);
        if (answer) return answer;
    }
    json_object *cont = json_object_new_object();
    json_object_object_add(cont, "action", json_object_new_string("continue"));
    return cont;
}

/* A request or notification from the host. */
static void serve(AcConnector *c, json_object *message) {
    const char *method = json_object_get_string(json_object_object_get(message, "method"));
    json_object *id = NULL, *params = json_object_object_get(message, "params");
    bool has_id = json_object_object_get_ex(message, "id", &id);
    json_object *result = NULL, *response = NULL;
    int code = 0;
    char error_message[256] = "";
    if (!strcmp(method, "connector.ping")) result = json_object_new_object();
    else if (!strcmp(method, "connector.shutdown")) { result = json_object_new_object(); c->shutdown = true; }
    else if (!strcmp(method, "hook.invoke")) result = hook_answer(c, params);
    else {
        bool found = false;
        for (size_t i = 0; i < c->handler_count && !found; ++i) {
            if (strcmp(c->handlers[i].method, method) != 0) continue;
            found = true;
            result = c->handlers[i].fn(c, params, c->handlers[i].user, &code, error_message, sizeof(error_message));
        }
        if (!found) { code = -32601; (void)snprintf(error_message, sizeof(error_message), "no handler for %s", method); }
    }
    if (!has_id) { json_object_put(result); return; }
    if (result) {
        response = json_object_new_object();
        json_object_object_add(response, "jsonrpc", json_object_new_string("2.0"));
        json_object_object_add(response, "id", json_object_get(id));
        json_object_object_add(response, "result", result);
    } else response = error_answer(id, code ? code : -32603, error_message[0] ? error_message : "handler failed");
    (void)send_message(c, response);
    json_object_put(response);
}

json_object *ac_call(AcConnector *c, const char *method, json_object *params, int *code, char *err, size_t err_size) {
    char id[32];
    (void)snprintf(id, sizeof(id), "c%lu", ++c->next_id);
    json_object *request = json_object_new_object();
    json_object_object_add(request, "jsonrpc", json_object_new_string("2.0"));
    json_object_object_add(request, "id", json_object_new_string(id));
    json_object_object_add(request, "method", json_object_new_string(method));
    json_object_object_add(request, "params", params ? params : json_object_new_object());
    int rc = send_message(c, request);
    json_object_put(request);
    if (code) *code = 0;
    if (rc != 0) { set_err(err, err_size, "cannot write to the host"); return NULL; }
    for (;;) {
        json_object *message = read_message(c);
        if (!message) { set_err(err, err_size, "the host closed the connection"); return NULL; }
        if (json_object_object_get(message, "method")) { serve(c, message); json_object_put(message); continue; }
        const char *got = json_object_get_string(json_object_object_get(message, "id"));
        if (!got || strcmp(got, id) != 0) { json_object_put(message); continue; }
        json_object *error = json_object_object_get(message, "error");
        json_object *result = error ? NULL : json_object_get(json_object_object_get(message, "result"));
        if (error) {
            if (code) *code = json_object_get_int(json_object_object_get(error, "code"));
            set_err(err, err_size, json_object_get_string(json_object_object_get(error, "message")));
        }
        json_object_put(message);
        return result;
    }
}

json_object *ac_start(AcConnector *c, char *err, size_t err_size) {
    json_object *params = json_object_new_object();
    json_object_object_add(params, "id", json_object_new_string(c->id));
    json_object_object_add(params, "sdk_version", json_object_new_string(AC_SDK_VERSION));
    const char *token = getenv("ASGEND_CONNECTOR_TOKEN");
    if (token && *token && c->in_fd != 0) json_object_object_add(params, "token", json_object_new_string(token));
    json_object *hello = ac_call(c, "connector.hello", params, NULL, err, err_size);
    for (size_t i = 0; hello && i < c->hook_count; ++i) {
        json_object *hook = json_object_new_object();
        json_object_object_add(hook, "hook", json_object_new_string(c->hooks[i].hook));
        json_object_object_add(hook, "priority", json_object_new_int(c->hooks[i].priority));
        if (c->hooks[i].timeout_ms > 0) json_object_object_add(hook, "timeout_ms", json_object_new_int(c->hooks[i].timeout_ms));
        json_object *ok = ac_call(c, "hooks.register", hook, NULL, err, err_size);
        if (!ok) { json_object_put(hello); return NULL; }
        json_object_put(ok);
    }
    return hello;
}

int ac_run(AcConnector *c) {
    while (!c->shutdown) {
        json_object *message = read_message(c);
        if (!message) return 1;
        if (json_object_object_get(message, "method")) serve(c, message);
        json_object_put(message);
    }
    return 0;
}

void ac_close(AcConnector *c) {
    if (!c) return;
    if (c->in_fd > 2) close(c->in_fd);
    free(c->buffer);
    free(c);
}
