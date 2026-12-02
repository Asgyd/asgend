/* Shared MCP server core. See mcp_server.h. */
#include "mcp_server.h"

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


#define MAX_BODY (4 * 1024 * 1024)
#define MAX_HTTP_CONNECTIONS 32

static const char *const HANDSHAKE_VERSIONS[] = {"2025-11-25", "2025-06-18", "2025-03-26", "2024-11-05"};
#define HANDSHAKE_COUNT (sizeof(HANDSHAKE_VERSIONS) / sizeof(HANDSHAKE_VERSIONS[0]))
#define MODERN_VERSION MCP_MODERN_VERSION
enum {
    PARSE_ERROR = MCP_PARSE_ERROR, INVALID_REQUEST = MCP_INVALID_REQUEST, METHOD_NOT_FOUND = MCP_METHOD_NOT_FOUND,
    INVALID_PARAMS = MCP_INVALID_PARAMS, INTERNAL_ERROR = MCP_INTERNAL_ERROR, HEADER_MISMATCH = MCP_HEADER_MISMATCH,
    UNSUPPORTED_PROTOCOL_VERSION = MCP_UNSUPPORTED_PROTOCOL_VERSION,
};

typedef struct {
    char socket_path[108];
    char host[256];
    char port[16];
    const char *token;
} Daemon;

static McpServerSpec spec;
static Daemon daemon_target;
static const char *http_token;            /* bearer required on HTTP when set */
static atomic_int http_connections;

json_object *mcp_str(const char *s) { return json_object_new_string(s ? s : ""); }

const char *mcp_get_str(json_object *obj, const char *key) {
    json_object *v = NULL;
    return obj && json_object_object_get_ex(obj, key, &v) && json_object_is_type(v, json_type_string) ? json_object_get_string(v) : NULL;
}

#define jstr mcp_str
#define get_str mcp_get_str

void mcp_server_init(const McpServerSpec *s) {
    spec = *s;
    if (!spec.catalog_ttl_ms) spec.catalog_ttl_ms = 60000;
}

void mcp_daemon_configure(const char *socket_path, const char *host, const char *port, const char *token) {
    (void)snprintf(daemon_target.socket_path, sizeof(daemon_target.socket_path), "%s", socket_path ? socket_path : "");
    (void)snprintf(daemon_target.host, sizeof(daemon_target.host), "%s", host && *host ? host : "127.0.0.1");
    (void)snprintf(daemon_target.port, sizeof(daemon_target.port), "%s", port && *port ? port : "8765");
    daemon_target.token = token;
}

