/* Connector runtime (spec §10.4): registry, sessions, permissions, hooks,
 * panels, file handlers, nodes, capabilities, catalog entries, sources and
 * sinks. The protocol is described once, in connector-sdk/schemas/, which is
 * embedded in the daemon and used to validate every call.
 *
 * Sessions: an external Connector connects to the daemon's socket and calls
 * connector.hello; a process Connector is started by the runtime with one end
 * of a socketpair as its stdin and stdout; a library Connector is loaded
 * in process through asgend_connector.h. All three speak the same JSON-RPC.
 */
#ifndef ASGEND_CONNECTOR_H
#define ASGEND_CONNECTOR_H

#include "orchestration.h"
#include "runtime.h"

#define CONNECTOR_SDK_VERSION "1.0.0"
#define CONNECTOR_SYSTEM_TASK "_connectors"   /* task id of global connector events */

enum {
    CONNECTOR_ERR_UNAUTHORIZED = -32001,
    CONNECTOR_ERR_PERMISSION = -32003,
    CONNECTOR_ERR_NOT_FOUND = -32004,
    CONNECTOR_ERR_CONFLICT = -32009,
    CONNECTOR_ERR_NOT_APPROVED = -32010,
    CONNECTOR_ERR_DISABLED = -32011,
    CONNECTOR_ERR_SDK_VERSION = -32012,
    CONNECTOR_ERR_HELLO_REQUIRED = -32013,
    CONNECTOR_ERR_UNKNOWN = -32014,
    CONNECTOR_ERR_LIMIT = -32015,
    CONNECTOR_ERR_INTEGRITY = -32016,
};

typedef struct ConnectorSession ConnectorSession;

/* Lifecycle: load schemas, discover manifests, start approved Connectors. */
int connectors_init(Runtime *rt, char *err, size_t err_size);
void connectors_shutdown(Runtime *rt);

/* ---- sessions (server.c) ---- */
/* bound_id: the process Connector this connection belongs to, or NULL. */
ConnectorSession *connector_session_open(Runtime *rt, int fd, const char *bound_id);
void connector_session_close(ConnectorSession *session);
bool connector_session_bound(const ConnectorSession *session);
/* Serialized write of one JSON-RPC message. */
int connector_session_send(ConnectorSession *session, json_object *message);
/* A response from the Connector to a host request. */
void connector_session_deliver(ConnectorSession *session, json_object *message);
bool connector_method_known(const char *method);
/* Connector methods (connector.hello, ui.panel.register, ...). *handled is
   false for methods that are not Connector methods. */
json_object *connector_session_handle(ConnectorSession *session, json_object *id, const char *method,
                                      json_object *params, bool owner, bool *handled);
/* Bound sessions: may this JSON-RPC method of the daemon be called? For
   task.submit and asgend.dispatch `request` receives its "source". */
bool connector_session_may(ConnectorSession *session, const char *method, json_object *request, int *code, char *why,
                           size_t why_size);
/* Implemented in server.c: the JSON-RPC loop of a process Connector's
   connection, and one message of an in-process (library) Connector. */
void server_run_connector_connection(Runtime *rt, int fd, ConnectorSession *session);
json_object *server_connector_message(Runtime *rt, ConnectorSession *session, json_object *message);

/* ---- daemon operations for clients and the owner ---- */
/* connector_list/approve/revoke/reload, ui_panels, ui_commands, ui_status_items,
   ui_file_open, ui_command_execute. NULL when `op` is not one of them. */
json_object *connectors_handle_op(Runtime *rt, const char *op, json_object *request);
/* Legacy {"op", "connector": id} requests of a built-in client (dogfooding):
   0 when the Connector exists, is enabled and holds the op's permission. */
int connectors_check_client(Runtime *rt, const char *connector_id, const char *op, char *err, size_t err_size);
/* Permission a daemon JSON-RPC method needs, NULL = owner only, "" = none. */
const char *connector_permission_for_method(const char *method);

/* ---- pipeline ---- */
typedef struct {
    bool blocked;
    char connector[64];
    char reason[512];
    int ran;            /* hooks that answered */
} HookOutcome;
/* Run the hooks registered for `hook` in priority order. Returns the
   payload after all patches (caller owns; a copy even when unchanged). */
json_object *connectors_run_hook(Runtime *rt, const char *hook, const char *task_id, json_object *payload, HookOutcome *outcome);
bool connectors_have_hook(Runtime *rt, const char *hook);
/* Chat completion on a model of a Connector node (api_type "connector"). */
json_object *connectors_node_complete(Runtime *rt, const LocalModel *model, json_object *messages, json_object *functions,
                                      char *err, size_t err_size);
/* Catalog entries provided by Connectors (skills, knowledge, MCP = capabilities). */
void connectors_catalog_append(Runtime *rt, CatalogKind kind, Catalog *catalog, int preview_lines);
/* Grant the agent the functions of a Connector named by an MCP catalog entry
   "connector/<id>.md"; false when the entry is not a Connector. */
bool connectors_grant_capabilities(Runtime *rt, Agent *agent, const char *server);
/* OpenAI function schema for "cap__<connector>__<name>", or NULL. */
json_object *connectors_capability_schema(Runtime *rt, const char *function);
char *connectors_capability_invoke(Runtime *rt, const char *function, json_object *arguments, const char *task_id,
                                   char *err, size_t err_size);
/* Content of a skill "connector/<id>/<name>" (caller frees), or NULL. */
char *connectors_skill_content(Runtime *rt, const char *path);
/* Sinks and on_complete/on_error after a task reaches a final status. */
void connectors_task_finished(Runtime *rt, const char *task_id, const char *status, const char *source, json_object *result);

#endif
