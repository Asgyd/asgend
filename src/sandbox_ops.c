/* Sandbox operations of the daemon (spec §13.2, §13 modes).
 *
 * Each task workspace is guarded by a store in <asgend_home>/sandbox/<task>.
 * Clients see checkpoints and rollbacks through these ops (JSON-RPC
 * checkpoint.*, action.revert, sandbox.exec, changes.*) and through task
 * events (sandbox_checkpoint, sandbox_rollback, sandbox_action_reverted,
 * sandbox_exec, sandbox_changes_*).
 *
 * Server modes: `local` and `both` run sandboxed work; `relay` only relays
 * (it never executes programs), so every mutating sandbox op is refused there
 * and sandbox_status says why.
 */
#include "sandbox_ops.h"

#include "asgend_sandbox.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static json_object *reply(bool ok, const char *error) {
    json_object *o = json_object_new_object();
    json_object_object_add(o, "ok", json_object_new_boolean(ok));
    if (!ok && error) json_object_object_add(o, "error", json_object_new_string(error));
    return o;
}

/* Merge a library report into an ok/error reply. */
static json_object *finish(int rc, json_object *report, const char *err) {
    json_object *o = report && json_object_is_type(report, json_type_object) ? report : json_object_new_object();
    if (report && o != report) json_object_put(report);
    json_object_object_add(o, "ok", json_object_new_boolean(rc == 0));
    if (rc != 0) json_object_object_add(o, "error", json_object_new_string(err && *err ? err : "sandbox operation failed"));
    return o;
}

bool sandbox_mode_allows_execution(const Runtime *rt) {
    return strcmp(rt->config.server_mode, "relay") != 0;
}

static bool task_id_safe(const char *id) {
    if (!id || !*id || strlen(id) >= AO_MAX_ID) return false;
    for (const char *p = id; *p; ++p)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '-' || *p == '_')) return false;
    return true;
}

static SbStore *open_store(Runtime *rt, const char *task_id, char *err, size_t err_size) {
    char workspace[AO_MAX_PATH], state[AO_MAX_PATH + 160];
    if (!task_id_safe(task_id)) { (void)snprintf(err, err_size, "invalid task_id"); return NULL; }
    if (db_task_workspace_path(rt, task_id, workspace, sizeof(workspace)) != 0) {
        (void)snprintf(err, err_size, "task has no workspace");
        return NULL;
    }
    (void)snprintf(state, sizeof(state), "%s/sandbox/%s", rt->config.asgend_home, task_id);
    SbStore *store = sb_open(workspace, state, err, err_size);
    if (!store) return NULL;
    sb_set_retention(store, rt->config.sandbox_checkpoint_retention);
    json_object *context = json_object_new_object();
    json_object_object_add(context, "task_id", json_object_new_string(task_id));
    json_object_object_add(context, "event_cursor", json_object_new_int64(db_events_last_id(rt)));
    sb_set_context(store, context);
    json_object_put(context);
    return store;
}

static void policy_from_config(const Runtime *rt, SbPolicy *p) {
    sb_policy_defaults(p);
    const Config *c = &rt->config;
    p->enabled = c->sandbox_enabled;
    p->require_isolation = c->sandbox_enabled && c->sandbox_require_landlock;
    p->allow_network = c->sandbox_allow_network;
    p->cpu_seconds = c->sandbox_cpu_seconds;
    p->memory_mb = c->sandbox_memory_mb;
    p->file_size_mb = c->sandbox_file_size_mb;
    p->open_files = c->sandbox_open_files;
    p->max_processes = c->sandbox_max_processes;
    p->timeout_ms = c->sandbox_exec_timeout_ms;
    p->cgroup_parent = c->sandbox_cgroup_parent[0] ? c->sandbox_cgroup_parent : NULL;
    for (size_t i = 0; i < c->sandbox_allow_command_count && i < SB_MAX_PATTERNS; ++i) p->allow_commands[p->allow_command_count++] = c->sandbox_allow_commands[i];
    for (size_t i = 0; i < c->sandbox_deny_command_count && i < SB_MAX_PATTERNS; ++i) p->deny_commands[p->deny_command_count++] = c->sandbox_deny_commands[i];
    for (size_t i = 0; i < c->sandbox_read_path_count && i < SB_MAX_PATTERNS; ++i) p->read_paths[p->read_path_count++] = c->sandbox_read_paths[i];
}

static void emit(Runtime *rt, const char *task_id, const char *type, const char *message, json_object *payload) {
    (void)db_append_task_event(rt, task_id, type, "sandbox", message, payload);
}

