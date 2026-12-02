/* OAuth 2.x for Streamable HTTP MCP servers. See include/mcp_oauth.h. */
#include "mcp_oauth.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <curl/curl.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define OAUTH_TEXT 4096
#define OAUTH_URL AO_MAX_PATH
#define AUTHORIZE_WAIT_SECONDS 600

typedef struct {
    bool used;
    char server[AO_MAX_NAME];
    char access_token[OAUTH_TEXT];
    char refresh_token[OAUTH_TEXT];
    time_t expires_at;                  /* 0 = no expiry announced */
    char issuer[OAUTH_URL];
    char token_endpoint[OAUTH_URL];
    char authorization_endpoint[OAUTH_URL];
    char registration_endpoint[OAUTH_URL];
    char resource[OAUTH_URL];
    char client_id[256];
    char scope[256];
    bool pending_authorization;         /* a loopback listener is waiting */
    char last_error[256];
} OAuthState;

static Runtime *oauth_runtime;
static pthread_mutex_t oauth_mutex = PTHREAD_MUTEX_INITIALIZER;
static OAuthState states[AO_MAX_MCP_SERVERS];

static void set_error(char *dst, size_t cap, const char *message) {
    if (dst && cap) (void)snprintf(dst, cap, "%s", message);
}

static const char *str(json_object *obj, const char *key) {
    json_object *value = NULL;
    return json_object_object_get_ex(obj, key, &value) && json_object_is_type(value, json_type_string)
         ? json_object_get_string(value) : NULL;
}

static void copy(char *dst, size_t cap, const char *src) { (void)snprintf(dst, cap, "%s", src ? src : ""); }

/* ---- token storage: <asgend_home>/oauth/<server>.json, 0600 ---- */

static int token_path(const char *server, char *out, size_t cap) {
    if (!oauth_runtime || !oauth_runtime->config.asgend_home[0]) return -1;
    char dir[AO_MAX_PATH];
    if (snprintf(dir, sizeof(dir), "%s/oauth", oauth_runtime->config.asgend_home) >= (int)sizeof(dir) || path_mkdirs(dir, 0700) != 0) return -1;
    return snprintf(out, cap, "%s/%s.json", dir, server) < (int)cap ? 0 : -1;
}

static void save_state(const OAuthState *st) {
    char path[AO_MAX_PATH], tmp[AO_MAX_PATH + 8];
    if (token_path(st->server, path, sizeof(path)) != 0 || snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp)) return;
    json_object *doc = json_object_new_object();
    const struct { const char *key; const char *value; } fields[] = {
        {"access_token", st->access_token}, {"refresh_token", st->refresh_token}, {"issuer", st->issuer},
        {"token_endpoint", st->token_endpoint}, {"authorization_endpoint", st->authorization_endpoint},
        {"resource", st->resource}, {"client_id", st->client_id}, {"scope", st->scope},
    };
    for (size_t i = 0; doc && i < sizeof(fields) / sizeof(fields[0]); ++i)
        if (fields[i].value[0]) json_object_object_add(doc, fields[i].key, json_object_new_string(fields[i].value));
    json_object_object_add(doc, "expires_at", json_object_new_int64((int64_t)st->expires_at));
    const char *text = json_object_to_json_string_ext(doc, JSON_C_TO_STRING_PLAIN);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd >= 0) {
        size_t n = strlen(text);
        bool ok = write(fd, text, n) == (ssize_t)n && fsync(fd) == 0;
        ok = close(fd) == 0 && ok;
        if (!ok || rename(tmp, path) != 0) (void)unlink(tmp);
    }
    json_object_put(doc);
}

static void load_state(OAuthState *st) {
    char path[AO_MAX_PATH];
    if (token_path(st->server, path, sizeof(path)) != 0) return;
    json_object *doc = json_object_from_file(path);
    if (!json_object_is_type(doc, json_type_object)) { json_object_put(doc); return; }
    copy(st->access_token, sizeof(st->access_token), str(doc, "access_token"));
    copy(st->refresh_token, sizeof(st->refresh_token), str(doc, "refresh_token"));
    copy(st->issuer, sizeof(st->issuer), str(doc, "issuer"));
    copy(st->token_endpoint, sizeof(st->token_endpoint), str(doc, "token_endpoint"));
    copy(st->authorization_endpoint, sizeof(st->authorization_endpoint), str(doc, "authorization_endpoint"));
    copy(st->resource, sizeof(st->resource), str(doc, "resource"));
    copy(st->client_id, sizeof(st->client_id), str(doc, "client_id"));
    copy(st->scope, sizeof(st->scope), str(doc, "scope"));
    json_object *expires = json_object_object_get(doc, "expires_at");
    st->expires_at = expires ? (time_t)json_object_get_int64(expires) : 0;
    json_object_put(doc);
}

