/* Shared execution library: sandbox, checkpoints and rollbacks (spec §13.2).
 *
 * One store guards one workspace (the model's working directory, separate
 * from the host). Everything that changes the workspace through the library
 * is an *action*: a checkpoint is taken before it and after it, and both,
 * with the paths the action touched, go to the action journal. From there:
 *
 *   - rollback to any checkpoint: the workspace becomes identical to it
 *     (contents, modes, symlinks; extra files removed); the state before the
 *     rollback is itself checkpointed, so a rollback can be undone;
 *   - revert of a single action: only the paths it touched return to their
 *     state before it; a path changed again by a later action is a conflict;
 *   - review / apply / reject: a host directory is imported once (the base);
 *     changes against the base are reviewed as a diff and applied to the host
 *     (refusing paths the host changed meanwhile) or rejected (restored).
 *
 * Checkpoints are trees of content-addressed objects (git-style blobs and a
 * tree manifest). Objects are cloned with FICLONE when the filesystem shares
 * extents (btrfs, XFS, bcachefs, ZFS 2.2+): the "reflink" backend, copy-on-
 * write; otherwise they are copied once and deduplicated by hash: the
 * "objects" backend. The backend is chosen by probing the host filesystem.
 *
 * Commands run isolated (sb_exec): user, mount, PID, IPC, UTS and - without
 * network - network namespaces; Landlock (writes only to the workspace);
 * seccomp; rlimits; a cgroup when one is delegated. Policy (paths, network,
 * commands) is checked first, and every decision goes to the audit log.
 *
 * A store serializes its operations with a lock file, so a daemon and a CLI
 * may share one.
 */
#ifndef ASGEND_SANDBOX_H
#define ASGEND_SANDBOX_H

#include <json-c/json.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SB_ID_MAX 32
#define SB_MAX_PATTERNS 32

typedef struct SbStore SbStore;

typedef struct {
    bool enabled;                /* false: no isolation, limits only (tests, trusted runs) */
    bool require_isolation;      /* fail when namespaces or Landlock are unavailable */
    bool allow_network;
    int cpu_seconds;
    int memory_mb;
    int file_size_mb;
    int open_files;
    int max_processes;           /* cgroup pids.max (0: no limit) */
    int timeout_ms;
    size_t output_limit;         /* bytes kept of stdout and of stderr */
    const char *read_paths[SB_MAX_PATTERNS];    /* extra host paths readable by commands */
    size_t read_path_count;
    const char *allow_commands[SB_MAX_PATTERNS];/* fnmatch on argv[0] and its basename; empty: all */
    size_t allow_command_count;
    const char *deny_commands[SB_MAX_PATTERNS]; /* wins over allow */
    size_t deny_command_count;
    const char *cgroup_parent;   /* delegated cgroup directory, or NULL */
} SbPolicy;

typedef struct {
    int exit_code;               /* -1 when killed */
    int signal;
    bool timed_out;
    long duration_ms;
    char *out;                   /* malloc'd, NUL-terminated, truncated to output_limit */
    char *err;
    bool out_truncated, err_truncated;
    json_object *isolation;      /* which layers were applied */
    char action_id[SB_ID_MAX];
} SbExecResult;

/* What the host offers: {backend, userns, landlock_abi, seccomp, cgroup}. */
json_object *sb_capabilities(const char *state_dir);
void sb_policy_defaults(SbPolicy *policy);

/* workspace: the directory guarded (created 0700 if missing);
   state_dir: where checkpoints, objects and journals live (outside the workspace). */
SbStore *sb_open(const char *workspace, const char *state_dir, char *err, size_t err_size);
void sb_close(SbStore *store);
const char *sb_backend(const SbStore *store);
/* Keep at most n checkpoints (0: unlimited); pinned ones (the base) always stay. */
void sb_set_retention(SbStore *store, int max_checkpoints);
/* Context stored with each next checkpoint (e.g. the task's event cursor); borrowed. */
void sb_set_context(SbStore *store, json_object *context);

/* Snapshot the workspace. info (optional, caller frees): {id, label, files, bytes, new_objects, ms}. */
int sb_checkpoint(SbStore *store, const char *label, const char *actor, char id[SB_ID_MAX],
                  json_object **info, char *err, size_t err_size);