static const char *str_field(json_object *request, const char *key) {
    const char *value = NULL;
    return json_get_string(request, key, &value) == 0 ? value : NULL;
}

static bool bool_field(json_object *request, const char *key) {
    json_object *v = NULL;
    return json_object_object_get_ex(request, key, &v) && json_object_get_boolean(v);
}

static json_object *paths_field(json_object *request, char *err, size_t err_size, bool *bad) {
    json_object *v = NULL;
    *bad = false;
    if (!json_object_object_get_ex(request, "paths", &v) || !v) return NULL;
    if (!json_object_is_type(v, json_type_array)) { *bad = true; (void)snprintf(err, err_size, "paths must be an array of relative paths"); return NULL; }
    for (size_t i = 0; i < json_object_array_length(v); ++i) {
        json_object *item = json_object_array_get_idx(v, i);
        const char *p = json_object_is_type(item, json_type_string) ? json_object_get_string(item) : NULL;
        if (!p || !*p || p[0] == '/' || strstr(p, "..")) { *bad = true; (void)snprintf(err, err_size, "paths must be relative and stay inside the workspace"); return NULL; }
    }
    return v;
}

static bool source_allowed(const Runtime *rt, const char *source, char *real, size_t real_size) {
    char resolved[PATH_MAX];
    if (!source || !realpath(source, resolved)) return false;
    (void)snprintf(real, real_size, "%s", resolved);
    for (size_t i = 0; i < rt->config.sandbox_import_root_count; ++i) {
        char root[PATH_MAX];
        if (!realpath(rt->config.sandbox_import_roots[i], root)) continue;
        size_t n = strlen(root);
        if (!strncmp(resolved, root, n) && (resolved[n] == '/' || resolved[n] == '\0')) return true;
    }
    return false;
}

static json_object *status_reply(Runtime *rt) {
    json_object *o = reply(true, NULL);
    json_object_object_add(o, "mode", json_object_new_string(rt->config.server_mode));
    json_object_object_add(o, "execution", json_object_new_boolean(sandbox_mode_allows_execution(rt)));
    if (!sandbox_mode_allows_execution(rt))
        json_object_object_add(o, "reason", json_object_new_string("relay mode does not run models or programs; use a local or both server"));
    char probe[AO_MAX_PATH + 32];
    (void)snprintf(probe, sizeof(probe), "%s/sandbox", rt->config.asgend_home);
    json_object_object_add(o, "capabilities", sb_capabilities(probe));
    json_object *policy = json_object_new_object();
    json_object_object_add(policy, "isolation", json_object_new_boolean(rt->config.sandbox_enabled));
    json_object_object_add(policy, "require_isolation", json_object_new_boolean(rt->config.sandbox_enabled && rt->config.sandbox_require_landlock));
    json_object_object_add(policy, "network", json_object_new_boolean(rt->config.sandbox_allow_network));
    json_object_object_add(policy, "checkpoint_actions", json_object_new_boolean(rt->config.sandbox_checkpoint_actions));
    json_object_object_add(policy, "checkpoint_retention", json_object_new_int(rt->config.sandbox_checkpoint_retention));
    json_object_object_add(policy, "exec_timeout_ms", json_object_new_int(rt->config.sandbox_exec_timeout_ms));
    json_object *allow = json_object_new_array(), *deny = json_object_new_array(), *roots = json_object_new_array();
    for (size_t i = 0; i < rt->config.sandbox_allow_command_count; ++i) json_object_array_add(allow, json_object_new_string(rt->config.sandbox_allow_commands[i]));
    for (size_t i = 0; i < rt->config.sandbox_deny_command_count; ++i) json_object_array_add(deny, json_object_new_string(rt->config.sandbox_deny_commands[i]));
    for (size_t i = 0; i < rt->config.sandbox_import_root_count; ++i) json_object_array_add(roots, json_object_new_string(rt->config.sandbox_import_roots[i]));
    json_object_object_add(policy, "allow_commands", allow);
    json_object_object_add(policy, "deny_commands", deny);
    json_object_object_add(policy, "import_roots", roots);
    json_object_object_add(o, "policy", policy);
    return o;
}

static const char *const SANDBOX_OPS[] = {
    "sandbox_status", "checkpoint_create", "checkpoint_list", "checkpoint_diff", "checkpoint_rollback",
    "action_revert", "sandbox_exec", "changes_import", "changes_review", "changes_apply", "changes_reject", NULL};