/* Caller holds oauth_mutex. */
static OAuthState *state_for(const MCPServer *server) {
    OAuthState *free_slot = NULL;
    for (size_t i = 0; i < AO_MAX_MCP_SERVERS; ++i) {
        if (states[i].used && !strcmp(states[i].server, server->config.name)) return &states[i];
        if (!states[i].used && !free_slot) free_slot = &states[i];
    }
    if (!free_slot) return NULL;
    memset(free_slot, 0, sizeof(*free_slot));
    free_slot->used = true;
    copy(free_slot->server, sizeof(free_slot->server), server->config.name);
    load_state(free_slot);
    if (!free_slot->client_id[0]) copy(free_slot->client_id, sizeof(free_slot->client_id), server->config.oauth_client_id);
    if (!free_slot->scope[0]) copy(free_slot->scope, sizeof(free_slot->scope), server->config.oauth_scope);
    if (!free_slot->resource[0]) copy(free_slot->resource, sizeof(free_slot->resource), server->config.url);
    return free_slot;
}

void mcp_oauth_init(Runtime *rt) { oauth_runtime = rt; }

/* ---- HTTP helpers ---- */

typedef struct { char *data; size_t length; bool too_large; } Body;

static size_t collect(char *ptr, size_t size, size_t nmemb, void *userdata) {
    Body *body = userdata;
    size_t n = size * nmemb;
    if (body->length + n > 256 * 1024) { body->too_large = true; return 0; }
    char *grown = realloc(body->data, body->length + n + 1);
    if (!grown) return 0;
    body->data = grown;
    memcpy(body->data + body->length, ptr, n);
    body->length += n;
    body->data[body->length] = '\0';
    return n;
}

static bool url_allowed(const MCPServer *server, const char *url) {
    if (!url || !*url) return false;
    if (!strncasecmp(url, "https://", 8)) return true;
    /* Plain HTTP only where the MCP server itself is allowed to use it (local tests). */
    return server->config.allow_insecure_http && !strncasecmp(url, "http://", 7);
}

/* GET (form == NULL) or POST application/x-www-form-urlencoded / JSON. */
static json_object *http_json(const MCPServer *server, const char *url, const char *form, const char *json_body,
                              const char *basic_user, const char *basic_password, long *status, char *err, size_t err_size) {
    *status = 0;
    if (!url_allowed(server, url)) {
        if (err && err_size) (void)snprintf(err, err_size, "OAuth endpoint must use HTTPS: %.200s", url ? url : "");
        return NULL;
    }
    if (curl_runtime_init() != 0) { set_error(err, err_size, "libcurl initialization failed"); return NULL; }
    CURL *curl = curl_easy_init();
    if (!curl) { set_error(err, err_size, "cannot create an HTTP request"); return NULL; }
    struct curl_slist *headers = curl_slist_append(NULL, "Accept: application/json");
    if (json_body) headers = curl_slist_append(headers, "Content-Type: application/json");
    else if (form) headers = curl_slist_append(headers, "Content-Type: application/x-www-form-urlencoded");
    Body body = {0};
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    if (form || json_body) curl_easy_setopt(curl, CURLOPT_POSTFIELDS, form ? form : json_body);
    if (basic_user) {
        curl_easy_setopt(curl, CURLOPT_HTTPAUTH, (long)CURLAUTH_BASIC);
        curl_easy_setopt(curl, CURLOPT_USERNAME, basic_user);
        curl_easy_setopt(curl, CURLOPT_PASSWORD, basic_password ? basic_password : "");
    }
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, collect);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
#if LIBCURL_VERSION_NUM >= 0x075500
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
#endif
    CURLcode rc = curl_easy_perform(curl);
    (void)curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, status);
    curl_easy_cleanup(curl);
    curl_slist_free_all(headers);
    if (rc != CURLE_OK) {
        if (err && err_size) (void)snprintf(err, err_size, "OAuth request to %.200s failed: %s", url, curl_easy_strerror(rc));
        free(body.data);
        return NULL;
    }
    json_object *doc = body.data ? json_tokener_parse(body.data) : NULL;
    free(body.data);
    if (!json_object_is_type(doc, json_type_object)) {
        json_object_put(doc);
        if (err && err_size) (void)snprintf(err, err_size, "OAuth endpoint %.200s returned HTTP %ld without a JSON object", url, *status);
        return NULL;
    }
    return doc;
}

