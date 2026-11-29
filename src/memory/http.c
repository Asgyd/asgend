/* Shared OpenAI-compatible HTTP client for the project-memory module:
   endpoint normalization, transport safety, bounded JSON POST and strict
   JSON parsing. Used by embeddings, enrichment, query planning and reranking. */
#include "internal.h"

#include <ctype.h>
#include <curl/curl.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define MEMORY_HTTP_MAX_RESPONSE (4U * 1024U * 1024U)
#define MEMORY_HTTP_MAX_BASE_URL 1500U

typedef struct {
    char *data;
    size_t length;
    size_t capacity;
    bool too_large;
} HttpBody;

static size_t http_body_write(void *contents, size_t size, size_t nmemb, void *opaque) {
    HttpBody *body = opaque;
    if (size && nmemb > SIZE_MAX / size) return 0;
    size_t bytes = size * nmemb;
    if (bytes > MEMORY_HTTP_MAX_RESPONSE - body->length) {
        body->too_large = true;
        return 0;
    }
    size_t needed = body->length + bytes + 1;
    if (needed > body->capacity) {
        size_t capacity = body->capacity ? body->capacity : 4096U;
        while (capacity < needed) capacity *= 2U;
        if (capacity > MEMORY_HTTP_MAX_RESPONSE + 1U) capacity = MEMORY_HTTP_MAX_RESPONSE + 1U;
        char *grown = realloc(body->data, capacity);
        if (!grown) return 0;
        body->data = grown;
        body->capacity = capacity;
    }
    memcpy(body->data + body->length, contents, bytes);
    body->length += bytes;
    body->data[body->length] = '\0';
    return bytes;
}

static bool ends_with(const char *text, size_t length, const char *suffix) {
    size_t suffix_length = strlen(suffix);
    return length >= suffix_length && memcmp(text + length - suffix_length, suffix, suffix_length) == 0;
}

/* Authority (host[:port]) of an http(s) URL; NULL for other schemes. */
static const char *url_authority(const char *url, size_t *length, bool *https) {
    *https = strncmp(url, "https://", 8) == 0;
    if (!*https && strncmp(url, "http://", 7) != 0) return NULL;
    const char *authority = url + (*https ? 8 : 7);
    const char *end = strpbrk(authority, "/?#");
    *length = end ? (size_t)(end - authority) : strlen(authority);
    return authority;
}

bool asgend_memory_http_is_loopback(const char *endpoint) {
    bool https = false;
    size_t length = 0;
    const char *authority = endpoint ? url_authority(endpoint, &length, &https) : NULL;
    if (!authority || memchr(authority, '@', length)) return false;
    if (length >= 5U && memcmp(authority, "[::1]", 5U) == 0) return length == 5U || authority[5] == ':';
    const char *port = memchr(authority, ':', length);
    size_t host_length = port ? (size_t)(port - authority) : length;
    return (host_length == 9U && strncasecmp(authority, "localhost", 9U) == 0) ||
           (host_length == 9U && memcmp(authority, "127.0.0.1", 9U) == 0);
}

int asgend_memory_http_endpoint(const char *base, AsgendMemoryApiKind kind, char *endpoint, size_t size) {
    if (!base || !*base || strlen(base) > MEMORY_HTTP_MAX_BASE_URL || strpbrk(base, "?#")) return -1;
    size_t length = strlen(base);
    while (length && base[length - 1U] == '/') --length;
    if (!length) return -1;
    const char *path = kind == ASGEND_MEMORY_API_EMBEDDINGS ? "/embeddings" : "/chat/completions";
    char suffix[32];
    if (ends_with(base, length, path)) suffix[0] = '\0';
    else (void)snprintf(suffix, sizeof(suffix), "%s%s", ends_with(base, length, "/v1") ? "" : "/v1", path);
    int written = snprintf(endpoint, size, "%.*s%s", (int)length, base, suffix);
    if (written < 0 || (size_t)written >= size) return -1;
    bool https = false;
    size_t authority_length = 0;
    const char *authority = url_authority(endpoint, &authority_length, &https);
    return authority && authority_length && !memchr(authority, '@', authority_length) ? 0 : -1;
}

json_object *asgend_memory_json_parse_object(const char *text, size_t length) {
    if (!text || length > (size_t)INT32_MAX) return NULL;
    json_tokener *tokener = json_tokener_new_ex(32);
    if (!tokener) return NULL;
    json_object *parsed = json_tokener_parse_ex(tokener, text, (int)length);
    bool valid = parsed && json_tokener_get_error(tokener) == json_tokener_success &&
                 json_object_is_type(parsed, json_type_object);
    for (size_t i = valid ? json_tokener_get_parse_end(tokener) : length; i < length; ++i)
        if (!isspace((unsigned char)text[i])) { valid = false; break; }
    json_tokener_free(tokener);
    if (!valid && parsed) { json_object_put(parsed); parsed = NULL; }
    return parsed;
}