bool sandbox_handles(const char *op) {
    for (size_t i = 0; op && SANDBOX_OPS[i]; ++i) if (!strcmp(op, SANDBOX_OPS[i])) return true;
    return false;
}

json_object *sandbox_handle_op(Runtime *rt, const char *op, json_object *request) {
    if (!sandbox_handles(op)) return NULL;
    if (!strcmp(op, "sandbox_status")) return status_reply(rt);
    bool read_only = !strcmp(op, "checkpoint_list") || !strcmp(op, "checkpoint_diff") || !strcmp(op, "changes_review");
    if (!read_only && !sandbox_mode_allows_execution(rt))
        return reply(false, "sandbox operations are not available in relay mode (server.mode = relay)");
    const char *task_id = str_field(request, "task_id");
    if (!task_id || !*task_id) return reply(false, "task_id is required");
    char err[1024] = "", actor[96];
    const char *who = str_field(request, "connector");
    (void)snprintf(actor, sizeof(actor), "%s%s", who ? "connector:" : "client", who ? who : "");
    SbStore *store = open_store(rt, task_id, err, sizeof(err));
    if (!store) return reply(false, err);
    json_object *report = NULL, *out = NULL;
    int rc = -1;
    if (!strcmp(op, "checkpoint_create")) {
        char id[SB_ID_MAX];
        const char *label = str_field(request, "label");
        rc = sb_checkpoint(store, label && *label ? label : "manual", actor, id, &report, err, sizeof(err));
        if (rc == 0) emit(rt, task_id, "sandbox_checkpoint", "A checkpoint of the task workspace was taken.", report);
    } else if (!strcmp(op, "checkpoint_list")) {
        report = sb_list(store);
        rc = 0;
    } else if (!strcmp(op, "checkpoint_diff")) {
        const char *from = str_field(request, "from");
        if (!from) (void)snprintf(err, sizeof(err), "from is required");
        else {
            report = sb_diff(store, from, str_field(request, "to"), bool_field(request, "text"), err, sizeof(err));
            rc = report ? 0 : -1;
        }
    } else if (!strcmp(op, "checkpoint_rollback")) {
        const char *id = str_field(request, "checkpoint_id");
        if (!id) (void)snprintf(err, sizeof(err), "checkpoint_id is required");
        else {
            rc = sb_rollback(store, id, actor, &report, err, sizeof(err));
            if (report) emit(rt, task_id, "sandbox_rollback", rc == 0 ? "The task workspace was rolled back to a checkpoint." : "A rollback did not complete.", report);
        }
    } else if (!strcmp(op, "action_revert")) {
        const char *id = str_field(request, "action_id");
        if (!id) (void)snprintf(err, sizeof(err), "action_id is required");
        else {
            rc = sb_action_revert(store, id, bool_field(request, "force"), actor, &report, err, sizeof(err));
            if (rc == 0) emit(rt, task_id, "sandbox_action_reverted", "One action was undone in the task workspace.", report);
        }
    } else if (!strcmp(op, "sandbox_exec")) {
        json_object *argv_json = NULL;
        size_t argc = json_object_object_get_ex(request, "argv", &argv_json) && json_object_is_type(argv_json, json_type_array)
            ? json_object_array_length(argv_json) : 0;
        const char **argv = argc && argc <= 256 ? calloc(argc + 1, sizeof(*argv)) : NULL;
        for (size_t i = 0; argv && i < argc; ++i) {
            json_object *item = json_object_array_get_idx(argv_json, i);
            argv[i] = json_object_is_type(item, json_type_string) ? json_object_get_string(item) : NULL;
            if (!argv[i]) { free(argv); argv = NULL; break; }
        }
        if (!argv) (void)snprintf(err, sizeof(err), "argv must be a non-empty array of strings");
        else {
            SbPolicy policy;
            policy_from_config(rt, &policy);
            json_object *timeout = NULL;
            if (json_object_object_get_ex(request, "timeout_ms", &timeout) && json_object_is_type(timeout, json_type_int)) {
                int requested = json_object_get_int(timeout);
                if (requested > 0 && requested < policy.timeout_ms) policy.timeout_ms = requested;
            }
            SbExecResult result;
            rc = sb_exec(store, &policy, argv, actor, &result, err, sizeof(err));
            report = json_object_new_object();
            json_object_object_add(report, "action", json_object_new_string(result.action_id));
            json_object_object_add(report, "exit_code", json_object_new_int(result.exit_code));
            if (result.signal) json_object_object_add(report, "signal", json_object_new_int(result.signal));
            json_object_object_add(report, "timed_out", json_object_new_boolean(result.timed_out));
            json_object_object_add(report, "duration_ms", json_object_new_int64(result.duration_ms));
            json_object_object_add(report, "stdout", json_object_new_string(result.out ? result.out : ""));
            json_object_object_add(report, "stderr", json_object_new_string(result.err ? result.err : ""));
            json_object_object_add(report, "stdout_truncated", json_object_new_boolean(result.out_truncated));
            json_object_object_add(report, "stderr_truncated", json_object_new_boolean(result.err_truncated));
            if (result.isolation) json_object_object_add(report, "isolation", json_object_get(result.isolation));
            if (result.action_id[0]) {
                json_object *event = json_object_new_object();
                json_object_object_add(event, "action", json_object_new_string(result.action_id));
                json_object_object_add(event, "exit_code", json_object_new_int(result.exit_code));
                json_object_object_add(event, "timed_out", json_object_new_boolean(result.timed_out));
                json_object *jargv = NULL;
                json_object_deep_copy(argv_json, &jargv, NULL);
                json_object_object_add(event, "argv", jargv);
                emit(rt, task_id, "sandbox_exec", "A command ran in the task sandbox.", event);
                json_object_put(event);
            }
            sb_exec_result_free(&result);
            free(argv);
        }
    } else if (!strcmp(op, "changes_import")) {
        char real[PATH_MAX];
        const char *source = str_field(request, "source");
        if (!source_allowed(rt, source, real, sizeof(real)))
            (void)snprintf(err, sizeof(err), "source must be inside one of sandbox.import_roots");
        else {
            rc = sb_import(store, real, actor, &report, err, sizeof(err));
            if (rc == 0) emit(rt, task_id, "sandbox_changes_imported", "A host directory was imported into the task sandbox.", report);
        }
    } else if (!strcmp(op, "changes_review")) {
        report = sb_review(store, err, sizeof(err));
        rc = report ? 0 : -1;
    } else if (!strcmp(op, "changes_apply") || !strcmp(op, "changes_reject")) {
        bool bad = false;
        json_object *paths = paths_field(request, err, sizeof(err), &bad);
        if (!bad) {
            bool apply = !strcmp(op, "changes_apply");
            if (apply) {
                /* the source must still be an allowed root (the configuration may have changed) */
                json_object *list = sb_list(store);
                json_object *src = NULL;
                char real[PATH_MAX];
                const char *source = json_object_object_get_ex(list, "source", &src) ? json_object_get_string(src) : NULL;
                if (!source_allowed(rt, source, real, sizeof(real))) (void)snprintf(err, sizeof(err), "the source is no longer inside sandbox.import_roots");
                else rc = sb_apply(store, paths, bool_field(request, "force"), actor, &report, err, sizeof(err));
                json_object_put(list);
            } else rc = sb_reject(store, paths, actor, &report, err, sizeof(err));
            if (report) emit(rt, task_id, apply ? "sandbox_changes_applied" : "sandbox_changes_rejected",
                             apply ? "Reviewed changes were applied to the host." : "Reviewed changes were rejected.", report);
        }
    }
    sb_close(store);
    out = finish(rc, report, err);
    return out;
}