static char *escape(const char *text) {
    CURL *curl = curl_easy_init();
    char *escaped = curl ? curl_easy_escape(curl, text ? text : "", 0) : NULL;
    char *out = escaped ? string_duplicate(escaped) : NULL;
    curl_free(escaped);
    if (curl) curl_easy_cleanup(curl);
    return out;
}

/* Append "&key=value" (URL-encoded value) to a growing form string. */
static void form_add(char *form, size_t cap, const char *key, const char *value) {
    if (!value || !*value) return;
    char *escaped = escape(value);
    if (!escaped) return;
    size_t used = strlen(form);
    (void)snprintf(form + used, cap - used, "%s%s=%s", used ? "&" : "", key, escaped);
    free(escaped);
}

/* ---- discovery ---- */

/* scheme://host[:port] and the path of a URL. */
static void split_url(const char *url, char *origin, size_t origin_cap, char *path, size_t path_cap) {
    const char *scheme_end = strstr(url, "://");
    const char *host = scheme_end ? scheme_end + 3 : url;
    const char *slash = strchr(host, '/');
    size_t origin_len = slash ? (size_t)(slash - url) : strlen(url);
    if (origin_len >= origin_cap) origin_len = origin_cap - 1;
    memcpy(origin, url, origin_len);
    origin[origin_len] = '\0';
    copy(path, path_cap, slash && strcmp(slash, "/") ? slash : "");
    char *query = strpbrk(path, "?#");
    if (query) *query = '\0';
}

/* resource_metadata="..." from a WWW-Authenticate challenge. */
static bool challenge_param(const char *header, const char *name, char *out, size_t cap) {
    if (!header) return false;
    const char *at = strcasestr(header, name);
    while (at) {
        const char *eq = at + strlen(name);
        while (*eq == ' ') ++eq;
        if (*eq == '=') {
            ++eq;
            while (*eq == ' ') ++eq;
            bool quoted = *eq == '"';
            if (quoted) ++eq;
            size_t n = quoted ? strcspn(eq, "\"") : strcspn(eq, " ,");
            if (n >= cap) return false;
            memcpy(out, eq, n);
            out[n] = '\0';
            return true;
        }
        at = strcasestr(at + 1, name);
    }
    return false;
}

