/* Daemon side of the shared execution library (spec §13.2): every task's
 * workspace is guarded by a sandbox store under <asgend_home>/sandbox/<task>.
 * Operations, events and the server-mode gate live here. */
#ifndef ASGEND_SANDBOX_OPS_H
#define ASGEND_SANDBOX_OPS_H

#include "runtime.h"

#include <json-c/json.h>
#include <stdbool.h>

/* The reply for a sandbox op (sandbox_status, checkpoint_*, action_revert,
   sandbox_exec, changes_*), or NULL when op is not one. */
json_object *sandbox_handle_op(Runtime *rt, const char *op, json_object *request);
/* true for the ops sandbox_handle_op answers. */
bool sandbox_handles(const char *op);
/* true when this server mode runs sandboxed work (local, both). */
bool sandbox_mode_allows_execution(const Runtime *rt);

/* Agent actions: checkpoint the task workspace before and after (no-ops when
   disabled, in relay mode or without a workspace). id is "" when skipped. */
void sandbox_agent_action_begin(Runtime *rt, const char *task_id, const char *kind, const char *summary, char id[32]);
void sandbox_agent_action_end(Runtime *rt, const char *task_id, const char *id, int status);

#endif