/* {backend, workspace, head, base, checkpoints: [...], actions: [...], disk: {...}} */
json_object *sb_list(SbStore *store);
/* Restore the workspace to checkpoint id. report: {checkpoint, safety_checkpoint, removed, restored, identical, ms}. */
int sb_rollback(SbStore *store, const char *id, const char *actor, json_object **report, char *err, size_t err_size);
/* Changes from checkpoint `from` to `to` (NULL: the workspace now).
   {from, to, changes: [{path, change: added|modified|deleted|type|mode, kind, diff?}], stats} */
json_object *sb_diff(SbStore *store, const char *from, const char *to, bool with_text, char *err, size_t err_size);

/* Actions. begin checkpoints the workspace; end checkpoints it again and records the touched paths. */
int sb_action_begin(SbStore *store, const char *kind, const char *summary, const char *actor,
                    char action_id[SB_ID_MAX], char *err, size_t err_size);
int sb_action_end(SbStore *store, const char *action_id, int status, json_object *detail,
                  json_object **touched, char *err, size_t err_size);
/* Undo one action. report: {action, reverted: [...], conflicts: [...], safety_checkpoint}.
   Returns -1 with conflicts (nothing changed) unless force. */
int sb_action_revert(SbStore *store, const char *action_id, bool force, const char *actor,
                     json_object **report, char *err, size_t err_size);

/* Copy a host directory into the (empty) workspace and pin a base checkpoint. */
int sb_import(SbStore *store, const char *source, const char *actor, json_object **report,
              char *err, size_t err_size);
/* Diff against the base, with text diffs: what would leave the sandbox. */
json_object *sb_review(SbStore *store, char *err, size_t err_size);
/* paths: JSON array of relative paths, or NULL for all changes.
   apply writes them to the source (refuses paths the host changed since the base unless force);
   reject restores them in the workspace from the base. */
int sb_apply(SbStore *store, json_object *paths, bool force, const char *actor, json_object **report,
             char *err, size_t err_size);
int sb_reject(SbStore *store, json_object *paths, const char *actor, json_object **report,
              char *err, size_t err_size);

/* Policy check and audit only (no run): 0 allowed, -1 denied with the reason in err. */
int sb_policy_check_command(SbStore *store, const SbPolicy *policy, const char *const argv[],
                            const char *actor, char *err, size_t err_size);
/* Run argv in the workspace as an action. */
int sb_exec(SbStore *store, const SbPolicy *policy, const char *const argv[], const char *actor,
            SbExecResult *result, char *err, size_t err_size);
void sb_exec_result_free(SbExecResult *result);

/* Drop checkpoints beyond retention and unreferenced objects. {checkpoints_removed, objects_removed, bytes_freed} */
json_object *sb_gc(SbStore *store);
/* Bytes used by the store (objects, manifests, journal). */
int64_t sb_disk_usage(SbStore *store);

/* Unified text diff of two buffers (NULL when either looks binary or is too large). */
char *sb_text_diff(const char *a, size_t a_len, const char *b, size_t b_len,
                   const char *a_name, const char *b_name);

/* ---- isolation primitives (also used by the MCP launcher) ----
   A Landlock ruleset is built in the parent (it may allocate) and enforced
   in the child after fork with async-signal-safe calls only. */
enum {
    SB_ACCESS_TRAVERSE = 1,   /* list the directory (ancestors of granted paths get this) */
    SB_ACCESS_READ = 2,       /* read files (and list, for a directory) */
    SB_ACCESS_EXEC = 4,
    SB_ACCESS_WRITE = 8,      /* full access to the subtree */
};
typedef struct SbLandlock SbLandlock;
int sb_landlock_abi(void);                      /* 0: unavailable */
SbLandlock *sb_landlock_new(void);
/* System directories and files a program needs to start (read + exec), /dev/null writable. */
int sb_landlock_allow_system(SbLandlock *rules);
/* A missing path is skipped when optional, an error otherwise. */
int sb_landlock_allow(SbLandlock *rules, const char *path, unsigned access, bool optional);
/* Ruleset file descriptor (close it in the parent after fork), -1 with errno. Frees nothing. */
int sb_landlock_build(SbLandlock *rules);
void sb_landlock_free(SbLandlock *rules);
/* In the child (async-signal-safe): read access beneath a path, e.g. a /proc mounted after fork. */
int sb_landlock_add_read(int ruleset_fd, const char *path);
/* In the child: no_new_privs + restrict_self. */
int sb_landlock_enforce(int ruleset_fd);
/* In the child: deny dangerous syscalls (ptrace, mount, kexec, bpf, ...) and,
   with block_network, IP sockets and connect/bind/listen/accept. */
int sb_seccomp_apply(bool block_network);

#endif
