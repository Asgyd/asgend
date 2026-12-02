/* MCP client primitives: roots, sampling, elicitation (src/mcp_input.c). */
#ifndef ASGEND_MCP_INPUT_H
#define ASGEND_MCP_INPUT_H

#include "runtime.h"

/* Answer one input request (roots/list, sampling/createMessage,
   elicitation/create). Returns the result object (caller owns) or NULL. */
json_object *mcp_input_answer(Runtime *rt, const MCPServer *server, const char *method, json_object *params,
                              char *err, size_t err_size);
/* inputRequests {key: request} -> inputResponses {key: result}. */
json_object *mcp_input_fulfill(Runtime *rt, const MCPServer *server, json_object *input_requests,
                               char *err, size_t err_size);
/* Client capabilities this configuration offers (roots, sampling, elicitation.form). */
json_object *mcp_client_capabilities(const MCPServerConfig *config);

/* Elicitation broker: forms waiting for the user, and their answers. */
json_object *mcp_elicitations_pending(const char *task_id);
int mcp_elicitation_respond(const char *elicitation_id, const char *action, json_object *content,
                            char *err, size_t err_size);

#endif