/* ------------------------------------------------------------------ agent actions */

void sandbox_agent_action_begin(Runtime *rt, const char *task_id, const char *kind, const char *summary, char id[32]) {
    id[0] = '\0';
    if (!rt->config.sandbox_checkpoint_actions || !sandbox_mode_allows_execution(rt) || !task_id_safe(task_id)) return;
    char err[512];
    SbStore *store = open_store(rt, task_id, err, sizeof(err));
    if (!store) return;
    if (sb_action_begin(store, kind, summary, "agent", id, err, sizeof(err)) != 0) id[0] = '\0';
    sb_close(store);
}

void sandbox_agent_action_end(Runtime *rt, const char *task_id, const char *id, int status) {
    if (!id || !*id) return;
    char err[512];
    SbStore *store = open_store(rt, task_id, err, sizeof(err));
    if (!store) return;
    json_object *touched = NULL;
    if (sb_action_end(store, id, status, NULL, &touched, err, sizeof(err)) == 0 && touched && json_object_array_length(touched)) {
        json_object *payload = json_object_new_object();
        json_object_object_add(payload, "action", json_object_new_string(id));
        json_object_object_add(payload, "touched", json_object_get(touched));
        emit(rt, task_id, "sandbox_action", "An agent action changed the task workspace (checkpointed; it can be reverted).", payload);
        json_object_put(payload);
    }
    if (touched) json_object_put(touched);
    sb_close(store);
}
