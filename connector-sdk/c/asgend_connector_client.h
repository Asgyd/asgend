/* ASGEND Connector SDK for C: process and external transports (json-c).
 *
 * Single-threaded: ac_call() waits for its answer and serves host requests
 * that arrive meanwhile; ac_run() serves host requests until the host sends
 * connector.shutdown or closes the connection.
 *
 *     AcConnector *c = ac_open("example.c-panel", err, sizeof(err));
 *     ac_on(c, "ui.command.run", on_command, NULL);
 *     ac_start(c, err, sizeof(err));                    // connector.hello
 *     json_object_put(ac_call(c, "ui.panel.register", params, NULL, err, sizeof(err)));
 *     return ac_run(c);
 *
 * Transport: stdin/stdout when the host started the Connector
 * (ASGEND_CONNECTOR_TRANSPORT=stdio); otherwise the Unix socket in
 * ASGEND_SOCKET with the token in ASGEND_CONNECTOR_TOKEN.
 * For in-process Connectors see asgend_connector.h.
 */
#ifndef ASGEND_CONNECTOR_CLIENT_H
#define ASGEND_CONNECTOR_CLIENT_H

#include <json-c/json.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AC_SDK_VERSION "1.0"

typedef struct AcConnector AcConnector;

/* A host request. Return the result (ownership passes to the SDK), or NULL
   after setting *error_code and error_message for an error answer. */
typedef json_object *(*AcHandler)(AcConnector *connector, json_object *params, void *user,
                                  int *error_code, char *error_message, size_t message_size);
/* An orchestrator hook: return NULL to continue, or {"action": ...}. */
typedef json_object *(*AcHook)(AcConnector *connector, const char *task_id, json_object *payload, void *user);

AcConnector *ac_open(const char *connector_id, char *err, size_t err_size);
int ac_on(AcConnector *connector, const char *method, AcHandler handler, void *user);
int ac_hook(AcConnector *connector, const char *hook, int priority, int timeout_ms, AcHook fn, void *user);
/* connector.hello and the hooks.register calls. Returns the hello result. */
json_object *ac_start(AcConnector *connector, char *err, size_t err_size);
/* Call a host method; `params` is consumed. NULL on error: *code (may be
   NULL) and err describe it. */
json_object *ac_call(AcConnector *connector, const char *method, json_object *params, int *code, char *err, size_t err_size);
/* Serve host requests; returns 0 after connector.shutdown, 1 if the connection closed. */
int ac_run(AcConnector *connector);
void ac_close(AcConnector *connector);

#ifdef __cplusplus
}
#endif

#endif