static int discover(const MCPServer *server, OAuthState *st, const char *www_authenticate, char *err, size_t err_size) {
    char origin[OAUTH_URL], path[OAUTH_URL], metadata_url[OAUTH_URL] = "";
    split_url(server->config.url, origin, sizeof(origin), path, sizeof(path));
    char candidates[3][OAUTH_URL * 2 + 64];
    size_t count = 0;
    if (challenge_param(www_authenticate, "resource_metadata", metadata_url, sizeof(metadata_url)))
        copy(candidates[count++], sizeof(candidates[0]), metadata_url);
    if (path[0]) (void)snprintf(candidates[count++], sizeof(candidates[0]), "%s/.well-known/oauth-protected-resource%s", origin, path);
    (void)snprintf(candidates[count++], sizeof(candidates[0]), "%s/.well-known/oauth-protected-resource", origin);
    json_object *prm = NULL;
    long status = 0;
    char last_err[256] = "no protected resource metadata";
    for (size_t i = 0; i < count && !prm; ++i) {
        prm = http_json(server, candidates[i], NULL, NULL, NULL, NULL, &status, last_err, sizeof(last_err));
        if (prm && status != 200) { json_object_put(prm); prm = NULL; }
    }
    if (!prm) { set_error(err, err_size, last_err); return -1; }
    json_object *servers = json_object_object_get(prm, "authorization_servers");
    const char *issuer = json_object_is_type(servers, json_type_array) && json_object_array_length(servers)
                       ? json_object_get_string(json_object_array_get_idx(servers, 0)) : NULL;
    const char *resource = str(prm, "resource");
    if (!issuer) { json_object_put(prm); set_error(err, err_size, "protected resource metadata names no authorization server"); return -1; }
    copy(st->issuer, sizeof(st->issuer), issuer);
    if (resource && *resource) copy(st->resource, sizeof(st->resource), resource);
    char scope_hint[256];
    if (!st->scope[0] && challenge_param(www_authenticate, "scope", scope_hint, sizeof(scope_hint))) copy(st->scope, sizeof(st->scope), scope_hint);
    json_object_put(prm);

    /* RFC 8414 / OpenID: path-inserted forms first, then the issuer root. */
    char as_origin[OAUTH_URL], as_path[OAUTH_URL];
    split_url(st->issuer, as_origin, sizeof(as_origin), as_path, sizeof(as_path));
    char as_candidates[3][OAUTH_URL * 2 + 64];
    (void)snprintf(as_candidates[0], sizeof(as_candidates[0]), "%s/.well-known/oauth-authorization-server%s", as_origin, as_path);
    (void)snprintf(as_candidates[1], sizeof(as_candidates[1]), "%s/.well-known/openid-configuration%s", as_origin, as_path);
    (void)snprintf(as_candidates[2], sizeof(as_candidates[2]), "%s%s/.well-known/openid-configuration", as_origin, as_path);
    json_object *meta = NULL;
    for (size_t i = 0; i < 3 && !meta; ++i) {
        meta = http_json(server, as_candidates[i], NULL, NULL, NULL, NULL, &status, last_err, sizeof(last_err));
        if (meta && status != 200) { json_object_put(meta); meta = NULL; }
    }
    if (!meta) { set_error(err, err_size, last_err); return -1; }
    const char *meta_issuer = str(meta, "issuer");
    if (!meta_issuer || strcmp(meta_issuer, st->issuer) != 0) {
        json_object_put(meta);
        set_error(err, err_size, "authorization server metadata issuer does not match the advertised issuer");
        return -1;
    }
    copy(st->token_endpoint, sizeof(st->token_endpoint), str(meta, "token_endpoint"));
    copy(st->authorization_endpoint, sizeof(st->authorization_endpoint), str(meta, "authorization_endpoint"));
    copy(st->registration_endpoint, sizeof(st->registration_endpoint), str(meta, "registration_endpoint"));
    bool s256 = false;
    json_object *methods = json_object_object_get(meta, "code_challenge_methods_supported");
    for (size_t i = 0; json_object_is_type(methods, json_type_array) && i < json_object_array_length(methods); ++i)
        s256 = s256 || !strcmp(json_object_get_string(json_object_array_get_idx(methods, i)), "S256");
    json_object_put(meta);
    if (!st->token_endpoint[0]) { set_error(err, err_size, "authorization server metadata has no token_endpoint"); return -1; }
    if (!strcmp(server->config.oauth_grant, "authorization_code") && !s256) {
        /* MCP clients must refuse authorization servers without PKCE S256. */
        set_error(err, err_size, "authorization server does not advertise PKCE S256");
        return -1;
    }
    return 0;
}

/* ---- token endpoint ---- */

static int accept_tokens(OAuthState *st, json_object *answer, long status, char *err, size_t err_size) {
    const char *access = str(answer, "access_token");
    if (status != 200 || !access || !*access) {
        const char *error = str(answer, "error"), *description = str(answer, "error_description");
        if (err && err_size) (void)snprintf(err, err_size, "token endpoint refused (HTTP %ld): %.80s %.160s", status,
                                            error ? error : "no access_token", description ? description : "");
        return -1;
    }
    const char *type = str(answer, "token_type");
    if (type && strcasecmp(type, "bearer") != 0) { set_error(err, err_size, "token endpoint returned a non-Bearer token"); return -1; }
    copy(st->access_token, sizeof(st->access_token), access);
    const char *refresh = str(answer, "refresh_token");
    if (refresh && *refresh) copy(st->refresh_token, sizeof(st->refresh_token), refresh);
    json_object *expires = json_object_object_get(answer, "expires_in");
    st->expires_at = expires && json_object_get_int64(expires) > 0 ? time(NULL) + (time_t)json_object_get_int64(expires) : 0;
    const char *scope = str(answer, "scope");
    if (scope && *scope) copy(st->scope, sizeof(st->scope), scope);
    st->last_error[0] = '\0';
    save_state(st);
    return 0;
}

