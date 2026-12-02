/* Signature hook: an in-process Connector through the C ABI (asgend_connector.h).
   Every exchange is JSON-RPC text, as over the other transports. */
#include "asgend_connector.h"

#include <json-c/json.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const AsgendHost *host;

static char *call_host(const char *json) {
    char *answer = host->call(host->host_ctx, json);
    return answer;
}

static char *handle(void *ctx, const char *message_json) {
    (void)ctx;
    json_object *message = json_tokener_parse(message_json);
    const char *method = json_object_get_string(json_object_object_get(message, "method"));
    json_object *response = json_object_new_object(), *result = json_object_new_object();
    json_object_object_add(response, "jsonrpc", json_object_new_string("2.0"));
    json_object_object_add(response, "id", json_object_get(json_object_object_get(message, "id")));
    if (method && !strcmp(method, "hook.invoke")) {
        json_object *payload = json_object_object_get(json_object_object_get(message, "params"), "payload");
        const char *text = json_object_get_string(json_object_object_get(payload, "result"));
        size_t n = strlen(text ? text : "") + 40;
        char *signed_text = malloc(n);
        (void)snprintf(signed_text, n, "%s\n-- signed in process", text ? text : "");
        json_object *patch = json_object_new_object();
        json_object_object_add(patch, "result", json_object_new_string(signed_text));
        free(signed_text);
        json_object_object_add(result, "action", json_object_new_string("modify"));
        json_object_object_add(result, "patch", patch);
    }
    json_object_object_add(response, "result", result);   /* ping, shutdown: {} */
    char *text = strdup(json_object_to_json_string_ext(response, JSON_C_TO_STRING_PLAIN));
    json_object_put(response);
    json_object_put(message);
    return text;
}

static void release(void *ctx, char *text) { (void)ctx; free(text); }

int asgend_connector_init(const AsgendHost *h, AsgendConnector *out) {
    if (h->abi_version != ASGEND_CONNECTOR_ABI_VERSION) return -1;
    host = h;
    char *answer = call_host("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"connector.hello\","
                             "\"params\":{\"id\":\"example.c-signature-hook\",\"sdk_version\":\"1.0\"}}");
    bool ok = answer && strstr(answer, "\"result\"");
    host->free_string(host->host_ctx, answer);
    if (!ok) return -1;
    answer = call_host("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"hooks.register\",\"params\":{\"hook\":\"post_agent\",\"priority\":-10}}");
    ok = answer && strstr(answer, "\"result\"");
    host->free_string(host->host_ctx, answer);
    if (!ok) return -1;
    *out = (AsgendConnector){.abi_version = ASGEND_CONNECTOR_ABI_VERSION, .ctx = NULL, .handle = handle, .free_string = release};
    return 0;
}
