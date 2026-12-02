/* Hello panel in C: a tab, a file handler for .chello files and a /chello command. */
#include "asgend_connector_client.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static json_object *on_file(AcConnector *c, json_object *params, void *user, int *code, char *message, size_t size) {
    (void)c; (void)user;
    const char *path = json_object_get_string(json_object_object_get(params, "path"));
    FILE *f = fopen(path, "rb");
    if (!f) { *code = -32004; (void)snprintf(message, size, "cannot open %s", path); return NULL; }
    char text[4096];
    size_t n = fread(text, 1, sizeof(text) - 1, f);
    fclose(f);
    text[n] = '\0';
    char body[4200];
    (void)snprintf(body, sizeof(body), "C panel:\n%s", text);
    json_object *result = json_object_new_object();
    json_object_object_add(result, "text", json_object_new_string(body));
    return result;
}

static json_object *on_command(AcConnector *c, json_object *params, void *user, int *code, char *message, size_t size) {
    (void)c; (void)user; (void)code; (void)message; (void)size;
    const char *args = json_object_get_string(json_object_object_get(params, "args"));
    char text[256];
    (void)snprintf(text, sizeof(text), "Hello from C, %s!", args && *args ? args : "world");
    json_object *result = json_object_new_object();
    json_object_object_add(result, "text", json_object_new_string(text));
    return result;
}

static int call(AcConnector *c, const char *method, const char *params_json) {
    char err[256] = "";
    json_object *result = ac_call(c, method, json_tokener_parse(params_json), NULL, err, sizeof(err));
    if (!result) { fprintf(stderr, "%s failed: %s\n", method, err); return -1; }
    json_object_put(result);
    return 0;
}

int main(void) {
    char err[256] = "";
    AcConnector *c = ac_open("example.c-hello-panel", err, sizeof(err));
    if (!c) { fprintf(stderr, "open: %s\n", err); return 1; }
    ac_on(c, "file.open", on_file, NULL);
    ac_on(c, "ui.command.run", on_command, NULL);
    json_object *hello = ac_start(c, err, sizeof(err));
    if (!hello) { fprintf(stderr, "hello: %s\n", err); return 1; }
    json_object_put(hello);
    if (call(c, "ui.panel.register", "{\"panel_id\":\"main\",\"title\":\"C panel\",\"kind\":\"text\",\"text\":\"Open a .chello file.\"}") ||
        call(c, "file.open_handler.register", "{\"handler_id\":\"chello\",\"panel_id\":\"main\",\"extensions\":[\".chello\"]}") ||
        call(c, "ui.command.register", "{\"command\":\"/chello\",\"description\":\"Say hello from C\"}")) return 1;
    int rc = ac_run(c);
    ac_close(c);
    return rc == 0 ? 0 : 1;
}