static const char *client_secret(const MCPServer *server) {
    const char *env = server->config.oauth_client_secret_env;
    return env[0] ? getenv(env) : NULL;
}

static int token_request(const MCPServer *server, OAuthState *st, const char *grant, const char *extra_key1, const char *extra_value1,
                         const char *extra_key2, const char *extra_value2, const char *extra_key3, const char *extra_value3,
                         char *err, size_t err_size) {
    char form[OAUTH_TEXT * 3] = "";
    form_add(form, sizeof(form), "grant_type", grant);
    form_add(form, sizeof(form), extra_key1, extra_value1);
    form_add(form, sizeof(form), extra_key2, extra_value2);
    form_add(form, sizeof(form), extra_key3, extra_value3);
    form_add(form, sizeof(form), "resource", st->resource);   /* RFC 8707 */
    if (strcmp(grant, "authorization_code") != 0) form_add(form, sizeof(form), "scope", st->scope);
    const char *secret = client_secret(server);
    if (!secret) form_add(form, sizeof(form), "client_id", st->client_id);   /* public client */
    long status = 0;
    json_object *answer = http_json(server, st->token_endpoint, form, NULL, secret ? st->client_id : NULL, secret,
                                    &status, err, err_size);
    if (!answer) return -1;
    int rc = accept_tokens(st, answer, status, err, err_size);
    json_object_put(answer);
    return rc;
}

static int obtain_token(const MCPServer *server, OAuthState *st, char *err, size_t err_size) {
    if (st->refresh_token[0] && st->token_endpoint[0] &&
        token_request(server, st, "refresh_token", "refresh_token", st->refresh_token, NULL, NULL, NULL, NULL, err, err_size) == 0)
        return 0;
    if (!strcmp(server->config.oauth_grant, "client_credentials")) {
        if (!st->client_id[0] || !client_secret(server)) { set_error(err, err_size, "client_credentials needs oauth.client_id and oauth.client_secret_env"); return -1; }
        return token_request(server, st, "client_credentials", NULL, NULL, NULL, NULL, NULL, NULL, err, err_size);
    }
    if (err && err_size) (void)snprintf(err, err_size, "OAuth authorization required: call mcp.authorize for server '%s'", server->config.name);
    return -1;
}

char *mcp_oauth_authorization_header(MCPServer *server, char *err, size_t err_size) {
    if (err && err_size) err[0] = '\0';
    const char *token = NULL;
    char buffer[OAUTH_TEXT + 32];
    if (server->config.bearer_token_env[0]) {
        token = getenv(server->config.bearer_token_env);
        if (!token || !*token) {
            if (err && err_size) (void)snprintf(err, err_size, "MCP bearer token environment variable '%s' is not set or empty", server->config.bearer_token_env);
            return NULL;
        }
    } else if (server->config.oauth_grant[0]) {
        pthread_mutex_lock(&oauth_mutex);
        OAuthState *st = state_for(server);
        if (st && st->access_token[0] && st->expires_at && st->expires_at <= time(NULL) + 30 && st->token_endpoint[0]) {
            char refresh_err[256] = {0};
            if (obtain_token(server, st, refresh_err, sizeof(refresh_err)) != 0) {
                st->access_token[0] = '\0';
                copy(st->last_error, sizeof(st->last_error), refresh_err);
            }
        }
        if (st && st->access_token[0]) {
            (void)snprintf(buffer, sizeof(buffer), "%s", st->access_token);
            token = buffer;
        }
        pthread_mutex_unlock(&oauth_mutex);
        if (!token) return NULL;   /* the server answers 401 and discovery starts there */
    } else {
        return NULL;
    }
    for (const unsigned char *c = (const unsigned char *)token; *c; ++c)
        if (*c < 0x21 || *c > 0x7e) { set_error(err, err_size, "MCP access token contains invalid characters"); return NULL; }
    size_t cap = strlen(token) + 24;
    char *header = malloc(cap);
    if (header) (void)snprintf(header, cap, "Authorization: Bearer %s", token);
    else set_error(err, err_size, "out of memory");
    return header;
}