json_object *mcp_call_result(json_object *structured, bool is_error) {
    json_object *result = json_object_new_object(), *content = json_object_new_array(), *block = json_object_new_object();
    json_object_object_add(block, "type", jstr("text"));
    json_object_object_add(block, "text", jstr(json_object_to_json_string_ext(structured, JSON_C_TO_STRING_PLAIN)));
    json_object_array_add(content, block);
    json_object_object_add(result, "content", content);
    json_object_object_add(result, "structuredContent", structured);
    json_object_object_add(result, "isError", json_object_new_boolean(is_error));
    return result;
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
json_object *mcp_daemon_call(json_object *request, int timeout_seconds) {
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

bool mcp_reply_ok(json_object *reply) {
    json_object *ok = NULL;
    return json_object_object_get_ex(reply, "ok", &ok) && json_object_get_boolean(ok);
}

/* ---------- protocol ---------- */

typedef struct {
    bool legacy;                 /* stdio connection that completed initialize */
    char legacy_version[16];
} Session;

static json_object *capabilities(void) {
    json_object *caps = json_object_new_object(), *tools = json_object_new_object();
    json_object_object_add(tools, "listChanged", json_object_new_boolean(false));
    json_object_object_add(caps, "tools", tools);
    if (spec.resources_list) {
        json_object *resources = json_object_new_object();
        json_object_object_add(resources, "listChanged", json_object_new_boolean(false));
        json_object_object_add(resources, "subscribe", json_object_new_boolean(false));
        json_object_object_add(caps, "resources", resources);
    }
    return caps;
}

static json_object *server_info(void) {
    json_object *info = json_object_new_object();
    json_object_object_add(info, "name", jstr(spec.name));
    json_object_object_add(info, "title", jstr(spec.title));
    json_object_object_add(info, "version", jstr(spec.version));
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
        json_object_object_add(result, "instructions", jstr(spec.instructions));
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
        json_object_object_add(result, "instructions", jstr(spec.instructions));
    } else if (!strcmp(method, "ping") && !modern) {
        result = json_object_new_object();
    } else if (!strcmp(method, "tools/list")) {
        result = json_object_new_object();
        json_object_object_add(result, "tools", spec.functions_list());
        cacheable = true;
    } else if (!strcmp(method, "tools/call")) {
        result = spec.functions_call(params, &rpc_error, &rpc_message);
    } else if (spec.resources_list && !strcmp(method, "resources/list")) {
        result = json_object_new_object();
        json_object_object_add(result, "resources", spec.resources_list());
        cacheable = true;
    } else if (spec.resources_list && !strcmp(method, "resources/templates/list")) {
        result = json_object_new_object();
        json_object_object_add(result, "resourceTemplates", spec.templates_list ? spec.templates_list() : json_object_new_array());
        cacheable = true;
    } else if (spec.resources_list && !strcmp(method, "resources/read")) {
        result = spec.resource_read(get_str(params, "uri"), &rpc_error, &rpc_message);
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
            json_object_object_add(result, "ttlMs", json_object_new_int(catalog ? spec.catalog_ttl_ms : 0));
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

int mcp_server_run_stdio(void) {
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

int mcp_server_run_http(const char *bind_address, int port, const char *bearer) {
    http_token = bearer;
    int listener = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    int one = 1;
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    if (listener < 0 || inet_pton(AF_INET, bind_address, &addr.sin_addr) != 1 ||
        setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) != 0 ||
        bind(listener, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(listener, 64) != 0) {
        fprintf(stderr, "%s: cannot listen on %s:%d: %s\n", spec.name, bind_address, port, strerror(errno));
        return 1;
    }
    fprintf(stderr, "%s: Streamable HTTP on http://%s:%d/mcp\n", spec.name, bind_address, port);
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


/* ---------- command line shared by the servers ---------- */

int mcp_server_main(int argc, char **argv, const char *extra_usage, McpExtraOption extra) {
    signal(SIGPIPE, SIG_IGN);
    const char *mode = "stdio", *bind_address = "127.0.0.1", *token_env = "ASGEND_TOKEN", *http_token_env = NULL;
    int http_port = 8770;
    const char *env;
    char socket_path[108] = "", host[256], port[16];
    if ((env = getenv("ASGEND_SOCKET")) && *env) (void)snprintf(socket_path, sizeof(socket_path), "%s", env);
    (void)snprintf(host, sizeof(host), "%s", (env = getenv("ASGEND_HOST")) && *env ? env : "127.0.0.1");
    (void)snprintf(port, sizeof(port), "%s", (env = getenv("ASGEND_PORT")) && *env ? env : "8765");
    for (int i = 1; i < argc; ++i) {
        const char *a = argv[i];
        bool has_value = i + 1 < argc;
        if (!strcmp(a, "stdio") || !strcmp(a, "http")) mode = a;
        else if (!strcmp(a, "--bind") && has_value) bind_address = argv[++i];
        else if (!strcmp(a, "--port") && has_value) http_port = atoi(argv[++i]);
        else if (!strcmp(a, "--http-token-env") && has_value) http_token_env = argv[++i];
        else if (!strcmp(a, "--socket") && has_value) (void)snprintf(socket_path, sizeof(socket_path), "%s", argv[++i]);
        else if (!strcmp(a, "--host") && has_value) { (void)snprintf(host, sizeof(host), "%s", argv[++i]); socket_path[0] = '\0'; }
        else if (!strcmp(a, "--port-daemon") && has_value) { (void)snprintf(port, sizeof(port), "%s", argv[++i]); socket_path[0] = '\0'; }
        else if (!strcmp(a, "--token-env") && has_value) token_env = argv[++i];
        else if (extra && extra(a, has_value ? argv[i + 1] : NULL, &i) == 0) continue;
        else {
            fprintf(stderr,
                "usage: %s [stdio | http [--bind ADDR] [--port N] [--http-token-env NAME]]\n"
                "       [--socket PATH | --host HOST --port-daemon N] [--token-env NAME]%s\n"
                "Defaults: stdio; daemon from ASGEND_SOCKET or ASGEND_HOST/ASGEND_PORT (127.0.0.1:8765);\n"
                "daemon token from $ASGEND_TOKEN; HTTP binds 127.0.0.1:8770.\n", spec.name, extra_usage ? extra_usage : "");
            return a[0] == '-' && (!strcmp(a, "-h") || !strcmp(a, "--help")) ? 0 : 2;
        }
    }
    mcp_daemon_configure(socket_path, host, port, getenv(token_env));
    if (spec.on_ready) spec.on_ready();
    const char *bearer = NULL;
    if (http_token_env) {
        bearer = getenv(http_token_env);
        if (!bearer || !*bearer) { fprintf(stderr, "%s: %s is not set\n", spec.name, http_token_env); return 2; }
    }
    if (!strcmp(mode, "http")) {
        if (http_port <= 0 || http_port > 65535) { fprintf(stderr, "%s: invalid --port\n", spec.name); return 2; }
        bool loopback = !strncmp(bind_address, "127.", 4);
        if (!loopback && !bearer) {
            fprintf(stderr, "%s: a non-loopback --bind needs --http-token-env\n", spec.name);
            return 2;
        }
        return mcp_server_run_http(bind_address, http_port, bearer);
    }
    return mcp_server_run_stdio();
}
