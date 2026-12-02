/* Upper node in C: node.provide with protocol "connector"; node.complete upper-cases. */
#include "asgend_connector_client.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

static json_object *on_complete(AcConnector *c, json_object *params, void *user, int *code, char *message, size_t size) {
    (void)c; (void)user; (void)code; (void)message; (void)size;
    json_object *messages = json_object_object_get(params, "messages");
    const char *last = "";
    for (size_t i = 0; i < json_object_array_length(messages); ++i) {
        json_object *m = json_object_array_get_idx(messages, i);
        const char *role = json_object_get_string(json_object_object_get(m, "role"));
        json_object *content = json_object_object_get(m, "content");
        if (role && !strcmp(role, "user") && json_object_is_type(content, json_type_string)) last = json_object_get_string(content);
    }
    char text[200];
    size_t n = 0;
    for (; last[n] && last[n] != '\n' && n + 1 < sizeof(text); ++n) text[n] = (char)toupper((unsigned char)last[n]);
    text[n] = '\0';
    char answer[260];
    (void)snprintf(answer, sizeof(answer), "upper-node: %s", text);
    json_object *result = json_object_new_object();
    json_object_object_add(result, "content", json_object_new_string(answer));
    return result;
}

int main(void) {
    char err[256] = "";
    AcConnector *c = ac_open("example.c-upper-node", err, sizeof(err));
    if (!c) { fprintf(stderr, "open: %s\n", err); return 1; }
    ac_on(c, "node.complete", on_complete, NULL);
    json_object *hello = ac_start(c, err, sizeof(err));
    if (!hello) { fprintf(stderr, "hello: %s\n", err); return 1; }
    json_object_put(hello);
    json_object *result = ac_call(c, "node.provide", json_tokener_parse(
        "{\"node_id\":\"upper\",\"protocol\":\"connector\",\"models\":[{\"id\":\"connector-upper\",\"tier\":\"fast\"}]}"),
        NULL, err, sizeof(err));
    if (!result) { fprintf(stderr, "node.provide: %s\n", err); return 1; }
    json_object_put(result);
    int rc = ac_run(c);
    ac_close(c);
    return rc == 0 ? 0 : 1;
}