int mcp_oauth_on_unauthorized(MCPServer *server, const char *www_authenticate, char *err, size_t err_size) {
    if (!server->config.oauth_grant[0]) { set_error(err, err_size, "MCP server requires authorization; configure mcp.servers[].oauth"); return -1; }
    pthread_mutex_lock(&oauth_mutex);
    OAuthState *st = state_for(server);
    int rc = -1;
    if (st) {
        st->access_token[0] = '\0';
        rc = discover(server, st, www_authenticate, err, err_size);
        if (rc == 0) rc = obtain_token(server, st, err, err_size);
        if (rc != 0 && err) copy(st->last_error, sizeof(st->last_error), err);
    } else set_error(err, err_size, "too many OAuth servers");
    pthread_mutex_unlock(&oauth_mutex);
    return rc;
}

/* ---- authorization_code with PKCE: loopback redirect listener ---- */

static void base64url(const unsigned char *in, size_t n, char *out, size_t cap) {
    unsigned char encoded[256];
    int len = EVP_EncodeBlock(encoded, in, (int)n);
    size_t j = 0;
    for (int i = 0; i < len && j + 1 < cap; ++i) {
        char c = (char)encoded[i];
        if (c == '=') break;
        out[j++] = c == '+' ? '-' : c == '/' ? '_' : c;
    }
    out[j] = '\0';
}

typedef struct {
    Runtime *rt;
    size_t server_index;
    int listen_fd;
    char verifier[64];
    char state[40];
    char redirect_uri[128];
} AuthorizeJob;

static int query_value(const char *query, const char *key, char *out, size_t cap) {
    size_t key_len = strlen(key);
    for (const char *p = query; p && *p;) {
        if (!strncmp(p, key, key_len) && p[key_len] == '=') {
            const char *v = p + key_len + 1;
            size_t n = strcspn(v, "& ");
            char raw[OAUTH_TEXT];
            if (n >= sizeof(raw)) return -1;
            memcpy(raw, v, n);
            raw[n] = '\0';
            CURL *curl = curl_easy_init();
            int out_len = 0;
            char *decoded = curl ? curl_easy_unescape(curl, raw, 0, &out_len) : NULL;
            int rc = decoded && (size_t)out_len < cap ? 0 : -1;
            if (rc == 0) copy(out, cap, decoded);
            curl_free(decoded);
            if (curl) curl_easy_cleanup(curl);
            return rc;
        }
        p = strchr(p, '&');
        if (p) ++p;
    }
    return -1;
}

static void respond_html(int fd, int code, const char *text) {
    char page[1024];
    int body = snprintf(page, sizeof(page), "<!doctype html><meta charset=utf-8><title>ASGEND</title><p>%s</p>", text);
    char head[256];
    int n = snprintf(head, sizeof(head), "HTTP/1.1 %d %s\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: %d\r\nConnection: close\r\n\r\n",
                     code, code == 200 ? "OK" : "Bad Request", body);
    if (write(fd, head, (size_t)n) < 0 || write(fd, page, (size_t)body) < 0) { /* the browser went away */ }
}