json_object *asgend_memory_chat_payload(const char *model, const char *system_prompt, const char *user_text) {
    json_object *payload = json_object_new_object();
    json_object *messages = json_object_new_array();
    json_object *system = json_object_new_object();
    json_object *user = json_object_new_object();
    if (!payload || !messages || !system || !user) {
        json_object_put(payload);
        json_object_put(messages);
        json_object_put(system);
        json_object_put(user);
        return NULL;
    }
    json_object_object_add(payload, "model", json_object_new_string(model));
    json_object_object_add(payload, "temperature", json_object_new_double(0.0));
    json_object_object_add(system, "role", json_object_new_string("system"));
    json_object_object_add(system, "content", json_object_new_string(system_prompt));
    json_object_object_add(user, "role", json_object_new_string("user"));
    json_object_object_add(user, "content", json_object_new_string(user_text));
    json_object_array_add(messages, system);
    json_object_array_add(messages, user);
    json_object_object_add(payload, "messages", messages);
    return payload;
}

const char *asgend_memory_chat_content(json_object *response) {
    json_object *choices = NULL, *message = NULL, *content = NULL;
    if (!json_object_object_get_ex(response, "choices", &choices) || !json_object_is_type(choices, json_type_array) ||
        json_object_array_length(choices) == 0) return NULL;
    json_object *first = json_object_array_get_idx(choices, 0);
    if (!first || !json_object_object_get_ex(first, "message", &message) ||
        !json_object_object_get_ex(message, "content", &content) || !json_object_is_type(content, json_type_string))
        return NULL;
    return json_object_get_string(content);
}

static struct curl_slist *json_headers(const char *api_key) {
    struct curl_slist *headers = curl_slist_append(NULL, "Content-Type: application/json");
    struct curl_slist *next = headers ? curl_slist_append(headers, "Accept: application/json") : NULL;
    if (!next) { curl_slist_free_all(headers); return NULL; }
    headers = next;
    if (api_key && *api_key) {
        char auth[2048];
        int n = snprintf(auth, sizeof(auth), "Authorization: Bearer %s", api_key);
        next = n > 0 && (size_t)n < sizeof(auth) ? curl_slist_append(headers, auth) : NULL;
        if (!next) { curl_slist_free_all(headers); return NULL; }
        headers = next;
    }
    return headers;
}

int asgend_memory_http_post_json(const char *endpoint, const char *api_key, json_object *payload,
                                 unsigned int timeout_seconds, const char *label,
                                 json_object **response_out, char *error, size_t error_size) {
    *response_out = NULL;
    if (api_key && strpbrk(api_key, "\r\n")) {
        asgend_memory_internal_set_error(error, error_size, "API key contains an invalid line break");
        return -1;
    }
    if (api_key && *api_key && strncmp(endpoint, "https://", 8) != 0 && !asgend_memory_http_is_loopback(endpoint)) {
        asgend_memory_internal_set_error(error, error_size, "API keys require HTTPS; plain HTTP is allowed only for loopback endpoints");
        return -1;
    }
    const char *payload_text = json_object_to_json_string_ext(payload, JSON_C_TO_STRING_PLAIN);
    if (!payload_text) {
        asgend_memory_internal_set_error(error, error_size, "cannot serialize %s request", label);
        return -1;
    }
    CURL *curl = curl_easy_init();
    struct curl_slist *headers = json_headers(api_key);
    if (!curl || !headers) {
        curl_slist_free_all(headers);
        if (curl) curl_easy_cleanup(curl);
        asgend_memory_internal_set_error(error, error_size, "cannot initialize %s HTTP request", label);
        return -1;
    }
    HttpBody body = {0};
    curl_easy_setopt(curl, CURLOPT_URL, endpoint);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, payload_text);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)strlen(payload_text));
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, http_body_write);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, (long)(timeout_seconds ? timeout_seconds : 120U));
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
#if LIBCURL_VERSION_NUM >= 0x075500
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
#else
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS, CURLPROTO_HTTP | CURLPROTO_HTTPS);
#endif
    CURLcode status = curl_easy_perform(curl);
    long http_status = 0;
    (void)curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_status);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    int rc = -1;
    if (status != CURLE_OK) {
        if (body.too_large) asgend_memory_internal_set_error(error, error_size, "%s response exceeded 4 MiB", label);
        else asgend_memory_internal_set_error(error, error_size, "%s", curl_easy_strerror(status));
    } else if (http_status < 200 || http_status >= 300) {
        asgend_memory_internal_set_error(error, error_size, "%s API returned HTTP %ld", label, http_status);
    } else if (!(*response_out = asgend_memory_json_parse_object(body.data, body.length))) {
        asgend_memory_internal_set_error(error, error_size, "%s API returned invalid JSON", label);
    } else {
        rc = 0;
    }
    free(body.data);
    return rc;
}