static void *authorize_listener(void *arg) {
    AuthorizeJob *job = arg;
    MCPServer *server = &job->rt->mcp_servers[job->server_index];
    char outcome[256] = "authorization timed out";
    struct pollfd pfd = {.fd = job->listen_fd, .events = POLLIN};
    time_t deadline = time(NULL) + AUTHORIZE_WAIT_SECONDS;
    while (time(NULL) < deadline) {
        if (poll(&pfd, 1, 1000) <= 0) continue;
        int fd = accept(job->listen_fd, NULL, NULL);
        if (fd < 0) continue;
        char request[8192];
        ssize_t got = recv(fd, request, sizeof(request) - 1, 0);
        if (got <= 0) { close(fd); continue; }
        request[got] = '\0';
        if (strncmp(request, "GET /callback?", 14) != 0) { respond_html(fd, 400, "Unexpected request."); close(fd); continue; }
        char *query = request + 14, *end = strchr(query, ' ');
        if (end) *end = '\0';
        char code[OAUTH_TEXT] = "", state[64] = "", iss[OAUTH_URL] = "", error[128] = "";
        (void)query_value(query, "code", code, sizeof(code));
        (void)query_value(query, "state", state, sizeof(state));
        (void)query_value(query, "iss", iss, sizeof(iss));
        (void)query_value(query, "error", error, sizeof(error));
        pthread_mutex_lock(&oauth_mutex);
        OAuthState *st = state_for(server);
        int rc = -1;
        if (strcmp(state, job->state) != 0) copy(outcome, sizeof(outcome), "state mismatch: the response belongs to another request");
        else if (error[0]) (void)snprintf(outcome, sizeof(outcome), "authorization denied: %.100s", error);
        else if (iss[0] && st && strcmp(iss, st->issuer) != 0) copy(outcome, sizeof(outcome), "the response comes from an unexpected issuer");
        else if (!code[0] || !st) copy(outcome, sizeof(outcome), "no authorization code");
        else {
            rc = token_request(server, st, "authorization_code", "code", code, "redirect_uri", job->redirect_uri,
                               "code_verifier", job->verifier, outcome, sizeof(outcome));
            if (rc == 0) copy(outcome, sizeof(outcome), "authorized");
        }
        if (st) {
            st->pending_authorization = false;
            if (rc != 0) copy(st->last_error, sizeof(st->last_error), outcome);
        }
        pthread_mutex_unlock(&oauth_mutex);
        respond_html(fd, rc == 0 ? 200 : 400, rc == 0 ? "ASGEND is authorized. You can close this tab." : outcome);
        close(fd);
        break;
    }
    close(job->listen_fd);
    fprintf(stderr, "MCP[%s] OAuth: %s\n", server->config.name, outcome);
    if (!strcmp(outcome, "authorized") && !atomic_load(&server->started)) {
        char start_err[512] = {0};
        if (mcp_start_deferred(job->rt, job->server_index, start_err, sizeof(start_err)) != 0)
            fprintf(stderr, "MCP[%s] start after authorization failed: %s\n", server->config.name, start_err);
    }
    free(job);
    return NULL;
}

json_object *mcp_oauth_authorize(Runtime *rt, const char *server_name, char *err, size_t err_size) {
    size_t index = rt->mcp_server_count;
    for (size_t i = 0; server_name && i < rt->mcp_server_count; ++i)
        if (!strcmp(rt->mcp_servers[i].config.name, server_name)) index = i;
    if (index == rt->mcp_server_count) { set_error(err, err_size, "unknown MCP server"); return NULL; }
    MCPServer *server = &rt->mcp_servers[index];
    if (strcmp(server->config.oauth_grant, "authorization_code") != 0) {
        set_error(err, err_size, "this MCP server is not configured for oauth.grant = authorization_code"); return NULL;
    }
    AuthorizeJob *job = calloc(1, sizeof(*job));
    if (!job) { set_error(err, err_size, "out of memory"); return NULL; }
    job->rt = rt;
    job->server_index = index;
    job->listen_fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK), .sin_port = 0};
    socklen_t addr_len = sizeof(addr);
    if (job->listen_fd < 0 || bind(job->listen_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(job->listen_fd, 4) != 0 || getsockname(job->listen_fd, (struct sockaddr *)&addr, &addr_len) != 0) {
        if (job->listen_fd >= 0) close(job->listen_fd);
        free(job);
        set_error(err, err_size, "cannot open the loopback redirect listener");
        return NULL;
    }
    (void)snprintf(job->redirect_uri, sizeof(job->redirect_uri), "http://127.0.0.1:%u/callback", (unsigned)ntohs(addr.sin_port));
    unsigned char random_bytes[48];
    if (RAND_bytes(random_bytes, sizeof(random_bytes)) != 1) {
        close(job->listen_fd); free(job);
        set_error(err, err_size, "no randomness for PKCE"); return NULL;
    }
    base64url(random_bytes, 32, job->verifier, sizeof(job->verifier));
    base64url(random_bytes + 32, 16, job->state, sizeof(job->state));
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int digest_len = 0;
    char challenge[64];
    (void)EVP_Digest(job->verifier, strlen(job->verifier), digest, &digest_len, EVP_sha256(), NULL);
    base64url(digest, digest_len, challenge, sizeof(challenge));

    pthread_mutex_lock(&oauth_mutex);
    OAuthState *st = state_for(server);
    int rc = st ? discover(server, st, NULL, err, err_size) : -1;
    if (rc == 0 && !st->authorization_endpoint[0]) { set_error(err, err_size, "authorization server metadata has no authorization_endpoint"); rc = -1; }
    if (rc == 0 && !st->client_id[0]) {
        /* Dynamic client registration (RFC 7591) when no client_id is configured. */
        if (!st->registration_endpoint[0]) { set_error(err, err_size, "set oauth.client_id: the authorization server offers no registration"); rc = -1; }
        else {
            char body[1024];
            (void)snprintf(body, sizeof(body),
                "{\"client_name\":\"ASGEND\",\"redirect_uris\":[\"%s\"],\"grant_types\":[\"authorization_code\",\"refresh_token\"],"
                "\"response_types\":[\"code\"],\"token_endpoint_auth_method\":\"none\"}", job->redirect_uri);
            long status = 0;
            json_object *registered = http_json(server, st->registration_endpoint, NULL, body, NULL, NULL, &status, err, err_size);
            const char *client_id = registered ? str(registered, "client_id") : NULL;
            if (client_id && (status == 200 || status == 201)) copy(st->client_id, sizeof(st->client_id), client_id);
            else { if (registered) set_error(err, err_size, "dynamic client registration failed"); rc = -1; }
            json_object_put(registered);
        }
    }
    char url[OAUTH_TEXT * 2] = "";
    if (rc == 0) {
        char query[OAUTH_TEXT] = "";
        form_add(query, sizeof(query), "response_type", "code");
        form_add(query, sizeof(query), "client_id", st->client_id);
        form_add(query, sizeof(query), "redirect_uri", job->redirect_uri);
        form_add(query, sizeof(query), "code_challenge", challenge);
        form_add(query, sizeof(query), "code_challenge_method", "S256");
        form_add(query, sizeof(query), "state", job->state);
        form_add(query, sizeof(query), "resource", st->resource);
        form_add(query, sizeof(query), "scope", st->scope);
        (void)snprintf(url, sizeof(url), "%s%c%s", st->authorization_endpoint, strchr(st->authorization_endpoint, '?') ? '&' : '?', query);
        st->pending_authorization = true;
    }
    pthread_mutex_unlock(&oauth_mutex);
    pthread_t thread;
    if (rc != 0 || pthread_create(&thread, NULL, authorize_listener, job) != 0) {
        if (rc == 0) set_error(err, err_size, "cannot start the redirect listener");
        close(job->listen_fd);
        free(job);
        return NULL;
    }
    (void)pthread_detach(thread);
    json_object *out = json_object_new_object();
    json_object_object_add(out, "authorization_url", json_object_new_string(url));
    json_object_object_add(out, "redirect_uri", json_object_new_string(job->redirect_uri));
    json_object_object_add(out, "expires_in", json_object_new_int(AUTHORIZE_WAIT_SECONDS));
    return out;
}

json_object *mcp_oauth_status(const MCPServer *server) {
    if (!server->config.oauth_grant[0]) return NULL;
    json_object *out = json_object_new_object();
    pthread_mutex_lock(&oauth_mutex);
    OAuthState *st = state_for(server);
    json_object_object_add(out, "grant", json_object_new_string(server->config.oauth_grant));
    if (st) {
        json_object_object_add(out, "authorized", json_object_new_boolean(st->access_token[0] != '\0'));
        json_object_object_add(out, "expires_at", json_object_new_int64((int64_t)st->expires_at));
        json_object_object_add(out, "authorization_server", json_object_new_string(st->issuer));
        json_object_object_add(out, "scope", json_object_new_string(st->scope));
        json_object_object_add(out, "pending_authorization", json_object_new_boolean(st->pending_authorization));
        if (st->last_error[0]) json_object_object_add(out, "last_error", json_object_new_string(st->last_error));
    }
    pthread_mutex_unlock(&oauth_mutex);
    return out;
}
