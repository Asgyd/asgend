/* Connector runtime (spec §10.4). See include/connector.h.
 *
 * Locking: `reg` guards the registry (Connectors, their registrations and the
 * current session of each Connector). It is never held while talking to a
 * Connector: callers snapshot what they need, take a session reference and
 * unlock. A session owns its write mutex and the table of host requests that
 * wait for answers.
 */
#include "connector.h"

#include "asgend_connector.h"
#include "builtin_connectors.h"
#include "connector_schemas.h"
#include "jsonschema.h"

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>


#define MAX_PANELS 64
#define MAX_HANDLERS 64
#define MAX_COMMANDS 64
#define MAX_STATUS 64
#define MAX_HOOKS 64
#define MAX_NODES 16
#define MAX_CAPABILITIES 128
#define MAX_ENTRIES 128
#define MAX_SOURCES 32
#define MAX_SINKS 32
#define MAX_PENDING 32
#define ID_LEN 64
#define LOCAL_LEN 49

/* ---------- permissions ---------- */

static const char *const PERMISSIONS[] = {
    "ui.panel", "ui.command", "ui.status", "ui.surface", "file.open_handler",
    "hooks.pre_classify", "hooks.post_classify", "hooks.pre_select", "hooks.post_select",
    "hooks.pre_dispatch", "hooks.post_agent", "hooks.on_error", "hooks.on_complete", "orchestrator.block",
    "node.provide", "capability.provide", "knowledge.provide", "skills.provide", "source.register", "sink.register",
    "task.submit", "task.read", "task.control", "events.subscribe", "files.read", "files.write", "sandbox.read", "sandbox.control",
    "plans.read", "plans.write", "system.read", "models.control", "config.read", "config.write", "mcp.control", "ui.client",
};
#define PERMISSION_COUNT (sizeof(PERMISSIONS) / sizeof(PERMISSIONS[0]))

static int permission_index(const char *name) {
    for (size_t i = 0; name && i < PERMISSION_COUNT; ++i) if (!strcmp(PERMISSIONS[i], name)) return (int)i;
    return -1;
}

static uint64_t permission_bit(const char *name) {
    int i = permission_index(name);
    return i < 0 ? 0 : (uint64_t)1 << i;
}

/* Daemon JSON-RPC methods and legacy ops a Connector may call, with the
   permission each needs. Anything missing is reserved to the owner. */
static const struct { const char *method; const char *op; const char *permission; } DAEMON_METHODS[] = {
    {"system.ping", "ping", ""}, {"system.methods", NULL, ""}, {"session.authenticate", NULL, ""},
    {"system.health", "health", "system.read"}, {"resources.list", "resources", "system.read"},
    {"models.list", "models", "system.read"}, {"mcp.status", "mcp_status", "system.read"},
    {"lsp.diagnostics", "lsp_diagnostics", "system.read"}, {"queue.dead_letters", "dead_letters", "system.read"},
    {"connector.list", "connector_list", "system.read"},
    {"task.submit", "submit", "task.submit"}, {"asgend.dispatch", "dispatch", "task.submit"}, {"task.retry", "retry_task", "task.submit"},
    {"task.status", "status", "task.read"}, {"task.list", "list_tasks", "task.read"}, {"task.events", "events", "task.read"},
    {"artifacts.list", "artifact_list", "task.read"},
    {"task.answer", "answer", "task.control"}, {"task.cancel", "cancel", "task.control"},
    {"events.subscribe", NULL, "events.subscribe"}, {"events.unsubscribe", NULL, ""},
    {"workspace.list", "workspace_list", "files.read"}, {"workspace.read", "workspace_read", "files.read"},
    {"workspace.read_chunk", "workspace_read_chunk", "files.read"}, {"workspace.read_bytes", "workspace_read_bytes", "files.read"},
    {"workspace.write", "workspace_write", "files.write"},
    {"sandbox.status", "sandbox_status", "sandbox.read"}, {"checkpoint.list", "checkpoint_list", "sandbox.read"},
    {"checkpoint.diff", "checkpoint_diff", "sandbox.read"}, {"changes.review", "changes_review", "sandbox.read"},
    {"checkpoint.create", "checkpoint_create", "sandbox.control"}, {"checkpoint.rollback", "checkpoint_rollback", "sandbox.control"},
    {"action.revert", "action_revert", "sandbox.control"}, {"sandbox.exec", "sandbox_exec", "sandbox.control"},
    {"changes.import", "changes_import", "sandbox.control"}, {"changes.apply", "changes_apply", "sandbox.control"},
    {"changes.reject", "changes_reject", "sandbox.control"},
    {"plan.list", "plan_list", "plans.read"}, {"plan.wait", "plan_wait", "plans.read"},
    {"plan.add", "plan_add", "plans.write"}, {"plan.update", "plan_update", "plans.write"}, {"plan.delete", "plan_delete", "plans.write"},
    {"model.enable", "model_enable", "models.control"}, {"model.disable", "model_disable", "models.control"},
    {"model.start", "model_start", "models.control"}, {"model.stop", "model_stop", "models.control"},
    {"config.get", "config_get", "config.read"},
    {"config.save", "config_save", "config.write"}, {"config.update_settings", "config_update_settings", "config.write"},
    {"mcp.authorize", "mcp_authorize", "mcp.control"}, {"mcp.elicitations", "mcp_elicitations", "mcp.control"},
    {"mcp.elicitation.respond", "mcp_elicitation_respond", "mcp.control"},
    {"ui.panels.list", "ui_panels", "ui.client"}, {"ui.commands.list", "ui_commands", "ui.client"},
    {"ui.status.list", "ui_status_items", "ui.client"}, {"ui.file.open", "ui_file_open", "ui.client"},
    {"ui.command.execute", "ui_command_execute", "ui.client"}, {"ui.surface.get", "ui_surface", "ui.client"},
};
#define DAEMON_METHOD_COUNT (sizeof(DAEMON_METHODS) / sizeof(DAEMON_METHODS[0]))

const char *connector_permission_for_method(const char *method) {
    for (size_t i = 0; method && i < DAEMON_METHOD_COUNT; ++i)
        if (!strcmp(DAEMON_METHODS[i].method, method)) return DAEMON_METHODS[i].permission;
    return NULL;
}

static const char *permission_for_op(const char *op) {
    for (size_t i = 0; op && i < DAEMON_METHOD_COUNT; ++i)
        if (DAEMON_METHODS[i].op && !strcmp(DAEMON_METHODS[i].op, op)) return DAEMON_METHODS[i].permission;
    return NULL;
}

/* ---------- registry ---------- */

typedef enum { ST_INVALID, ST_DISABLED, ST_PENDING, ST_STOPPED, ST_STARTING, ST_RUNNING, ST_CRASHED, ST_FAILED } State;
static const char *const STATE_NAMES[] = {"invalid", "disabled", "pending_approval", "stopped", "starting", "running", "crashed", "failed"};

typedef enum { TR_PROCESS, TR_EXTERNAL, TR_LIBRARY } Transport;

typedef struct {
    bool used;
    char id[ID_LEN];
    char dir[AO_MAX_PATH];
    char manifest_path[AO_MAX_PATH];
    json_object *manifest;          /* NULL when invalid */
    json_object *errors;            /* validation errors of an invalid manifest */
    char fingerprint[65];           /* sha256 of the security-relevant manifest fields */
    Transport transport;
    bool builtin;
    bool disabled;
    bool approved;
    uint64_t requested, granted;
    State state;
    char state_reason[160];         /* why the last state change happened */
    char last_error[256];           /* last crash or failure */
    int restarts, max_restarts;
    time_t next_start_at;
    int hook_timeout_cap_ms;
    pid_t pid;
    pthread_t thread;
    bool thread_started;
    int ping_failures;
    time_t last_ping;
    ConnectorSession *session;      /* live session, NULL when not connected */
    /* library transport */
    void *library;
    AsgendConnector plugin;
    bool plugin_loaded;
} Connector;

typedef struct { bool used; int owner; char id[LOCAL_LEN]; char title[64]; char kind[8]; char *url, *html, *text; char badge[20]; char icon[36]; int order; } Panel;
typedef struct { bool used; int owner; char id[LOCAL_LEN]; char panel[LOCAL_LEN]; json_object *extensions, *mime_types; } Handler;
typedef struct { bool used; int owner; char command[40]; char description[204]; char args_hint[84]; } Command;
typedef struct { bool used; int owner; char id[LOCAL_LEN]; char text[84]; char tone[12]; } StatusItem;
typedef struct { bool used; int owner; char hook[16]; int priority; int timeout_ms; } Hook;
typedef struct { bool used; int owner; char id[LOCAL_LEN]; json_object *models; } Node;
typedef struct { bool used; int owner; char name[LOCAL_LEN]; char function[AO_MAX_ID]; char *description; json_object *schema; } Capability;
typedef struct { bool used; int owner; CatalogKind kind; char name[LOCAL_LEN]; char title[152]; char description[392]; char *content; } Entry;
typedef struct { bool used; int owner; char id[LOCAL_LEN]; char description[204]; } Source;
typedef struct { bool used; int owner; char id[LOCAL_LEN]; json_object *sources, *statuses; } Sink;

static struct {
    pthread_mutex_t mutex;
    bool initialized;
    Runtime *rt;
    json_object *manifest_schema, *protocol;
    Connector connectors[AO_MAX_CONNECTORS];
    Panel panels[MAX_PANELS];
    Handler handlers[MAX_HANDLERS];
    Command commands[MAX_COMMANDS];
    StatusItem status[MAX_STATUS];
    Hook hooks[MAX_HOOKS];
    Node nodes[MAX_NODES];
    Capability capabilities[MAX_CAPABILITIES];
    Entry entries[MAX_ENTRIES];
    Source sources[MAX_SOURCES];
    Sink sinks[MAX_SINKS];
    pthread_t supervisor;
    bool supervisor_started;
    volatile bool stopping;
    pthread_mutex_t audit_mutex;
} reg = {.mutex = PTHREAD_MUTEX_INITIALIZER, .audit_mutex = PTHREAD_MUTEX_INITIALIZER};

/* ---------- sessions ---------- */

typedef struct {
    bool used;
    char id[24];
    bool done;
    json_object *response;
} Pending;

struct ConnectorSession {
    Runtime *rt;
    int fd;                     /* -1 for library sessions */
    int connector;              /* index in reg.connectors, -1 before hello */
    int bound;                  /* process/library: the only Connector this session may be */
    bool hello_done;
    char session_id[40];
    pthread_mutex_t write_mutex;
    pthread_mutex_t pending_mutex;
    pthread_cond_t pending_cond;
    Pending pending[MAX_PENDING];
    unsigned long long next_request;
    bool closed;
    int refs;                   /* guarded by pending_mutex */
};

static void session_ref(ConnectorSession *s) {
    pthread_mutex_lock(&s->pending_mutex);
    ++s->refs;
    pthread_mutex_unlock(&s->pending_mutex);
}

static void session_unref(ConnectorSession *s) {
    pthread_mutex_lock(&s->pending_mutex);
    int left = --s->refs;
    pthread_mutex_unlock(&s->pending_mutex);
    if (left > 0) return;
    for (size_t i = 0; i < MAX_PENDING; ++i) json_object_put(s->pending[i].response);
    pthread_mutex_destroy(&s->write_mutex);
    pthread_mutex_destroy(&s->pending_mutex);
    pthread_cond_destroy(&s->pending_cond);
    free(s);
}

/* ---------- helpers ---------- */

static json_object *jstr(const char *s) { return json_object_new_string(s ? s : ""); }

static const char *get_str(json_object *o, const char *key) {
    json_object *v = NULL;
    return o && json_object_object_get_ex(o, key, &v) && json_object_is_type(v, json_type_string) ? json_object_get_string(v) : NULL;
}

/* json-c asserts on non-arrays; absent optional arrays count as empty. */
static size_t alen(json_object *array) {
    return json_object_is_type(array, json_type_array) ? json_object_array_length(array) : 0;
}

/* get_str for format arguments: never NULL. */
static const char *gs(json_object *o, const char *key) {
    const char *v = get_str(o, key);
    return v ? v : "";
}

static void set_error(char *dst, size_t cap, const char *message) {
    if (dst && cap) (void)snprintf(dst, cap, "%s", message);
}

static char *dup_or_null(const char *s) { return s ? string_duplicate(s) : NULL; }

static void sha256_hex(const void *data, size_t length, char out[65]) {
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int n = 0;
    (void)EVP_Digest(data, length, digest, &n, EVP_sha256(), NULL);
    for (unsigned int i = 0; i < n && i < 32; ++i) (void)snprintf(out + i * 2, 3, "%02x", digest[i]);
    out[64] = '\0';
}

static int sha256_file(const char *path, char out[65]) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    unsigned char buffer[65536], digest[EVP_MAX_MD_SIZE];
    unsigned int n = 0;
    size_t got;
    int rc = ctx && EVP_DigestInit_ex(ctx, EVP_sha256(), NULL) == 1 ? 0 : -1;
    while (rc == 0 && (got = fread(buffer, 1, sizeof(buffer), f)) > 0) if (EVP_DigestUpdate(ctx, buffer, got) != 1) rc = -1;
    if (rc == 0 && EVP_DigestFinal_ex(ctx, digest, &n) == 1)
        for (unsigned int i = 0; i < n && i < 32; ++i) (void)snprintf(out + i * 2, 3, "%02x", digest[i]);
    else rc = -1;
    out[64] = '\0';
    EVP_MD_CTX_free(ctx);
    fclose(f);
    return rc;
}

static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000L;
}

static bool connector_disabled_in_config(Runtime *rt, const char *id) {
    for (size_t i = 0; i < rt->config.connectors_disabled_count; ++i)
        if (!strcmp(rt->config.connectors_disabled[i], id)) return true;
    return false;
}

static int find_connector_locked(const char *id) {
    for (int i = 0; id && i < AO_MAX_CONNECTORS; ++i)
        if (reg.connectors[i].used && !strcmp(reg.connectors[i].id, id)) return i;
    return -1;
}

/* ---------- audit and events ---------- */

static void audit(const char *connector, const char *kind, const char *what, const char *outcome) {
    Runtime *rt = reg.rt;
    if (!rt) return;
    char path[AO_MAX_PATH];
    if (snprintf(path, sizeof(path), "%s/connectors/audit.jsonl", rt->config.asgend_home) >= (int)sizeof(path)) return;
    json_object *row = json_object_new_object();
    char stamp[32];
    time_t t = time(NULL);
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(stamp, sizeof(stamp), "%Y-%m-%dT%H:%M:%SZ", &tm);
    json_object_object_add(row, "ts", jstr(stamp));
    json_object_object_add(row, "connector", jstr(connector));
    json_object_object_add(row, "kind", jstr(kind));
    json_object_object_add(row, "what", jstr(what));
    json_object_object_add(row, "outcome", jstr(outcome));
    const char *line = json_object_to_json_string_ext(row, JSON_C_TO_STRING_PLAIN);
    pthread_mutex_lock(&reg.audit_mutex);
    struct stat st;
    if (stat(path, &st) == 0 && st.st_size > 10L * 1024 * 1024) {
        char rotated[AO_MAX_PATH + 4];
        (void)snprintf(rotated, sizeof(rotated), "%s.1", path);
        (void)rename(path, rotated);
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd >= 0) {
        size_t n = strlen(line);
        if (write(fd, line, n) != (ssize_t)n || write(fd, "\n", 1) != 1) { /* audit is best effort */ }
        close(fd);
    }
    pthread_mutex_unlock(&reg.audit_mutex);
    json_object_put(row);
}

static void system_event(const char *type, const char *message, json_object *payload) {
    if (reg.rt) (void)db_append_task_event(reg.rt, CONNECTOR_SYSTEM_TASK, type, "connector", message, payload);
    json_object_put(payload);
}

/* Caller holds reg.mutex. */
static void set_state_locked(int index, State state, const char *reason) {
    Connector *c = &reg.connectors[index];
    if (c->state == state && !reason) return;
    c->state = state;
    (void)snprintf(c->state_reason, sizeof(c->state_reason), "%s", reason ? reason : "");
    if (reason && (state == ST_CRASHED || state == ST_FAILED)) (void)snprintf(c->last_error, sizeof(c->last_error), "%s", reason);
    json_object *payload = json_object_new_object();
    json_object_object_add(payload, "connector", jstr(c->id));
    json_object_object_add(payload, "state", jstr(STATE_NAMES[state]));
    if (reason) json_object_object_add(payload, "reason", jstr(reason));
    char message[160];
    (void)snprintf(message, sizeof(message), "Connector %s: %s", c->id, STATE_NAMES[state]);
    system_event("connector.state", message, payload);
    audit(c->id, "lifecycle", STATE_NAMES[state], reason ? reason : "");
}

/* ---------- approvals ---------- */

static int approvals_path(char *out, size_t cap) {
    return snprintf(out, cap, "%s/connectors/approvals.json", reg.rt->config.asgend_home) < (int)cap ? 0 : -1;
}

static json_object *approvals_load(void) {
    char path[AO_MAX_PATH];
    json_object *doc = approvals_path(path, sizeof(path)) == 0 ? json_object_from_file(path) : NULL;
    if (!json_object_is_type(doc, json_type_object)) { json_object_put(doc); doc = json_object_new_object(); }
    return doc;
}

static int approvals_save(json_object *doc) {
    char path[AO_MAX_PATH], tmp[AO_MAX_PATH + 8];
    if (approvals_path(path, sizeof(path)) != 0 || snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp)) return -1;
    const char *text = json_object_to_json_string_ext(doc, JSON_C_TO_STRING_PRETTY);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return -1;
    size_t n = strlen(text);
    bool ok = write(fd, text, n) == (ssize_t)n && fsync(fd) == 0;
    ok = close(fd) == 0 && ok;
    if (!ok || rename(tmp, path) != 0) { (void)unlink(tmp); return -1; }
    return 0;
}

/* Fingerprint: what the user approves. A new version with the same transport,
   permissions and integrity keeps its approval. */
static void manifest_fingerprint(json_object *manifest, char out[65]) {
    json_object *core = json_object_new_object();
    const char *keys[] = {"id", "transport", "permissions", "integrity"};
    for (size_t i = 0; i < 4; ++i) {
        json_object *v = json_object_object_get(manifest, keys[i]);
        if (v) json_object_object_add(core, keys[i], json_object_get(v));
    }
    const char *text = json_object_to_json_string_ext(core, JSON_C_TO_STRING_PLAIN | JSON_C_TO_STRING_NOSLASHESCAPE);
    sha256_hex(text, strlen(text), out);
    json_object_put(core);
}

/* Caller holds reg.mutex. */
static void apply_approval_locked(Connector *c, json_object *approvals) {
    c->approved = c->builtin;
    json_object *entry = approvals ? json_object_object_get(approvals, c->id) : NULL;
    const char *fp = get_str(entry, "fingerprint");
    if (!c->builtin && fp && !strcmp(fp, c->fingerprint)) c->approved = true;
    c->granted = c->approved ? c->requested : 0;
}

/* ---------- manifests ---------- */

static json_object *read_manifest(const char *dir, char *path_out, size_t cap, char *err, size_t err_size) {
    (void)snprintf(path_out, cap, "%.900s/connector.json", dir);
    struct stat st;
    if (stat(path_out, &st) == 0) {
        json_object *doc = json_object_from_file(path_out);
        if (!doc) set_error(err, err_size, "connector.json is not valid JSON");
        return doc;
    }
    (void)snprintf(path_out, cap, "%.900s/connector.toml", dir);
    FILE *f = fopen(path_out, "rb");
    if (!f) { set_error(err, err_size, "no connector.json or connector.toml"); return NULL; }
    char *text = calloc(1, 262145);
    size_t n = text ? fread(text, 1, 262144, f) : 0;
    fclose(f);
    json_object *doc = text ? toml_parse(text, n, err, err_size) : NULL;
    free(text);
    return doc;
}

static json_object *errors_json(const SchemaErrors *errors) {
    json_object *array = json_object_new_array();
    for (size_t i = 0; i < errors->count; ++i) {
        json_object *e = json_object_new_object();
        json_object_object_add(e, "path", jstr(errors->items[i].path[0] ? errors->items[i].path : "/"));
        json_object_object_add(e, "message", jstr(errors->items[i].message));
        if (errors->items[i].hint[0]) json_object_object_add(e, "hint", jstr(errors->items[i].hint));
        json_object_array_add(array, e);
    }
    return array;
}

/* Caller holds reg.mutex. Adds or refreshes one Connector from its manifest. */
static void register_manifest_locked(json_object *manifest, const char *dir, const char *manifest_path, bool builtin,
                                     json_object *approvals) {
    SchemaErrors errors = {0};
    const char *id = get_str(manifest, "id");
    bool valid = schema_validate(NULL, reg.manifest_schema, manifest, &errors) == 0;
    char fallback[ID_LEN];
    if (!id || strlen(id) >= ID_LEN) {
        const char *base = strrchr(dir, '/');
        (void)snprintf(fallback, sizeof(fallback), "invalid:%.50s", base ? base + 1 : dir);
        id = fallback;
    }
    int index = find_connector_locked(id);
    if (index < 0) for (int i = 0; i < AO_MAX_CONNECTORS && index < 0; ++i) if (!reg.connectors[i].used) index = i;
    if (index < 0) { schema_errors_free(&errors); json_object_put(manifest); return; }
    Connector *c = &reg.connectors[index];
    if (c->used && c->builtin != builtin) {
        /* A file Connector cannot shadow a built-in one (or the reverse). */
        fprintf(stderr, "Connector %s: duplicate id in %s ignored\n", id, dir);
        schema_errors_free(&errors);
        json_object_put(manifest);
        return;
    }
    bool fresh = !c->used;
    if (fresh) { memset(c, 0, sizeof(*c)); c->pid = -1; }
    json_object_put(c->manifest);
    json_object_put(c->errors);
    c->used = true;
    c->builtin = builtin;
    (void)snprintf(c->id, sizeof(c->id), "%s", id);
    (void)snprintf(c->dir, sizeof(c->dir), "%s", dir);
    (void)snprintf(c->manifest_path, sizeof(c->manifest_path), "%s", manifest_path);
    c->manifest = valid ? manifest : NULL;
    c->errors = valid ? NULL : errors_json(&errors);
    if (!valid) json_object_put(manifest);
    schema_errors_free(&errors);
    c->disabled = connector_disabled_in_config(reg.rt, c->id);
    if (!valid) { c->state = ST_INVALID; c->approved = false; c->granted = 0; return; }
    const char *type = get_str(json_object_object_get(c->manifest, "transport"), "type");
    c->transport = !strcmp(type, "process") ? TR_PROCESS : !strcmp(type, "library") ? TR_LIBRARY : TR_EXTERNAL;
    c->requested = 0;
    json_object *perms = json_object_object_get(c->manifest, "permissions");
    for (size_t i = 0; i < alen(perms); ++i)
        c->requested |= permission_bit(json_object_get_string(json_object_array_get_idx(perms, i)));
    manifest_fingerprint(c->manifest, c->fingerprint);
    json_object *limits = json_object_object_get(c->manifest, "limits");
    json_object *v = NULL;
    c->max_restarts = json_object_object_get_ex(limits, "max_restarts", &v) ? json_object_get_int(v) : 5;
    c->hook_timeout_cap_ms = json_object_object_get_ex(limits, "hook_timeout_ms", &v) ? json_object_get_int(v) : 0;
    apply_approval_locked(c, approvals);
    if (c->state == ST_INVALID || fresh || (c->state != ST_RUNNING && c->state != ST_STARTING))
        c->state = c->disabled ? ST_DISABLED : !c->approved ? ST_PENDING : ST_STOPPED;
}

static void discover_locked(void) {
    Runtime *rt = reg.rt;
    json_object *approvals = approvals_load();
    for (size_t i = 0; EMBEDDED_CONNECTORS[i].path; ++i) {
        char why[256] = "";
        json_object *manifest = json_tokener_parse(EMBEDDED_CONNECTORS[i].data);
        if (manifest) register_manifest_locked(manifest, "(built-in)", EMBEDDED_CONNECTORS[i].path, true, approvals);
        else fprintf(stderr, "built-in Connector %s: invalid manifest %s\n", EMBEDDED_CONNECTORS[i].path, why);
    }
    for (size_t d = 0; d < rt->config.connector_dir_count; ++d) {
        DIR *dir = opendir(rt->config.connector_dirs[d]);
        if (!dir) continue;
        struct dirent *ent;
        while ((ent = readdir(dir)) != NULL) {
            if (ent->d_name[0] == '.') continue;
            char sub[AO_MAX_PATH], manifest_path[AO_MAX_PATH], err[256] = "";
            if (snprintf(sub, sizeof(sub), "%s/%s", rt->config.connector_dirs[d], ent->d_name) >= (int)sizeof(sub)) continue;
            struct stat st;
            if (stat(sub, &st) != 0 || !S_ISDIR(st.st_mode)) continue;
            json_object *manifest = read_manifest(sub, manifest_path, sizeof(manifest_path), err, sizeof(err));
            if (!manifest) {
                if (strstr(err, "no connector.json")) continue;
                manifest = json_object_new_object();   /* records the error under the directory name */
                json_object_object_add(manifest, "_error", jstr(err));
            }
            register_manifest_locked(manifest, sub, manifest_path, false, approvals);
        }
        closedir(dir);
    }
    json_object_put(approvals);
}

/* ---------- registrations ---------- */

static void free_panel(Panel *p) { free(p->url); free(p->html); free(p->text); memset(p, 0, sizeof(*p)); }

/* Caller holds reg.mutex: forget everything a Connector registered. */
static void unregister_all_locked(int owner) {
    Runtime *rt = reg.rt;
    for (size_t i = 0; i < MAX_PANELS; ++i) if (reg.panels[i].used && reg.panels[i].owner == owner) {
        char gid[ID_LEN + LOCAL_LEN + 2];
        (void)snprintf(gid, sizeof(gid), "%s/%s", reg.connectors[owner].id, reg.panels[i].id);
        json_object *payload = json_object_new_object();
        json_object_object_add(payload, "panel_id", jstr(gid));
        system_event("connector.panel_removed", "A Connector tab was removed.", payload);
        free_panel(&reg.panels[i]);
    }
    for (size_t i = 0; i < MAX_HANDLERS; ++i) if (reg.handlers[i].used && reg.handlers[i].owner == owner) {
        json_object_put(reg.handlers[i].extensions); json_object_put(reg.handlers[i].mime_types); memset(&reg.handlers[i], 0, sizeof(Handler));
    }
    for (size_t i = 0; i < MAX_COMMANDS; ++i) if (reg.commands[i].used && reg.commands[i].owner == owner) memset(&reg.commands[i], 0, sizeof(Command));
    for (size_t i = 0; i < MAX_STATUS; ++i) if (reg.status[i].used && reg.status[i].owner == owner) memset(&reg.status[i], 0, sizeof(StatusItem));
    for (size_t i = 0; i < MAX_HOOKS; ++i) if (reg.hooks[i].used && reg.hooks[i].owner == owner) memset(&reg.hooks[i], 0, sizeof(Hook));
    for (size_t i = 0; i < MAX_NODES; ++i) if (reg.nodes[i].used && reg.nodes[i].owner == owner) {
        char node_id[AO_MAX_ID];
        (void)snprintf(node_id, sizeof(node_id), "connector:%s/%s", reg.connectors[owner].id, reg.nodes[i].id);
        models_disable_node(rt, node_id);
        json_object_put(reg.nodes[i].models);
        memset(&reg.nodes[i], 0, sizeof(Node));
    }
    for (size_t i = 0; i < MAX_CAPABILITIES; ++i) if (reg.capabilities[i].used && reg.capabilities[i].owner == owner) {
        free(reg.capabilities[i].description); json_object_put(reg.capabilities[i].schema); memset(&reg.capabilities[i], 0, sizeof(Capability));
    }
    for (size_t i = 0; i < MAX_ENTRIES; ++i) if (reg.entries[i].used && reg.entries[i].owner == owner) {
        free(reg.entries[i].content); memset(&reg.entries[i], 0, sizeof(Entry));
    }
    for (size_t i = 0; i < MAX_SOURCES; ++i) if (reg.sources[i].used && reg.sources[i].owner == owner) memset(&reg.sources[i], 0, sizeof(Source));
    for (size_t i = 0; i < MAX_SINKS; ++i) if (reg.sinks[i].used && reg.sinks[i].owner == owner) {
        json_object_put(reg.sinks[i].sources); json_object_put(reg.sinks[i].statuses); memset(&reg.sinks[i], 0, sizeof(Sink));
    }
}

/* ---------- JSON-RPC plumbing ---------- */

static json_object *rpc_result(json_object *id, json_object *result) {
    json_object *response = json_object_new_object();
    json_object_object_add(response, "jsonrpc", jstr("2.0"));
    json_object_object_add(response, "id", id ? json_object_get(id) : NULL);
    json_object_object_add(response, "result", result ? result : json_object_new_object());
    return response;
}

static json_object *rpc_fail(json_object *id, int code, const char *message, json_object *data) {
    json_object *response = json_object_new_object(), *error = json_object_new_object();
    json_object_object_add(response, "jsonrpc", jstr("2.0"));
    json_object_object_add(response, "id", id ? json_object_get(id) : NULL);
    json_object_object_add(error, "code", json_object_new_int(code));
    json_object_object_add(error, "message", jstr(message));
    if (data) json_object_object_add(error, "data", data);
    json_object_object_add(response, "error", error);
    return response;
}

/* -32602 with the schema errors as data. */
static json_object *invalid_params(json_object *id, const SchemaErrors *errors) {
    char message[512];
    (void)snprintf(message, sizeof(message), "invalid params: %.200s: %.250s", errors->items[0].path[0] ? errors->items[0].path : "(params)",
                   errors->items[0].message);
    json_object *data = json_object_new_object();
    json_object_object_add(data, "errors", errors_json(errors));
    return rpc_fail(id, -32602, message, data);
}

static json_object *method_spec(const char *method) {
    json_object *methods = json_object_object_get(reg.protocol, "methods");
    return methods ? json_object_object_get(methods, method) : NULL;
}

/* Validate against protocol.json; returns an error response or NULL. */
static json_object *check_params(json_object *id, const char *method, json_object *params) {
    json_object *schema = json_object_object_get(method_spec(method), "params");
    if (!schema) return NULL;
    SchemaErrors errors = {0};
    json_object *response = NULL;
    if (schema_validate(reg.protocol, schema, params, &errors)) response = invalid_params(id, &errors);
    schema_errors_free(&errors);
    return response;
}

int connector_session_send(ConnectorSession *s, json_object *message) {
    if (!s || s->fd < 0) return -1;
    const char *text = json_object_to_json_string_ext(message, JSON_C_TO_STRING_PLAIN);
    size_t n = strlen(text);
    char *line = malloc(n + 2);
    if (!line) return -1;
    memcpy(line, text, n);
    line[n] = '\n';
    int rc = 0;
    pthread_mutex_lock(&s->write_mutex);
    for (size_t sent = 0; sent < n + 1;) {
        ssize_t w = send(s->fd, line + sent, n + 1 - sent, MSG_NOSIGNAL);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) { rc = -1; break; }
        sent += (size_t)w;
    }
    pthread_mutex_unlock(&s->write_mutex);
    free(line);
    return rc;
}

void connector_session_deliver(ConnectorSession *s, json_object *message) {
    const char *id = get_str(message, "id");
    if (!s || !id) return;
    pthread_mutex_lock(&s->pending_mutex);
    for (size_t i = 0; i < MAX_PENDING; ++i) {
        if (s->pending[i].used && !s->pending[i].done && !strcmp(s->pending[i].id, id)) {
            s->pending[i].response = json_object_get(message);
            s->pending[i].done = true;
            pthread_cond_broadcast(&s->pending_cond);
            break;
        }
    }
    pthread_mutex_unlock(&s->pending_mutex);
}

/* Library Connector: one call at a time per plugin. */
static pthread_mutex_t plugin_mutex = PTHREAD_MUTEX_INITIALIZER;

/* Host -> Connector request. Returns the result (caller owns) or NULL with err. */
static json_object *session_request(ConnectorSession *s, const char *method, json_object *params, int timeout_ms,
                                    char *err, size_t err_size) {
    json_object *message = json_object_new_object();
    char id[24];
    pthread_mutex_lock(&s->pending_mutex);
    (void)snprintf(id, sizeof(id), "asgend-%llu", ++s->next_request);
    size_t slot = MAX_PENDING;
    for (size_t i = 0; i < MAX_PENDING && slot == MAX_PENDING; ++i) if (!s->pending[i].used) slot = i;
    if (slot < MAX_PENDING) {
        s->pending[slot] = (Pending){.used = true};
        (void)snprintf(s->pending[slot].id, sizeof(s->pending[slot].id), "%s", id);
    }
    bool closed = s->closed;
    pthread_mutex_unlock(&s->pending_mutex);
    json_object_object_add(message, "jsonrpc", jstr("2.0"));
    json_object_object_add(message, "id", jstr(id));
    json_object_object_add(message, "method", jstr(method));
    json_object_object_add(message, "params", params ? json_object_get(params) : json_object_new_object());
    if (slot == MAX_PENDING || closed) {
        json_object_put(message);
        set_error(err, err_size, closed ? "the Connector disconnected" : "too many requests in flight to the Connector");
        return NULL;
    }
    json_object *response = NULL;
    if (s->fd < 0) {
        /* Library: call the plugin directly. */
        Connector *c = s->connector >= 0 ? &reg.connectors[s->connector] : NULL;
        if (c && c->plugin_loaded && c->plugin.handle) {
            pthread_mutex_lock(&plugin_mutex);
            char *answer = c->plugin.handle(c->plugin.ctx, json_object_to_json_string_ext(message, JSON_C_TO_STRING_PLAIN));
            pthread_mutex_unlock(&plugin_mutex);
            if (answer) {
                response = json_tokener_parse(answer);
                if (c->plugin.free_string) c->plugin.free_string(c->plugin.ctx, answer);
            }
        }
        pthread_mutex_lock(&s->pending_mutex);
        s->pending[slot].used = false;
        pthread_mutex_unlock(&s->pending_mutex);
        if (!response) set_error(err, err_size, "the library Connector gave no answer");
    } else {
        if (connector_session_send(s, message) != 0) {
            pthread_mutex_lock(&s->pending_mutex);
            s->pending[slot].used = false;
            pthread_mutex_unlock(&s->pending_mutex);
            json_object_put(message);
            set_error(err, err_size, "cannot write to the Connector");
            return NULL;
        }
        struct timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_sec += timeout_ms / 1000;
        deadline.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
        if (deadline.tv_nsec >= 1000000000L) { deadline.tv_sec++; deadline.tv_nsec -= 1000000000L; }
        pthread_mutex_lock(&s->pending_mutex);
        int rc = 0;
        while (!s->pending[slot].done && !s->closed && rc != ETIMEDOUT)
            rc = pthread_cond_timedwait(&s->pending_cond, &s->pending_mutex, &deadline);
        response = s->pending[slot].response;
        s->pending[slot] = (Pending){0};
        bool was_closed = s->closed;
        pthread_mutex_unlock(&s->pending_mutex);
        if (!response) {
            if (err && err_size) (void)snprintf(err, err_size, was_closed ? "the Connector disconnected" : "no answer within %d ms", timeout_ms);
        }
    }
    json_object_put(message);
    if (!response) return NULL;
    json_object *error = json_object_object_get(response, "error");
    json_object *result = json_object_object_get(response, "result");
    json_object *out = NULL;
    if (error) {
        if (err && err_size) (void)snprintf(err, err_size, "Connector error: %.200s", get_str(error, "message") ? get_str(error, "message") : "unknown");
    } else if (!result) {
        set_error(err, err_size, "the Connector's answer has no result");
    } else {
        /* The answer must match the protocol. */
        json_object *schema = json_object_object_get(method_spec(method), "result");
        SchemaErrors errors = {0};
        if (schema && schema_validate(reg.protocol, schema, result, &errors)) {
            if (err && err_size) (void)snprintf(err, err_size, "invalid answer to %s: %s: %s", method,
                                                errors.items[0].path[0] ? errors.items[0].path : "(result)", errors.items[0].message);
        } else out = json_object_get(result);
        schema_errors_free(&errors);
    }
    json_object_put(response);
    return out;
}

/* Reference to the live session of a Connector (caller unrefs). */
static ConnectorSession *session_of(int index) {
    pthread_mutex_lock(&reg.mutex);
    ConnectorSession *s = index >= 0 ? reg.connectors[index].session : NULL;
    if (s) session_ref(s);
    pthread_mutex_unlock(&reg.mutex);
    return s;
}

/* ---------- session lifecycle ---------- */

ConnectorSession *connector_session_open(Runtime *rt, int fd, const char *bound_id) {
    ConnectorSession *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->rt = rt;
    s->fd = fd;
    s->connector = -1;
    s->bound = -1;
    s->refs = 1;
    pthread_mutex_init(&s->write_mutex, NULL);
    pthread_mutex_init(&s->pending_mutex, NULL);
    pthread_cond_init(&s->pending_cond, NULL);
    if (bound_id) {
        pthread_mutex_lock(&reg.mutex);
        s->bound = find_connector_locked(bound_id);
        pthread_mutex_unlock(&reg.mutex);
    }
    unsigned char random_bytes[12];
    if (RAND_bytes(random_bytes, sizeof(random_bytes)) == 1)
        for (size_t i = 0; i < sizeof(random_bytes); ++i) (void)snprintf(s->session_id + i * 2, 3, "%02x", random_bytes[i]);
    return s;
}

bool connector_session_bound(const ConnectorSession *s) { return s && s->hello_done; }

void connector_session_close(ConnectorSession *s) {
    if (!s) return;
    pthread_mutex_lock(&s->pending_mutex);
    s->closed = true;
    pthread_cond_broadcast(&s->pending_cond);
    pthread_mutex_unlock(&s->pending_mutex);
    pthread_mutex_lock(&reg.mutex);
    if (s->connector >= 0 && reg.connectors[s->connector].session == s) {
        Connector *c = &reg.connectors[s->connector];
        c->session = NULL;
        unregister_all_locked(s->connector);
        if (c->transport != TR_PROCESS && c->state == ST_RUNNING) set_state_locked(s->connector, ST_STOPPED, "disconnected");
        audit(c->id, "lifecycle", "disconnected", "");
    }
    pthread_mutex_unlock(&reg.mutex);
    session_unref(s);
}

/* ---------- token check ---------- */

static bool token_matches(const char *given, const char *expected) {
    if (!given || !expected) return false;
    size_t a = strlen(given), b = strlen(expected);
    unsigned char diff = (unsigned char)(a != b);
    for (size_t i = 0; i < a && i < b; ++i) diff |= (unsigned char)(given[i] ^ expected[i]);
    return diff == 0;
}

static bool connector_token_valid(const char *id, const char *token) {
    if (!token || !*token) return false;
    json_object *approvals = approvals_load();
    const char *stored = get_str(json_object_object_get(approvals, id), "token_sha256");
    char hash[65];
    sha256_hex(token, strlen(token), hash);
    bool ok = stored && token_matches(hash, stored);
    json_object_put(approvals);
    return ok;
}

/* ---------- connector methods ---------- */

static bool has_permission_locked(int index, const char *permission) {
    return index >= 0 && (reg.connectors[index].granted & permission_bit(permission)) != 0;
}

static json_object *denied(json_object *id, const char *permission) {
    char message[160];
    (void)snprintf(message, sizeof(message), "permission denied: this needs \"%s\"", permission);
    json_object *data = json_object_new_object();
    json_object_object_add(data, "permission", jstr(permission));
    return rpc_fail(id, CONNECTOR_ERR_PERMISSION, message, data);
}

static json_object *hello(ConnectorSession *s, json_object *id, json_object *params, bool owner) {
    const char *cid = get_str(params, "id"), *sdk = get_str(params, "sdk_version"), *token = get_str(params, "token");
    if (atoi(sdk) != 1) return rpc_fail(id, CONNECTOR_ERR_SDK_VERSION, "this host speaks Connector SDK 1.x", NULL);
    pthread_mutex_lock(&reg.mutex);
    int index = find_connector_locked(cid);
    json_object *response = NULL;
    Connector *c = index >= 0 ? &reg.connectors[index] : NULL;
    if (s->hello_done) response = rpc_fail(id, CONNECTOR_ERR_CONFLICT, "connector.hello was already called on this connection", NULL);
    else if (!c) response = rpc_fail(id, CONNECTOR_ERR_UNKNOWN, "no Connector with this id is installed", NULL);
    else if (s->bound >= 0 && s->bound != index) response = rpc_fail(id, CONNECTOR_ERR_UNAUTHORIZED, "this connection belongs to another Connector", NULL);
    else if (c->state == ST_INVALID) response = rpc_fail(id, CONNECTOR_ERR_UNKNOWN, "the Connector's manifest is invalid; run asgend-connector check", NULL);
    else if (c->disabled) response = rpc_fail(id, CONNECTOR_ERR_DISABLED, "the Connector is disabled in connectors.disabled", NULL);
    else if (!c->approved) response = rpc_fail(id, CONNECTOR_ERR_NOT_APPROVED, "the Connector is waiting for approval: asgend-cli connector approve", NULL);
    else if (s->bound < 0 && !owner && !c->builtin && !connector_token_valid(c->id, token))
        response = rpc_fail(id, CONNECTOR_ERR_UNAUTHORIZED, "invalid Connector token", NULL);
    else if (s->bound < 0 && c->builtin && !owner) response = rpc_fail(id, CONNECTOR_ERR_UNAUTHORIZED, "built-in Connectors authenticate with the host token", NULL);
    else if (c->session && c->session != s) response = rpc_fail(id, CONNECTOR_ERR_CONFLICT, "the Connector is already connected", NULL);
    if (!response) {
        s->connector = index;
        s->hello_done = true;
        c->session = s;
        c->ping_failures = 0;
        set_state_locked(index, ST_RUNNING, NULL);
        json_object *result = json_object_new_object(), *host = json_object_new_object(), *granted = json_object_new_array();
        json_object_object_add(result, "session_id", jstr(s->session_id));
        json_object_object_add(host, "name", jstr("asgend"));
        json_object_object_add(host, "version", jstr(AGEND_VERSION));
        json_object_object_add(host, "sdk_version", jstr(CONNECTOR_SDK_VERSION));
        json_object_object_add(result, "host", host);
        for (size_t i = 0; i < PERMISSION_COUNT; ++i)
            if (c->granted & ((uint64_t)1 << i)) json_object_array_add(granted, jstr(PERMISSIONS[i]));
        json_object_object_add(result, "granted", granted);
        response = rpc_result(id, result);
        audit(c->id, "call", "connector.hello", "ok");
    } else if (c) audit(c->id, "call", "connector.hello", json_object_get_string(json_object_object_get(json_object_object_get(response, "error"), "message")));
    pthread_mutex_unlock(&reg.mutex);
    return response;
}

static char *content_dup(json_object *params, const char *key) { return dup_or_null(get_str(params, key)); }

static json_object *panel_json(const Panel *p, bool content) {
    json_object *o = json_object_new_object();
    char gid[ID_LEN + LOCAL_LEN + 2];
    (void)snprintf(gid, sizeof(gid), "%s/%s", reg.connectors[p->owner].id, p->id);
    json_object_object_add(o, "panel_id", jstr(gid));
    json_object_object_add(o, "connector", jstr(reg.connectors[p->owner].id));
    json_object_object_add(o, "title", jstr(p->title));
    json_object_object_add(o, "kind", jstr(p->kind));
    if (p->url) json_object_object_add(o, "url", jstr(p->url));
    if (content && p->html) json_object_object_add(o, "html", jstr(p->html));
    if (content && p->text) json_object_object_add(o, "text", jstr(p->text));
    if (p->badge[0]) json_object_object_add(o, "badge", jstr(p->badge));
    if (p->icon[0]) json_object_object_add(o, "icon", jstr(p->icon));
    json_object_object_add(o, "order", json_object_new_int(p->order));
    return o;
}

static Panel *find_panel_locked(int owner, const char *local) {
    for (size_t i = 0; local && i < MAX_PANELS; ++i)
        if (reg.panels[i].used && reg.panels[i].owner == owner && !strcmp(reg.panels[i].id, local)) return &reg.panels[i];
    return NULL;
}

static void panel_apply_content(Panel *p, json_object *params) {
    const char *keys[] = {"url", "html", "text"};
    char **slots[] = {&p->url, &p->html, &p->text};
    bool any = false;
    for (size_t i = 0; i < 3; ++i) any = any || get_str(params, keys[i]);
    if (!any) return;
    for (size_t i = 0; i < 3; ++i) { free(*slots[i]); *slots[i] = content_dup(params, keys[i]); }
}

#define FIND_FREE(array, max, out) do { out = NULL; for (size_t i_ = 0; i_ < (max) && !out; ++i_) if (!(array)[i_].used) out = &(array)[i_]; } while (0)

static json_object *limit_error(json_object *id, const char *what) {
    char message[96];
    (void)snprintf(message, sizeof(message), "too many %s registered", what);
    return rpc_fail(id, CONNECTOR_ERR_LIMIT, message, NULL);
}

/* Function name agents see: cap__<connector id, dots as _>__<name>. */
static int capability_function_name(const char *connector, const char *name, char *out, size_t cap) {
    char sanitized[ID_LEN];
    size_t j = 0;
    for (const char *p = connector; *p && j + 1 < sizeof(sanitized); ++p) sanitized[j++] = (*p == '.' || *p == '-') ? '_' : *p;
    sanitized[j] = '\0';
    int n = snprintf(out, cap, "cap__%s__%s", sanitized, name);
    return n > 0 && n <= 64 && (size_t)n < cap ? 0 : -1;
}

static json_object *handle_registration(ConnectorSession *s, json_object *id, const char *method, json_object *params) {
    int owner = s->connector;
    Connector *c = &reg.connectors[owner];
    Runtime *rt = s->rt;
    if (!strcmp(method, "connector.log")) {
        fprintf(stderr, "Connector %s [%s]: %.2000s\n", c->id, gs(params, "level"), gs(params, "message"));
        audit(c->id, "log", get_str(params, "level"), get_str(params, "message"));
        return rpc_result(id, NULL);
    }
    if (!strcmp(method, "ui.panel.register")) {
        const char *local = get_str(params, "panel_id"), *kind = get_str(params, "kind");
        if (find_panel_locked(owner, local)) return rpc_fail(id, CONNECTOR_ERR_CONFLICT, "panel_id is already registered", NULL);
        if (!get_str(params, kind)) {
            char message[96];
            (void)snprintf(message, sizeof(message), "a panel of kind \"%s\" needs the field \"%s\"", kind, kind);
            return rpc_fail(id, -32602, message, NULL);
        }
        Panel *p;
        FIND_FREE(reg.panels, MAX_PANELS, p);
        if (!p) return limit_error(id, "panels");
        p->used = true;
        p->owner = owner;
        (void)snprintf(p->id, sizeof(p->id), "%s", local);
        (void)snprintf(p->title, sizeof(p->title), "%s", gs(params, "title"));
        (void)snprintf(p->kind, sizeof(p->kind), "%s", kind);
        (void)snprintf(p->icon, sizeof(p->icon), "%s", gs(params, "icon"));
        json_object *order = json_object_object_get(params, "order");
        p->order = order ? json_object_get_int(order) : 0;
        panel_apply_content(p, params);
        json_object *payload = json_object_new_object();
        json_object_object_add(payload, "panel", panel_json(p, false));
        system_event("connector.panel_added", "A Connector added a tab.", payload);
        json_object *result = json_object_new_object();
        char gid[ID_LEN + LOCAL_LEN + 2];
        (void)snprintf(gid, sizeof(gid), "%s/%s", c->id, p->id);
        json_object_object_add(result, "panel_id", jstr(gid));
        return rpc_result(id, result);
    }
    if (!strcmp(method, "ui.panel.update") || !strcmp(method, "ui.panel.unregister")) {
        Panel *p = find_panel_locked(owner, get_str(params, "panel_id"));
        if (!p) return rpc_fail(id, CONNECTOR_ERR_NOT_FOUND, "no such panel", NULL);
        if (!strcmp(method, "ui.panel.unregister")) {
            json_object *payload = json_object_new_object();
            char gid[ID_LEN + LOCAL_LEN + 2];
            (void)snprintf(gid, sizeof(gid), "%s/%s", c->id, p->id);
            json_object_object_add(payload, "panel_id", jstr(gid));
            system_event("connector.panel_removed", "A Connector tab was removed.", payload);
            free_panel(p);
            return rpc_result(id, NULL);
        }
        if (get_str(params, "title")) (void)snprintf(p->title, sizeof(p->title), "%s", gs(params, "title"));
        if (get_str(params, "badge")) (void)snprintf(p->badge, sizeof(p->badge), "%s", gs(params, "badge"));
        panel_apply_content(p, params);
        json_object *payload = json_object_new_object();
        json_object_object_add(payload, "panel", panel_json(p, false));
        system_event("connector.panel_updated", "A Connector tab changed.", payload);
        return rpc_result(id, NULL);
    }
    if (!strcmp(method, "ui.command.register")) {
        const char *command = get_str(params, "command");
        for (size_t i = 0; i < MAX_COMMANDS; ++i)
            if (reg.commands[i].used && !strcmp(reg.commands[i].command, command)) return rpc_fail(id, CONNECTOR_ERR_CONFLICT, "the command is taken", NULL);
        Command *cmd;
        FIND_FREE(reg.commands, MAX_COMMANDS, cmd);
        if (!cmd) return limit_error(id, "commands");
        *cmd = (Command){.used = true, .owner = owner};
        (void)snprintf(cmd->command, sizeof(cmd->command), "%s", command);
        (void)snprintf(cmd->description, sizeof(cmd->description), "%s", gs(params, "description"));
        (void)snprintf(cmd->args_hint, sizeof(cmd->args_hint), "%s", gs(params, "args_hint"));
        return rpc_result(id, NULL);
    }
    if (!strcmp(method, "ui.status.set")) {
        const char *local = get_str(params, "item_id"), *text = get_str(params, "text"), *tone = get_str(params, "tone");
        StatusItem *item = NULL;
        for (size_t i = 0; i < MAX_STATUS && !item; ++i)
            if (reg.status[i].used && reg.status[i].owner == owner && !strcmp(reg.status[i].id, local)) item = &reg.status[i];
        if (!*text) { if (item) memset(item, 0, sizeof(*item)); }
        else {
            if (!item) FIND_FREE(reg.status, MAX_STATUS, item);
            if (!item) return limit_error(id, "status items");
            item->used = true;
            item->owner = owner;
            (void)snprintf(item->id, sizeof(item->id), "%s", local);
            (void)snprintf(item->text, sizeof(item->text), "%s", text);
            (void)snprintf(item->tone, sizeof(item->tone), "%s", tone ? tone : "neutral");
        }
        json_object *payload = json_object_new_object();
        char gid[ID_LEN + LOCAL_LEN + 2];
        (void)snprintf(gid, sizeof(gid), "%s/%s", c->id, local);
        json_object_object_add(payload, "item_id", jstr(gid));
        json_object_object_add(payload, "text", jstr(text));
        json_object_object_add(payload, "tone", jstr(tone ? tone : "neutral"));
        system_event("connector.status_changed", "A Connector status item changed.", payload);
        return rpc_result(id, NULL);
    }
    if (!strcmp(method, "file.open_handler.register")) {
        const char *local = get_str(params, "handler_id");
        if (!find_panel_locked(owner, get_str(params, "panel_id")))
            return rpc_fail(id, CONNECTOR_ERR_NOT_FOUND, "register the panel before the handler", NULL);
        json_object *ext = json_object_object_get(params, "extensions"), *mime = json_object_object_get(params, "mime_types");
        if (alen(ext) + alen(mime) == 0)
            return rpc_fail(id, -32602, "give at least one extension or MIME type", NULL);
        for (size_t i = 0; i < MAX_HANDLERS; ++i)
            if (reg.handlers[i].used && reg.handlers[i].owner == owner && !strcmp(reg.handlers[i].id, local))
                return rpc_fail(id, CONNECTOR_ERR_CONFLICT, "handler_id is already registered", NULL);
        Handler *h;
        FIND_FREE(reg.handlers, MAX_HANDLERS, h);
        if (!h) return limit_error(id, "file handlers");
        *h = (Handler){.used = true, .owner = owner};
        (void)snprintf(h->id, sizeof(h->id), "%s", local);
        (void)snprintf(h->panel, sizeof(h->panel), "%s", gs(params, "panel_id"));
        h->extensions = ext ? json_object_get(ext) : json_object_new_array();
        h->mime_types = mime ? json_object_get(mime) : json_object_new_array();
        return rpc_result(id, NULL);
    }
    if (!strcmp(method, "hooks.register")) {
        const char *hook = get_str(params, "hook");
        char permission[40];
        (void)snprintf(permission, sizeof(permission), "hooks.%s", hook);
        if (!has_permission_locked(owner, permission)) return denied(id, permission);
        for (size_t i = 0; i < MAX_HOOKS; ++i)
            if (reg.hooks[i].used && reg.hooks[i].owner == owner && !strcmp(reg.hooks[i].hook, hook))
                return rpc_fail(id, CONNECTOR_ERR_CONFLICT, "this hook is already registered", NULL);
        Hook *h;
        FIND_FREE(reg.hooks, MAX_HOOKS, h);
        if (!h) return limit_error(id, "hooks");
        json_object *v = NULL;
        int timeout = json_object_object_get_ex(params, "timeout_ms", &v) ? json_object_get_int(v) : rt->config.connector_hook_timeout_ms;
        int cap = rt->config.connector_hook_timeout_max_ms;
        if (c->hook_timeout_cap_ms > 0 && c->hook_timeout_cap_ms < cap) cap = c->hook_timeout_cap_ms;
        if (timeout > cap) timeout = cap;
        *h = (Hook){.used = true, .owner = owner, .timeout_ms = timeout,
                    .priority = json_object_object_get_ex(params, "priority", &v) ? json_object_get_int(v) : 0};
        (void)snprintf(h->hook, sizeof(h->hook), "%s", hook);
        json_object *result = json_object_new_object();
        json_object_object_add(result, "timeout_ms", json_object_new_int(timeout));
        return rpc_result(id, result);
    }
    if (!strcmp(method, "node.provide")) {
        const char *node = get_str(params, "node_id"), *protocol = get_str(params, "protocol");
        if (!strcmp(protocol, "openai") && !get_str(params, "base_url"))
            return rpc_fail(id, -32602, "protocol \"openai\" needs base_url", NULL);
        for (size_t i = 0; i < MAX_NODES; ++i)
            if (reg.nodes[i].used && reg.nodes[i].owner == owner && !strcmp(reg.nodes[i].id, node))
                return rpc_fail(id, CONNECTOR_ERR_CONFLICT, "node_id is already registered", NULL);
        Node *n;
        FIND_FREE(reg.nodes, MAX_NODES, n);
        if (!n) return limit_error(id, "nodes");
        char node_id[AO_MAX_ID], base_url[512];
        (void)snprintf(node_id, sizeof(node_id), "connector:%s/%s", c->id, node);
        if (!strcmp(protocol, "openai")) (void)snprintf(base_url, sizeof(base_url), "%s", gs(params, "base_url"));
        else (void)snprintf(base_url, sizeof(base_url), "connector://%s/%s", c->id, node);
        const char *key_env = get_str(params, "api_key_env");
        const char *api_key = key_env ? getenv(key_env) : NULL;
        json_object *models = json_object_object_get(params, "models"), *ids = json_object_new_array();
        char model_err[256] = "";
        size_t done = 0;
        for (size_t i = 0; i < alen(models); ++i) {
            json_object *m = json_object_array_get_idx(models, i), *decision = json_object_object_get(m, "decision"),
                        *ctx_tokens = json_object_object_get(m, "context_tokens");
            json_object *item = json_object_new_object();
            json_object_object_add(item, "id", jstr(get_str(m, "id")));
            json_object_object_add(item, "name", jstr(get_str(m, "name") ? get_str(m, "name") : get_str(m, "id")));
            json_object_object_add(item, "model_name", jstr(get_str(m, "model_name") ? get_str(m, "model_name") : get_str(m, "id")));
            json_object_object_add(item, "tier", jstr(get_str(m, "tier")));
            json_object_object_add(item, "enabled", json_object_new_boolean(true));
            json_object_object_add(item, "base_url", jstr(base_url));
            json_object_object_add(item, "node_id", jstr(node_id));
            json_object_object_add(item, "api_type", jstr(!strcmp(protocol, "openai") ? "openai_compatible" : "connector"));
            if (api_key) json_object_object_add(item, "api_key", jstr(api_key));
            if (ctx_tokens) json_object_object_add(item, "max_context_tokens", json_object_get(ctx_tokens));
            bool is_decision = decision && json_object_get_boolean(decision);
            if (models_register_external(rt, item, is_decision, model_err, sizeof(model_err)) == 0) {
                json_object_array_add(ids, jstr(get_str(m, "id")));
                ++done;
            }
            json_object_put(item);
            if (model_err[0]) break;
        }
        if (!done || model_err[0]) {
            models_disable_node(rt, node_id);
            json_object_put(ids);
            return rpc_fail(id, CONNECTOR_ERR_CONFLICT, model_err[0] ? model_err : "no model could be registered", NULL);
        }
        *n = (Node){.used = true, .owner = owner, .models = json_object_get(ids)};
        (void)snprintf(n->id, sizeof(n->id), "%s", node);
        json_object *result = json_object_new_object();
        json_object_object_add(result, "models", ids);
        audit(c->id, "call", "node.provide", node_id);
        return rpc_result(id, result);
    }
    if (!strcmp(method, "capability.provide")) {
        const char *name = get_str(params, "name");
        char function[AO_MAX_ID];
        if (capability_function_name(c->id, name, function, sizeof(function)) != 0)
            return rpc_fail(id, -32602, "cap__<connector>__<name> must fit in 64 characters: shorten the name", NULL);
        for (size_t i = 0; i < MAX_CAPABILITIES; ++i)
            if (reg.capabilities[i].used && reg.capabilities[i].owner == owner && !strcmp(reg.capabilities[i].name, name))
                return rpc_fail(id, CONNECTOR_ERR_CONFLICT, "this capability is already provided", NULL);
        Capability *cap;
        FIND_FREE(reg.capabilities, MAX_CAPABILITIES, cap);
        if (!cap) return limit_error(id, "capabilities");
        *cap = (Capability){.used = true, .owner = owner, .description = dup_or_null(get_str(params, "description")),
                            .schema = json_object_get(json_object_object_get(params, "input_schema"))};
        (void)snprintf(cap->name, sizeof(cap->name), "%s", name);
        (void)snprintf(cap->function, sizeof(cap->function), "%s", function);
        json_object *result = json_object_new_object();
        json_object_object_add(result, "function", jstr(function));
        return rpc_result(id, result);
    }
    if (!strcmp(method, "knowledge.provide") || !strcmp(method, "skills.provide")) {
        CatalogKind kind = !strcmp(method, "skills.provide") ? CATALOG_SKILLS : CATALOG_KNOWLEDGE;
        const char *name = get_str(params, "name");
        Entry *e = NULL;
        for (size_t i = 0; i < MAX_ENTRIES && !e; ++i)
            if (reg.entries[i].used && reg.entries[i].owner == owner && reg.entries[i].kind == kind && !strcmp(reg.entries[i].name, name)) e = &reg.entries[i];
        if (e) free(e->content);
        else FIND_FREE(reg.entries, MAX_ENTRIES, e);
        if (!e) return limit_error(id, "catalog entries");
        *e = (Entry){.used = true, .owner = owner, .kind = kind, .content = dup_or_null(get_str(params, "content"))};
        (void)snprintf(e->name, sizeof(e->name), "%s", name);
        (void)snprintf(e->title, sizeof(e->title), "%s", gs(params, "title"));
        (void)snprintf(e->description, sizeof(e->description), "%s", gs(params, "description"));
        json_object *result = json_object_new_object();
        char path[AO_MAX_PATH];
        if (kind == CATALOG_SKILLS) (void)snprintf(path, sizeof(path), "connector/%s/%s", c->id, name);
        else (void)snprintf(path, sizeof(path), "connector/%s/%s.md", c->id, name);
        json_object_object_add(result, "path", jstr(path));
        return rpc_result(id, result);
    }
    if (!strcmp(method, "source.register")) {
        const char *local = get_str(params, "source_id");
        for (size_t i = 0; i < MAX_SOURCES; ++i)
            if (reg.sources[i].used && reg.sources[i].owner == owner && !strcmp(reg.sources[i].id, local))
                return rpc_fail(id, CONNECTOR_ERR_CONFLICT, "source_id is already registered", NULL);
        Source *src;
        FIND_FREE(reg.sources, MAX_SOURCES, src);
        if (!src) return limit_error(id, "sources");
        *src = (Source){.used = true, .owner = owner};
        (void)snprintf(src->id, sizeof(src->id), "%s", local);
        (void)snprintf(src->description, sizeof(src->description), "%s", gs(params, "description"));
        return rpc_result(id, NULL);
    }
    if (!strcmp(method, "sink.register")) {
        const char *local = get_str(params, "sink_id");
        for (size_t i = 0; i < MAX_SINKS; ++i)
            if (reg.sinks[i].used && reg.sinks[i].owner == owner && !strcmp(reg.sinks[i].id, local))
                return rpc_fail(id, CONNECTOR_ERR_CONFLICT, "sink_id is already registered", NULL);
        Sink *sink;
        FIND_FREE(reg.sinks, MAX_SINKS, sink);
        if (!sink) return limit_error(id, "sinks");
        *sink = (Sink){.used = true, .owner = owner,
                       .sources = json_object_get(json_object_object_get(params, "sources")),
                       .statuses = json_object_get(json_object_object_get(params, "statuses"))};
        (void)snprintf(sink->id, sizeof(sink->id), "%s", local);
        return rpc_result(id, NULL);
    }
    return rpc_fail(id, -32601, "method not found", NULL);
}

bool connector_method_known(const char *method) {
    return reg.initialized && method && method_spec(method) != NULL;
}

json_object *connector_session_handle(ConnectorSession *s, json_object *id, const char *method, json_object *params,
                                      bool owner, bool *handled) {
    json_object *spec = method_spec(method);
    const char *direction = get_str(spec, "direction");
    *handled = spec && direction && !strcmp(direction, "connector_to_host");
    if (!*handled) {
        if (spec) { *handled = true; return rpc_fail(id, -32601, "this method is sent by the host, not by Connectors", NULL); }
        return NULL;
    }
    json_object *empty = NULL;
    if (!params) params = empty = json_object_new_object();
    json_object *response = check_params(id, method, params);
    if (!response && !strcmp(method, "connector.hello")) response = hello(s, id, params, owner);
    else if (!response && !s->hello_done) response = rpc_fail(id, CONNECTOR_ERR_HELLO_REQUIRED, "call connector.hello first", NULL);
    else if (!response) {
        const char *permission = get_str(spec, "permission");
        pthread_mutex_lock(&reg.mutex);
        if (permission && strncmp(permission, "hooks.", 6) != 0 && !has_permission_locked(s->connector, permission))
            response = denied(id, permission);
        else response = handle_registration(s, id, method, params);
        const char *outcome = json_object_object_get(response, "error") ? "error" : "ok";
        if (strcmp(method, "connector.log") != 0) audit(reg.connectors[s->connector].id, "call", method, outcome);
        pthread_mutex_unlock(&reg.mutex);
    }
    json_object_put(empty);
    return response;
}

bool connector_session_may(ConnectorSession *s, const char *method, json_object *request, int *code, char *why, size_t why_size) {
    const char *permission = connector_permission_for_method(method);
    if (!permission) {
        *code = CONNECTOR_ERR_PERMISSION;
        if (why && why_size) (void)snprintf(why, why_size, "%s is reserved to the owner of the host", method);
        return false;
    }
    if (!*permission) return true;
    pthread_mutex_lock(&reg.mutex);
    bool ok = has_permission_locked(s->connector, permission);
    const char *cid = reg.connectors[s->connector].id;
    if (!ok) {
        *code = CONNECTOR_ERR_PERMISSION;
        if (why && why_size) (void)snprintf(why, why_size, "permission denied: this needs \"%s\"", permission);
    } else if (request && (!strcmp(method, "task.submit") || !strcmp(method, "asgend.dispatch"))) {
        /* Tasks carry their origin: <connector>/<source_id>, or the Connector id. */
        const char *source = get_str(request, "source");
        char full[ID_LEN + LOCAL_LEN + 2];
        if (source) {
            bool known = false;
            for (size_t i = 0; i < MAX_SOURCES && !known; ++i)
                known = reg.sources[i].used && reg.sources[i].owner == s->connector && !strcmp(reg.sources[i].id, source);
            if (!known) {
                ok = false;
                *code = CONNECTOR_ERR_NOT_FOUND;
                if (why && why_size) (void)snprintf(why, why_size, "source \"%.48s\" is not registered: call source.register", source);
            }
            (void)snprintf(full, sizeof(full), "%s/%s", cid, source);
        } else (void)snprintf(full, sizeof(full), "%s", cid);
        if (ok) json_object_object_add(request, "source", jstr(full));
    }
    audit(cid, "call", method, ok ? "ok" : "denied");
    pthread_mutex_unlock(&reg.mutex);
    return ok;
}

int connectors_check_client(Runtime *rt, const char *connector_id, const char *op, char *err, size_t err_size) {
    (void)rt;
    pthread_mutex_lock(&reg.mutex);
    int index = find_connector_locked(connector_id);
    const char *permission = permission_for_op(op);
    int rc = -1;
    if (index < 0) { if (err && err_size) (void)snprintf(err, err_size, "unknown Connector %.64s", connector_id); }
    else if (reg.connectors[index].disabled) { if (err && err_size) (void)snprintf(err, err_size, "Connector %s is disabled", connector_id); }
    else if (!reg.connectors[index].approved) { if (err && err_size) (void)snprintf(err, err_size, "Connector %s is not approved", connector_id); }
    else if (!permission) { if (err && err_size) (void)snprintf(err, err_size, "operation %.40s is reserved to the owner", op); }
    else if (*permission && !has_permission_locked(index, permission)) {
        if (err && err_size) (void)snprintf(err, err_size, "permission denied: Connector %s needs \"%s\"", connector_id, permission);
    } else rc = 0;
    if (index >= 0) audit(reg.connectors[index].id, "call", op, rc == 0 ? "ok" : "denied");
    pthread_mutex_unlock(&reg.mutex);
    return rc;
}

/* ---------- client operations ---------- */

static json_object *reply(bool ok, const char *error) {
    json_object *o = json_object_new_object();
    json_object_object_add(o, "ok", json_object_new_boolean(ok));
    if (!ok && error) json_object_object_add(o, "error", jstr(error));
    return o;
}

static json_object *connector_json_locked(int i) {
    Connector *c = &reg.connectors[i];
    json_object *o = json_object_new_object();
    json_object_object_add(o, "id", jstr(c->id));
    json_object_object_add(o, "state", jstr(STATE_NAMES[c->state]));
    json_object_object_add(o, "builtin", json_object_new_boolean(c->builtin));
    json_object_object_add(o, "approved", json_object_new_boolean(c->approved));
    json_object_object_add(o, "connected", json_object_new_boolean(c->session != NULL));
    json_object_object_add(o, "manifest_path", jstr(c->manifest_path));
    if (c->manifest) {
        const char *keys[] = {"name", "description", "version", "sdk_version"};
        for (size_t k = 0; k < 4; ++k) if (get_str(c->manifest, keys[k])) json_object_object_add(o, keys[k], jstr(get_str(c->manifest, keys[k])));
        json_object_object_add(o, "transport", jstr(get_str(json_object_object_get(c->manifest, "transport"), "type")));
        json_object_object_add(o, "permissions", json_object_get(json_object_object_get(c->manifest, "permissions")));
    }
    if (c->errors) json_object_object_add(o, "errors", json_object_get(c->errors));
    if (c->state_reason[0]) json_object_object_add(o, "state_reason", jstr(c->state_reason));
    if (c->last_error[0]) json_object_object_add(o, "last_error", jstr(c->last_error));
    json_object_object_add(o, "restarts", json_object_new_int(c->restarts));
    if (c->pid > 0) json_object_object_add(o, "pid", json_object_new_int(c->pid));
    return o;
}

static void stop_connector(int index, const char *reason);
static void request_start_locked(int index);

static const char *ext_of(const char *path) {
    const char *slash = strrchr(path, '/'), *dot = strrchr(path, '.');
    return dot && (!slash || dot > slash) ? dot : NULL;
}

json_object *connectors_handle_op(Runtime *rt, const char *op, json_object *request) {
    if (!reg.initialized) {
        if (!strcmp(op, "connector_list") || !strncmp(op, "connector_", 10) || !strncmp(op, "ui_", 3))
            return reply(false, "the Connector runtime is disabled ([connectors] enabled = false)");
        return NULL;
    }
    if (!strcmp(op, "connector_list")) {
        json_object *out = reply(true, NULL), *list = json_object_new_array();
        pthread_mutex_lock(&reg.mutex);
        for (int i = 0; i < AO_MAX_CONNECTORS; ++i) if (reg.connectors[i].used) json_object_array_add(list, connector_json_locked(i));
        pthread_mutex_unlock(&reg.mutex);
        json_object_object_add(out, "connectors", list);
        json_object_object_add(out, "sdk_version", jstr(CONNECTOR_SDK_VERSION));
        return out;
    }
    if (!strcmp(op, "connector_approve") || !strcmp(op, "connector_revoke") || !strcmp(op, "connector_reload")) {
        const char *cid = get_str(request, "id");
        if (!cid) return reply(false, "id is required");
        pthread_mutex_lock(&reg.mutex);
        discover_locked();   /* pick up a changed manifest */
        int index = find_connector_locked(cid);
        Connector *c = index >= 0 ? &reg.connectors[index] : NULL;
        const char *problem = !c ? "no Connector with this id is installed" : c->state == ST_INVALID ? "the manifest is invalid" :
                              c->builtin && strcmp(op, "connector_reload") != 0 ? "built-in Connectors are always approved" : NULL;
        pthread_mutex_unlock(&reg.mutex);
        if (problem) return reply(false, problem);
        json_object *out = reply(true, NULL);
        if (!strcmp(op, "connector_approve")) {
            unsigned char random_bytes[24];
            char token[49], hash[65];
            if (RAND_bytes(random_bytes, sizeof(random_bytes)) != 1) { json_object_put(out); return reply(false, "no randomness for the token"); }
            for (size_t i = 0; i < sizeof(random_bytes); ++i) (void)snprintf(token + i * 2, 3, "%02x", random_bytes[i]);
            sha256_hex(token, strlen(token), hash);
            pthread_mutex_lock(&reg.mutex);
            json_object *approvals = approvals_load(), *entry = json_object_new_object();
            json_object_object_add(entry, "fingerprint", jstr(c->fingerprint));
            json_object_object_add(entry, "token_sha256", jstr(hash));
            json_object_object_add(entry, "permissions", json_object_get(json_object_object_get(c->manifest, "permissions")));
            json_object_object_add(entry, "approved_at", json_object_new_int64((int64_t)time(NULL)));
            json_object_object_add(approvals, c->id, entry);
            int saved = approvals_save(approvals);
            apply_approval_locked(c, approvals);
            json_object_put(approvals);
            if (saved == 0 && c->state == ST_PENDING) set_state_locked(index, ST_STOPPED, "approved");
            if (saved == 0) request_start_locked(index);
            audit(c->id, "lifecycle", "approved", "");
            pthread_mutex_unlock(&reg.mutex);
            if (saved != 0) { json_object_put(out); return reply(false, "cannot save approvals"); }
            json_object_object_add(out, "token", jstr(token));
            json_object_object_add(out, "note", jstr("The token is shown once: an external Connector passes it in connector.hello."));
        } else if (!strcmp(op, "connector_revoke")) {
            stop_connector(index, "approval revoked");
            pthread_mutex_lock(&reg.mutex);
            json_object *approvals = approvals_load();
            json_object_object_del(approvals, c->id);
            (void)approvals_save(approvals);
            apply_approval_locked(c, approvals);
            json_object_put(approvals);
            set_state_locked(index, ST_PENDING, "approval revoked");
            pthread_mutex_unlock(&reg.mutex);
        } else {
            stop_connector(index, "reload");
            pthread_mutex_lock(&reg.mutex);
            c->restarts = 0;
            request_start_locked(index);
            pthread_mutex_unlock(&reg.mutex);
        }
        pthread_mutex_lock(&reg.mutex);
        json_object_object_add(out, "connector", connector_json_locked(index));
        pthread_mutex_unlock(&reg.mutex);
        return out;
    }
    if (!strcmp(op, "ui_panels")) {
        const char *wanted = get_str(request, "panel_id");
        json_object *out = reply(true, NULL), *list = json_object_new_array();
        pthread_mutex_lock(&reg.mutex);
        for (size_t i = 0; i < MAX_PANELS; ++i) {
            if (!reg.panels[i].used) continue;
            json_object *p = panel_json(&reg.panels[i], true);
            if (wanted && strcmp(get_str(p, "panel_id"), wanted) != 0) { json_object_put(p); continue; }
            json_object_array_add(list, p);
        }
        pthread_mutex_unlock(&reg.mutex);
        json_object_object_add(out, "panels", list);
        return out;
    }
    if (!strcmp(op, "ui_commands")) {
        json_object *out = reply(true, NULL), *list = json_object_new_array();
        pthread_mutex_lock(&reg.mutex);
        for (size_t i = 0; i < MAX_COMMANDS; ++i) {
            if (!reg.commands[i].used) continue;
            json_object *o = json_object_new_object();
            json_object_object_add(o, "command", jstr(reg.commands[i].command));
            json_object_object_add(o, "description", jstr(reg.commands[i].description));
            json_object_object_add(o, "args_hint", jstr(reg.commands[i].args_hint));
            json_object_object_add(o, "connector", jstr(reg.connectors[reg.commands[i].owner].id));
            json_object_array_add(list, o);
        }
        pthread_mutex_unlock(&reg.mutex);
        json_object_object_add(out, "commands", list);
        return out;
    }
    if (!strcmp(op, "ui_status_items")) {
        json_object *out = reply(true, NULL), *list = json_object_new_array();
        pthread_mutex_lock(&reg.mutex);
        for (size_t i = 0; i < MAX_STATUS; ++i) {
            if (!reg.status[i].used) continue;
            json_object *o = json_object_new_object();
            char gid[ID_LEN + LOCAL_LEN + 2];
            (void)snprintf(gid, sizeof(gid), "%s/%s", reg.connectors[reg.status[i].owner].id, reg.status[i].id);
            json_object_object_add(o, "item_id", jstr(gid));
            json_object_object_add(o, "text", jstr(reg.status[i].text));
            json_object_object_add(o, "tone", jstr(reg.status[i].tone));
            json_object_array_add(list, o);
        }
        pthread_mutex_unlock(&reg.mutex);
        json_object_object_add(out, "items", list);
        return out;
    }
    if (!strcmp(op, "ui_file_open")) {
        const char *path = get_str(request, "path"), *mime = get_str(request, "mime_type");
        if (!path || path[0] != '/') return reply(false, "path must be an absolute path");
        const char *ext = ext_of(path);
        int owner = -1;
        char handler[LOCAL_LEN] = "", panel[LOCAL_LEN] = "";
        pthread_mutex_lock(&reg.mutex);
        for (size_t i = 0; i < MAX_HANDLERS && owner < 0; ++i) {
            Handler *h = &reg.handlers[i];
            if (!h->used) continue;
            bool match = false;
            for (size_t k = 0; ext && k < alen(h->extensions) && !match; ++k)
                match = !strcasecmp(json_object_get_string(json_object_array_get_idx(h->extensions, k)), ext);
            for (size_t k = 0; mime && k < alen(h->mime_types) && !match; ++k)
                match = !strcasecmp(json_object_get_string(json_object_array_get_idx(h->mime_types, k)), mime);
            if (match) { owner = h->owner; (void)snprintf(handler, sizeof(handler), "%s", h->id); (void)snprintf(panel, sizeof(panel), "%s", h->panel); }
        }
        pthread_mutex_unlock(&reg.mutex);
        if (owner < 0) return reply(false, "no Connector opens this kind of file");
        ConnectorSession *s = session_of(owner);
        if (!s) return reply(false, "the Connector is not connected");
        json_object *params = json_object_new_object();
        json_object_object_add(params, "handler_id", jstr(handler));
        json_object_object_add(params, "panel_id", jstr(panel));
        json_object_object_add(params, "path", jstr(path));
        if (get_str(request, "task_id")) json_object_object_add(params, "task_id", jstr(get_str(request, "task_id")));
        char err[256] = "";
        json_object *result = session_request(s, "file.open", params, 10000, err, sizeof(err));
        json_object_put(params);
        session_unref(s);
        if (!result) return reply(false, err);
        pthread_mutex_lock(&reg.mutex);
        Panel *p = find_panel_locked(owner, panel);
        json_object *out = NULL;
        if (p) {
            if (get_str(result, "title")) (void)snprintf(p->title, sizeof(p->title), "%s", gs(result, "title"));
            panel_apply_content(p, result);
            out = reply(true, NULL);
            json_object_object_add(out, "panel", panel_json(p, true));
            json_object *payload = json_object_new_object();
            json_object_object_add(payload, "panel", panel_json(p, false));
            system_event("connector.panel_updated", "A Connector tab changed.", payload);
        }
        pthread_mutex_unlock(&reg.mutex);
        json_object_put(result);
        return out ? out : reply(false, "the panel disappeared");
    }
    if (!strcmp(op, "ui_surface")) {
        /* Offscreen description or snapshot of a panel from its Connector. */
        const char *panel_id = get_str(request, "panel_id"), *mode = get_str(request, "mode");
        if (!panel_id || !strchr(panel_id, '/')) return reply(false, "panel_id <connector>/<panel> is required");
        if (!mode) mode = "describe";
        if (strcmp(mode, "describe") != 0 && strcmp(mode, "capture") != 0) return reply(false, "mode is describe or capture");
        char connector_id[ID_LEN];
        const char *slash = strchr(panel_id, '/');
        (void)snprintf(connector_id, sizeof(connector_id), "%.*s", (int)(slash - panel_id), panel_id);
        pthread_mutex_lock(&reg.mutex);
        int owner = find_connector_locked(connector_id);
        bool exists = owner >= 0 && find_panel_locked(owner, slash + 1) != NULL;
        bool supports = owner >= 0 && has_permission_locked(owner, "ui.surface");
        pthread_mutex_unlock(&reg.mutex);
        if (!exists) return reply(false, "no such panel");
        if (!supports) return reply(false, "the Connector does not provide ui.surface");
        ConnectorSession *s = session_of(owner);
        if (!s) return reply(false, "the Connector is not connected");
        json_object *params = json_object_new_object();
        json_object_object_add(params, "panel_id", jstr(slash + 1));
        json_object *v = NULL;
        int width = json_object_object_get_ex(request, "width", &v) ? json_object_get_int(v) : 800;
        int height = json_object_object_get_ex(request, "height", &v) ? json_object_get_int(v) : 600;
        if (width < 64 || width > 4096 || height < 64 || height > 4096) { json_object_put(params); session_unref(s); return reply(false, "width and height must be 64..4096"); }
        json_object_object_add(params, "width", json_object_new_int(width));
        json_object_object_add(params, "height", json_object_new_int(height));
        const char *theme = get_str(request, "theme");
        json_object_object_add(params, "theme", jstr(theme && !strcmp(theme, "light") ? "light" : "dark"));
        char err[300] = "";
        json_object *result = session_request(s, !strcmp(mode, "capture") ? "ui.surface.capture" : "ui.surface.describe", params, 15000, err, sizeof(err));
        json_object_put(params);
        session_unref(s);
        if (!result) return reply(false, err);
        json_object *out = reply(true, NULL);
        json_object_object_add(out, !strcmp(mode, "capture") ? "capture" : "description", result);
        audit(connector_id, "surface", mode, panel_id);
        return out;
    }
    if (!strcmp(op, "ui_command_execute")) {
        const char *command = get_str(request, "command"), *args = get_str(request, "args");
        int owner = -1;
        pthread_mutex_lock(&reg.mutex);
        for (size_t i = 0; command && i < MAX_COMMANDS && owner < 0; ++i)
            if (reg.commands[i].used && !strcmp(reg.commands[i].command, command)) owner = reg.commands[i].owner;
        pthread_mutex_unlock(&reg.mutex);
        if (owner < 0) return reply(false, "unknown command");
        ConnectorSession *s = session_of(owner);
        if (!s) return reply(false, "the Connector is not connected");
        json_object *params = json_object_new_object();
        json_object_object_add(params, "command", jstr(command));
        json_object_object_add(params, "args", jstr(args ? args : ""));
        if (get_str(request, "session_id")) json_object_object_add(params, "session_id", jstr(get_str(request, "session_id")));
        char err[256] = "";
        json_object *result = session_request(s, "ui.command.run", params, 30000, err, sizeof(err));
        json_object_put(params);
        session_unref(s);
        if (!result) return reply(false, err);
        json_object *out = reply(true, NULL);
        json_object_object_add(out, "text", jstr(get_str(result, "text")));
        json_object_put(result);
        return out;
    }
    (void)rt;
    return NULL;
}

/* ---------- process and library transports ---------- */

static int resolve_command(const Connector *c, const char *command, char *out, size_t cap) {
    if (strchr(command, '/')) {
        if (command[0] == '/') (void)snprintf(out, cap, "%s", command);
        else (void)snprintf(out, cap, "%s/%s", c->dir, command);
        return access(out, X_OK) == 0 ? 0 : -1;
    }
    const char *path = getenv("PATH");
    char copy[4096];
    (void)snprintf(copy, sizeof(copy), "%s", path ? path : "/usr/local/bin:/usr/bin:/bin");
    char *save = NULL;
    for (char *dir = strtok_r(copy, ":", &save); dir; dir = strtok_r(NULL, ":", &save)) {
        if (snprintf(out, cap, "%s/%s", dir, command) < (int)cap && access(out, X_OK) == 0) return 0;
    }
    return -1;
}

typedef struct { int index; int fd; ConnectorSession *session; } SpawnArgs;

static void *session_thread(void *arg) {
    SpawnArgs *a = arg;
    server_run_connector_connection(reg.rt, a->fd, a->session);
    free(a);
    return NULL;
}

/* Caller holds reg.mutex. */
static void spawn_locked(int index) {
    Connector *c = &reg.connectors[index];
    json_object *transport = json_object_object_get(c->manifest, "transport");
    char exe[AO_MAX_PATH];
    if (resolve_command(c, get_str(transport, "command"), exe, sizeof(exe)) != 0) {
        set_state_locked(index, ST_FAILED, "command not found or not executable");
        return;
    }
    json_object *integrity = json_object_object_get(c->manifest, "integrity");
    if (integrity) {
        char hash[65];
        if (sha256_file(exe, hash) != 0 || strcmp(hash, get_str(integrity, "sha256")) != 0) {
            set_state_locked(index, ST_FAILED, "integrity.sha256 does not match the executable");
            return;
        }
    }
    char cwd[AO_MAX_PATH];
    const char *rel = get_str(transport, "cwd");
    if (rel && rel[0] == '/') (void)snprintf(cwd, sizeof(cwd), "%s", rel);
    else (void)snprintf(cwd, sizeof(cwd), "%s%s%s", c->dir, rel ? "/" : "", rel ? rel : "");
    /* argv and environment are built before fork. */
    json_object *args = json_object_object_get(transport, "args"), *env = json_object_object_get(transport, "env");
    size_t argc = alen(args);
    char **argv = calloc(argc + 2, sizeof(char *));
    char **envp = calloc(48, sizeof(char *));
    char log_path[AO_MAX_PATH], log_dir[AO_MAX_PATH];
    (void)snprintf(log_dir, sizeof(log_dir), "%.900s/connectors/logs", reg.rt->config.asgend_home);
    (void)path_mkdirs(log_dir, 0700);
    (void)snprintf(log_path, sizeof(log_path), "%.900s/%.60s.log", log_dir, c->id);
    int sv[2];
    if (!argv || !envp || socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) {
        free(argv); free(envp);
        set_state_locked(index, ST_FAILED, "cannot create the connection");
        return;
    }
    argv[0] = exe;
    for (size_t i = 0; i < argc; ++i) argv[i + 1] = (char *)json_object_get_string(json_object_array_get_idx(args, i));
    size_t envc = 0;
    char *buffers[48] = {0};
    const char *inherit[] = {"PATH", "HOME", "LANG", "TZ", "LC_ALL"};
    for (size_t i = 0; i < 5; ++i) {
        const char *v = getenv(inherit[i]);
        if (v && asprintf(&buffers[envc], "%s=%s", inherit[i], v) > 0) envp[envc] = buffers[envc], ++envc;
    }
    if (asprintf(&buffers[envc], "ASGEND_CONNECTOR_ID=%s", c->id) > 0) envp[envc] = buffers[envc], ++envc;
    if (asprintf(&buffers[envc], "ASGEND_SDK_VERSION=%s", CONNECTOR_SDK_VERSION) > 0) envp[envc] = buffers[envc], ++envc;
    if (asprintf(&buffers[envc], "ASGEND_CONNECTOR_TRANSPORT=stdio") > 0) envp[envc] = buffers[envc], ++envc;
    if (json_object_is_type(env, json_type_object)) {
        json_object_object_foreach(env, key, value) {
            if (envc >= 46) break;
            if (asprintf(&buffers[envc], "%s=%s", key, json_object_get_string(value)) > 0) envp[envc] = buffers[envc], ++envc;
        }
    }
    int log_fd = open(log_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    pid_t pid = fork();
    if (pid == 0) {
        /* Child: async-signal-safe calls only. */
        (void)setsid();
        if (dup2(sv[1], 0) < 0 || dup2(sv[1], 1) < 0) _exit(126);
        if (log_fd >= 0) (void)dup2(log_fd, 2);
        struct rlimit core = {0, 0}, files = {256, 256};
        (void)setrlimit(RLIMIT_CORE, &core);
        (void)setrlimit(RLIMIT_NOFILE, &files);
        if (chdir(cwd) != 0) _exit(126);
        execve(exe, argv, envp);
        _exit(127);
    }
    if (log_fd >= 0) close(log_fd);
    close(sv[1]);
    for (size_t i = 0; i < envc; ++i) free(buffers[i]);
    free(argv);
    free(envp);
    if (pid < 0) {
        close(sv[0]);
        set_state_locked(index, ST_FAILED, "fork failed");
        return;
    }
    c->pid = pid;
    c->last_ping = time(NULL);
    SpawnArgs *a = calloc(1, sizeof(*a));
    ConnectorSession *s = a ? connector_session_open(reg.rt, sv[0], NULL) : NULL;
    if (!a || !s) {
        free(a);
        close(sv[0]);
        (void)kill(-pid, SIGKILL);
        set_state_locked(index, ST_FAILED, "out of memory");
        return;
    }
    s->bound = index;
    *a = (SpawnArgs){.index = index, .fd = sv[0], .session = s};
    if (pthread_create(&c->thread, NULL, session_thread, a) != 0) {
        connector_session_close(s);
        close(sv[0]);
        free(a);
        (void)kill(-pid, SIGKILL);
        set_state_locked(index, ST_FAILED, "cannot start the session thread");
        return;
    }
    c->thread_started = true;
    set_state_locked(index, ST_STARTING, NULL);
}

/* Library host interface. */
static char *host_call(void *host_ctx, const char *message_json) {
    ConnectorSession *s = host_ctx;
    json_object *message = json_tokener_parse(message_json);
    if (!message) return string_duplicate("{\"jsonrpc\":\"2.0\",\"id\":null,\"error\":{\"code\":-32700,\"message\":\"parse error\"}}");
    json_object *response = server_connector_message(reg.rt, s, message);
    json_object_put(message);
    if (!response) return NULL;
    char *text = string_duplicate(json_object_to_json_string_ext(response, JSON_C_TO_STRING_PLAIN));
    json_object_put(response);
    return text;
}

static void host_free(void *host_ctx, char *text) { (void)host_ctx; free(text); }

static AsgendHost host_vtable[AO_MAX_CONNECTORS];

/* Not under reg.mutex: the plugin calls back into the host while starting. */
static void load_library(int index) {
    pthread_mutex_lock(&reg.mutex);
    Connector *c = &reg.connectors[index];
    char path[AO_MAX_PATH];
    const char *rel = get_str(json_object_object_get(c->manifest, "transport"), "library");
    (void)snprintf(path, sizeof(path), "%.800s/%.200s", c->dir, rel);
    json_object *integrity = json_object_object_get(c->manifest, "integrity");
    char hash[65];
    if (integrity && (sha256_file(path, hash) != 0 || strcmp(hash, get_str(integrity, "sha256")) != 0)) {
        set_state_locked(index, ST_FAILED, "integrity.sha256 does not match the library");
        pthread_mutex_unlock(&reg.mutex);
        return;
    }
    set_state_locked(index, ST_STARTING, NULL);
    pthread_mutex_unlock(&reg.mutex);
    void *lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    asgend_connector_init_fn init = lib ? (asgend_connector_init_fn)(uintptr_t)dlsym(lib, "asgend_connector_init") : NULL;
    ConnectorSession *s = init ? connector_session_open(reg.rt, -1, NULL) : NULL;
    if (!s) {
        pthread_mutex_lock(&reg.mutex);
        set_state_locked(index, ST_FAILED, lib ? "the library has no asgend_connector_init" : dlerror());
        pthread_mutex_unlock(&reg.mutex);
        if (lib) dlclose(lib);
        return;
    }
    s->bound = index;
    host_vtable[index] = (AsgendHost){.abi_version = ASGEND_CONNECTOR_ABI_VERSION, .host_ctx = s, .call = host_call, .free_string = host_free};
    AsgendConnector plugin = {0};
    pthread_mutex_lock(&reg.mutex);
    c->library = lib;
    pthread_mutex_unlock(&reg.mutex);
    int rc = init(&host_vtable[index], &plugin);
    pthread_mutex_lock(&reg.mutex);
    if (rc != 0 || plugin.abi_version != ASGEND_CONNECTOR_ABI_VERSION || !plugin.handle) {
        set_state_locked(index, ST_FAILED, rc != 0 ? "asgend_connector_init failed" : "ABI version mismatch");
        pthread_mutex_unlock(&reg.mutex);
        connector_session_close(s);
        return;
    }
    c->plugin = plugin;
    c->plugin_loaded = true;
    pthread_mutex_unlock(&reg.mutex);
}

/* Caller holds reg.mutex. Schedules a start for the supervisor. */
static void request_start_locked(int index) {
    Connector *c = &reg.connectors[index];
    if (c->state == ST_FAILED || c->state == ST_CRASHED) c->state = ST_STOPPED;
    c->next_start_at = 0;
}

static void stop_connector(int index, const char *reason) {
    ConnectorSession *s = session_of(index);
    if (s) {
        char err[128];
        json_object *ok = session_request(s, "connector.shutdown", NULL, 1000, err, sizeof(err));
        json_object_put(ok);
        if (s->fd >= 0) (void)shutdown(s->fd, SHUT_RDWR);
        session_unref(s);
    }
    pthread_mutex_lock(&reg.mutex);
    Connector *c = &reg.connectors[index];
    pid_t pid = c->pid;
    bool joined = c->thread_started;
    pthread_t thread = c->thread;
    c->thread_started = false;
    c->pid = -1;
    pthread_mutex_unlock(&reg.mutex);
    if (pid > 0) {
        (void)kill(-pid, SIGTERM);
        int waited = 0;
        for (int i = 0; i < 20 && waited == 0; ++i) {
            waited = waitpid(pid, NULL, WNOHANG);
            if (!waited) { struct timespec pause = {0, 100000000L}; nanosleep(&pause, NULL); }
        }
        if (waited == 0) { (void)kill(-pid, SIGKILL); (void)waitpid(pid, NULL, 0); }
    }
    if (joined) (void)pthread_join(thread, NULL);
    pthread_mutex_lock(&reg.mutex);
    if (c->plugin_loaded) {
        if (c->plugin.stop) c->plugin.stop(c->plugin.ctx);
        c->plugin_loaded = false;
        ConnectorSession *lib_session = c->session;
        pthread_mutex_unlock(&reg.mutex);
        if (lib_session) connector_session_close(lib_session);
        pthread_mutex_lock(&reg.mutex);
        if (c->library) dlclose(c->library);
        c->library = NULL;
    }
    if (c->state == ST_RUNNING || c->state == ST_STARTING) set_state_locked(index, ST_STOPPED, reason);
    c->next_start_at = time(NULL) + 3600 * 24 * 365;   /* until request_start_locked */
    pthread_mutex_unlock(&reg.mutex);
}

static bool deps_running_locked(const Connector *c) {
    json_object *deps = json_object_object_get(c->manifest, "dependencies");
    for (size_t i = 0; i < alen(deps); ++i) {
        int d = find_connector_locked(json_object_get_string(json_object_array_get_idx(deps, i)));
        if (d < 0 || reg.connectors[d].state != ST_RUNNING) return false;
    }
    return true;
}

static void *supervisor_main(void *arg) {
    (void)arg;
    while (!reg.stopping) {
        int load_index = -1;
        int ping_index = -1;
        pthread_mutex_lock(&reg.mutex);
        time_t now = time(NULL);
        for (int i = 0; i < AO_MAX_CONNECTORS; ++i) {
            Connector *c = &reg.connectors[i];
            if (!c->used || !c->manifest || c->disabled || !c->approved || c->builtin) continue;
            if (c->transport == TR_PROCESS && c->pid > 0) {
                int status = 0;
                pid_t r = waitpid(c->pid, &status, WNOHANG);
                if (r == c->pid) {
                    pthread_t thread = c->thread;
                    bool joined = c->thread_started;
                    c->thread_started = false;
                    c->pid = -1;
                    ConnectorSession *s = c->session;
                    if (s && s->fd >= 0) (void)shutdown(s->fd, SHUT_RDWR);
                    pthread_mutex_unlock(&reg.mutex);
                    if (joined) (void)pthread_join(thread, NULL);
                    pthread_mutex_lock(&reg.mutex);
                    c->restarts++;
                    char why[96];
                    (void)snprintf(why, sizeof(why), WIFEXITED(status) ? "exited with status %d" : "killed by signal %d",
                                   WIFEXITED(status) ? WEXITSTATUS(status) : WTERMSIG(status));
                    if (c->restarts > c->max_restarts) set_state_locked(i, ST_FAILED, why);
                    else {
                        set_state_locked(i, ST_CRASHED, why);
                        int backoff = 1 << (c->restarts < 5 ? c->restarts - 1 : 4);
                        c->next_start_at = now + backoff;
                    }
                    continue;
                }
                if (c->state == ST_RUNNING && now - c->last_ping >= 10 && ping_index < 0) ping_index = i;
            }
            bool want_start = (c->state == ST_STOPPED || c->state == ST_CRASHED) && now >= c->next_start_at &&
                              c->pid <= 0 && !c->session && deps_running_locked(c);
            if (!want_start) continue;
            if (c->transport == TR_PROCESS) spawn_locked(i);
            else if (c->transport == TR_LIBRARY && load_index < 0) load_index = i;
        }
        pthread_mutex_unlock(&reg.mutex);
        if (load_index >= 0) load_library(load_index);
        if (ping_index >= 0) {
            ConnectorSession *s = session_of(ping_index);
            if (s) {
                char err[128] = "";
                json_object *pong = session_request(s, "connector.ping", NULL, 2000, err, sizeof(err));
                pthread_mutex_lock(&reg.mutex);
                Connector *c = &reg.connectors[ping_index];
                c->last_ping = time(NULL);
                c->ping_failures = pong ? 0 : c->ping_failures + 1;
                pid_t pid = c->pid;
                bool kill_it = c->ping_failures >= 3 && pid > 0;
                if (kill_it) (void)snprintf(c->last_error, sizeof(c->last_error), "no answer to three health checks");
                pthread_mutex_unlock(&reg.mutex);
                if (kill_it) (void)kill(-pid, SIGKILL);
                json_object_put(pong);
                session_unref(s);
            }
        }
        struct timespec pause = {0, 250000000L};
        nanosleep(&pause, NULL);
    }
    return NULL;
}

/* ---------- init / shutdown ---------- */

int connectors_init(Runtime *rt, char *err, size_t err_size) {
    if (!rt->config.connectors_enabled) return 0;
    reg.rt = rt;
    reg.manifest_schema = json_tokener_parse(SCHEMA_MANIFEST);
    reg.protocol = json_tokener_parse(SCHEMA_PROTOCOL);
    if (!reg.manifest_schema || !reg.protocol ||
        schema_register_document("asgend://connector-sdk/schemas/protocol.json", reg.protocol) != 0) {
        set_error(err, err_size, "embedded Connector schemas are invalid");
        return -1;
    }
    char dir[AO_MAX_PATH];
    (void)snprintf(dir, sizeof(dir), "%.900s/connectors", rt->config.asgend_home);
    (void)path_mkdirs(dir, 0700);
    pthread_mutex_lock(&reg.mutex);
    discover_locked();
    reg.initialized = true;
    pthread_mutex_unlock(&reg.mutex);
    if (pthread_create(&reg.supervisor, NULL, supervisor_main, NULL) == 0) reg.supervisor_started = true;
    return 0;
}

void connectors_shutdown(Runtime *rt) {
    (void)rt;
    if (!reg.initialized) return;
    reg.stopping = true;
    if (reg.supervisor_started) { (void)pthread_join(reg.supervisor, NULL); reg.supervisor_started = false; }
    for (int i = 0; i < AO_MAX_CONNECTORS; ++i)
        if (reg.connectors[i].used && (reg.connectors[i].pid > 0 || reg.connectors[i].plugin_loaded || reg.connectors[i].session))
            stop_connector(i, "host shutdown");
    pthread_mutex_lock(&reg.mutex);
    for (int i = 0; i < AO_MAX_CONNECTORS; ++i) {
        unregister_all_locked(i);
        json_object_put(reg.connectors[i].manifest);
        json_object_put(reg.connectors[i].errors);
        reg.connectors[i].manifest = reg.connectors[i].errors = NULL;
        reg.connectors[i].used = false;
    }
    reg.initialized = false;
    pthread_mutex_unlock(&reg.mutex);
    json_object_put(reg.manifest_schema);
    json_object_put(reg.protocol);
    reg.manifest_schema = reg.protocol = NULL;
}

/* ---------- pipeline: hooks ---------- */

typedef struct { int owner; int priority; int timeout_ms; char id[ID_LEN]; bool may_block; } HookRef;

static int compare_hooks(const void *a, const void *b) {
    const HookRef *x = a, *y = b;
    if (x->priority != y->priority) return y->priority - x->priority;
    return strcmp(x->id, y->id);
}

bool connectors_have_hook(Runtime *rt, const char *hook) {
    (void)rt;
    if (!reg.initialized) return false;
    bool found = false;
    pthread_mutex_lock(&reg.mutex);
    for (size_t i = 0; i < MAX_HOOKS && !found; ++i) found = reg.hooks[i].used && !strcmp(reg.hooks[i].hook, hook);
    pthread_mutex_unlock(&reg.mutex);
    return found;
}

/* Merge a patch: objects merge recursively, arrays concatenate without
   duplicates, other values replace. */
static void merge_patch(json_object *target, json_object *patch) {
    json_object_object_foreach(patch, key, value) {
        json_object *existing = json_object_object_get(target, key);
        if (json_object_is_type(existing, json_type_object) && json_object_is_type(value, json_type_object)) merge_patch(existing, value);
        else if (json_object_is_type(existing, json_type_array) && json_object_is_type(value, json_type_array)) {
            for (size_t i = 0; i < alen(value); ++i) {
                json_object *item = json_object_array_get_idx(value, i);
                bool dup = false;
                for (size_t j = 0; j < alen(existing) && !dup; ++j) dup = json_object_equal(json_object_array_get_idx(existing, j), item);
                if (!dup) json_object_array_add(existing, json_object_get(item));
            }
        } else {
            json_object *copy = NULL;
            if (json_object_deep_copy(value, &copy, NULL) == 0) json_object_object_add(target, key, copy);
        }
    }
}

static void hook_task_event(Runtime *rt, const char *task_id, const char *type, const char *connector, const char *hook,
                            const char *key, const char *value, long long duration) {
    if (!task_id || !*task_id) return;
    json_object *payload = json_object_new_object();
    json_object_object_add(payload, "connector", jstr(connector));
    json_object_object_add(payload, "hook", jstr(hook));
    if (key) json_object_object_add(payload, key, jstr(value));
    if (duration >= 0) json_object_object_add(payload, "duration_ms", json_object_new_int64(duration));
    char message[200];
    (void)snprintf(message, sizeof(message), "Connector %s, hook %s: %s.", connector, hook, value ? value : "");
    (void)db_append_task_event(rt, task_id, type, "connector", message, payload);
    json_object_put(payload);
}

json_object *connectors_run_hook(Runtime *rt, const char *hook, const char *task_id, json_object *payload, HookOutcome *outcome) {
    json_object *current = NULL;
    if (json_object_deep_copy(payload, &current, NULL) != 0) current = json_object_new_object();
    if (outcome) *outcome = (HookOutcome){0};
    if (!reg.initialized) return current;
    HookRef refs[MAX_HOOKS];
    size_t count = 0;
    pthread_mutex_lock(&reg.mutex);
    for (size_t i = 0; i < MAX_HOOKS; ++i) {
        if (!reg.hooks[i].used || strcmp(reg.hooks[i].hook, hook) != 0) continue;
        int owner = reg.hooks[i].owner;
        refs[count] = (HookRef){.owner = owner, .priority = reg.hooks[i].priority, .timeout_ms = reg.hooks[i].timeout_ms,
                                .may_block = has_permission_locked(owner, "orchestrator.block")};
        (void)snprintf(refs[count].id, sizeof(refs[count].id), "%s", reg.connectors[owner].id);
        ++count;
    }
    pthread_mutex_unlock(&reg.mutex);
    if (!count) return current;
    qsort(refs, count, sizeof(refs[0]), compare_hooks);
    json_object *hook_spec = json_object_object_get(json_object_object_get(reg.protocol, "hooks"), hook);
    json_object *patch_schema = json_object_object_get(hook_spec, "patch"), *can_block_obj = json_object_object_get(hook_spec, "can_block");
    bool can_block = can_block_obj && json_object_get_boolean(can_block_obj);
    for (size_t i = 0; i < count; ++i) {
        ConnectorSession *s = session_of(refs[i].owner);
        if (!s) continue;
        json_object *params = json_object_new_object();
        json_object_object_add(params, "hook", jstr(hook));
        json_object_object_add(params, "task_id", jstr(task_id ? task_id : ""));
        json_object_object_add(params, "payload", json_object_get(current));
        char err[300] = "";
        long long started = now_ms();
        json_object *answer = session_request(s, "hook.invoke", params, refs[i].timeout_ms, err, sizeof(err));
        long long duration = now_ms() - started;
        json_object_put(params);
        session_unref(s);
        if (!answer) {
            hook_task_event(rt, task_id, "connector_hook_failed", refs[i].id, hook, "error", err, duration);
            audit(refs[i].id, "hook", hook, err);
            continue;
        }
        if (outcome) outcome->ran++;
        const char *action = get_str(answer, "action"), *reason = get_str(answer, "reason");
        if (!strcmp(action, "block")) {
            if (!can_block || !refs[i].may_block) {
                hook_task_event(rt, task_id, "connector_hook_failed", refs[i].id, hook, "error",
                                can_block ? "block needs the permission orchestrator.block" : "this hook cannot block", duration);
            } else {
                if (outcome) {
                    outcome->blocked = true;
                    (void)snprintf(outcome->connector, sizeof(outcome->connector), "%s", refs[i].id);
                    (void)snprintf(outcome->reason, sizeof(outcome->reason), "%s", reason && *reason ? reason : "blocked without a reason");
                }
                hook_task_event(rt, task_id, "task_blocked", refs[i].id, hook, "reason", reason ? reason : "", duration);
                audit(refs[i].id, "hook", hook, "block");
                json_object_put(answer);
                break;
            }
        } else if (!strcmp(action, "modify")) {
            json_object *patch = json_object_object_get(answer, "patch");
            SchemaErrors errors = {0};
            if (!patch || (patch_schema && schema_validate(reg.protocol, patch_schema, patch, &errors))) {
                char why[300];
                (void)snprintf(why, sizeof(why), "invalid patch: %.120s %.150s", errors.count ? errors.items[0].path : "",
                               errors.count ? errors.items[0].message : "patch is missing");
                hook_task_event(rt, task_id, "connector_hook_failed", refs[i].id, hook, "error", why, duration);
            } else {
                merge_patch(current, patch);
                hook_task_event(rt, task_id, "connector_hook", refs[i].id, hook, "action", "modify", duration);
            }
            schema_errors_free(&errors);
        } else {
            hook_task_event(rt, task_id, "connector_hook", refs[i].id, hook, "action", "continue", duration);
        }
        audit(refs[i].id, "hook", hook, action);
        json_object_put(answer);
    }
    return current;
}

/* ---------- pipeline: nodes, capabilities, catalogs ---------- */

static int owner_of_url(const char *base_url, char *local, size_t cap) {
    /* connector://<connector id>/<node id> */
    if (strncmp(base_url, "connector://", 12) != 0) return -1;
    const char *p = base_url + 12, *slash = strchr(p, '/');
    if (!slash) return -1;
    char id[ID_LEN];
    size_t n = (size_t)(slash - p);
    if (n >= sizeof(id)) return -1;
    memcpy(id, p, n);
    id[n] = '\0';
    (void)snprintf(local, cap, "%s", slash + 1);
    pthread_mutex_lock(&reg.mutex);
    int index = find_connector_locked(id);
    pthread_mutex_unlock(&reg.mutex);
    return index;
}

json_object *connectors_node_complete(Runtime *rt, const LocalModel *model, json_object *messages, json_object *functions,
                                      char *err, size_t err_size) {
    (void)rt;
    char node[LOCAL_LEN];
    int owner = owner_of_url(model->base_url, node, sizeof(node));
    ConnectorSession *s = owner >= 0 ? session_of(owner) : NULL;
    if (!s) { set_error(err, err_size, "the Connector that provides this model is not connected"); return NULL; }
    json_object *params = json_object_new_object();
    json_object_object_add(params, "model", jstr(model->model_name[0] ? model->model_name : model->id));
    json_object_object_add(params, "messages", json_object_get(messages));
    if (functions && alen(functions)) json_object_object_add(params, "functions", json_object_get(functions));
    json_object_object_add(params, "temperature", json_object_new_double(model->temperature));
    int timeout = model->request_timeout_seconds > 0 ? model->request_timeout_seconds * 1000 : 120000;
    json_object *result = session_request(s, "node.complete", params, timeout, err, err_size);
    json_object_put(params);
    session_unref(s);
    if (!result) return NULL;
    json_object *message = json_object_new_object();
    json_object_object_add(message, "role", jstr("assistant"));
    json_object_object_add(message, "content", jstr(get_str(result, "content")));
    json_object *calls = json_object_object_get(result, "tool_calls");
    if (calls && alen(calls)) json_object_object_add(message, "tool_calls", json_object_get(calls));
    if (get_str(result, "reasoning")) json_object_object_add(message, "reasoning_content", jstr(get_str(result, "reasoning")));
    json_object_put(result);
    return message;
}

void connectors_catalog_append(Runtime *rt, CatalogKind kind, Catalog *catalog, int preview_lines) {
    (void)rt;
    if (!reg.initialized || !catalog || !catalog->entries) return;
    pthread_mutex_lock(&reg.mutex);
    if (kind == CATALOG_SKILLS || kind == CATALOG_KNOWLEDGE) {
        for (size_t i = 0; i < MAX_ENTRIES && catalog->count < CATALOG_MAX_ENTRIES; ++i) {
            Entry *e = &reg.entries[i];
            if (!e->used || e->kind != kind) continue;
            CatalogEntry *out = &catalog->entries[catalog->count];
            memset(out, 0, sizeof(*out));
            if (kind == CATALOG_SKILLS) (void)snprintf(out->path, sizeof(out->path), "connector/%s/%s", reg.connectors[e->owner].id, e->name);
            else (void)snprintf(out->path, sizeof(out->path), "connector/%s/%s.md", reg.connectors[e->owner].id, e->name);
            (void)snprintf(out->title, sizeof(out->title), "%s", e->title);
            (void)snprintf(out->description, sizeof(out->description), "%s", e->description);
            out->content = dup_or_null(e->content);
            /* Preview: the first lines of the content. */
            size_t cut = 0, lines = 0, len = e->content ? strlen(e->content) : 0;
            while (cut < len && lines < (size_t)preview_lines) if (e->content[cut++] == '\n') ++lines;
            out->preview = malloc(cut + 1);
            if (out->preview) { memcpy(out->preview, e->content, cut); out->preview[cut] = '\0'; }
            catalog->count++;
        }
    } else if (kind == CATALOG_MCP) {
        /* One entry per Connector with capabilities: description + function list. */
        for (int c = 0; c < AO_MAX_CONNECTORS && catalog->count < CATALOG_MAX_ENTRIES; ++c) {
            if (!reg.connectors[c].used || !reg.connectors[c].session) continue;
            size_t cap = 4096;
            size_t functions = 0;
            for (size_t i = 0; i < MAX_CAPABILITIES; ++i)
                if (reg.capabilities[i].used && reg.capabilities[i].owner == c) { cap += strlen(reg.capabilities[i].description) + 140; ++functions; }
            if (!functions) continue;
            char *text = malloc(cap);
            if (!text) continue;
            const char *about = get_str(reg.connectors[c].manifest, "agent_description");
            const char *name = get_str(reg.connectors[c].manifest, "name");
            size_t used = (size_t)snprintf(text, cap, "---\ntitle: %s\ndescription: %.380s\n---\n%s\n\nFunctions:\n",
                                           name ? name : reg.connectors[c].id, about ? about : "Functions of an ASGEND Connector.",
                                           about ? about : "");
            for (size_t i = 0; i < MAX_CAPABILITIES && used < cap; ++i) {
                if (!reg.capabilities[i].used || reg.capabilities[i].owner != c) continue;
                int n = snprintf(text + used, cap - used, "- %s: %s\n", reg.capabilities[i].function, reg.capabilities[i].description);
                if (n > 0) used += (size_t)n;
            }
            CatalogEntry *out = &catalog->entries[catalog->count];
            memset(out, 0, sizeof(*out));
            (void)snprintf(out->path, sizeof(out->path), "connector/%s.md", reg.connectors[c].id);
            (void)snprintf(out->title, sizeof(out->title), "%s", name ? name : reg.connectors[c].id);
            (void)snprintf(out->description, sizeof(out->description), "%.390s", about ? about : "Functions of an ASGEND Connector.");
            (void)snprintf(out->server, sizeof(out->server), "connector:%s", reg.connectors[c].id);
            out->content = text;
            out->preview = string_duplicate(text);
            catalog->count++;
        }
    }
    pthread_mutex_unlock(&reg.mutex);
}

bool connectors_grant_capabilities(Runtime *rt, Agent *agent, const char *server) {
    (void)rt;
    if (!server || strncmp(server, "connector:", 10) != 0) return false;
    if (!reg.initialized) return true;
    pthread_mutex_lock(&reg.mutex);
    int owner = find_connector_locked(server + 10);
    for (size_t i = 0; owner >= 0 && i < MAX_CAPABILITIES && agent->capability_count < AO_MAX_CAPABILITIES; ++i) {
        if (!reg.capabilities[i].used || reg.capabilities[i].owner != owner) continue;
        bool dup = false;
        for (size_t k = 0; k < agent->capability_count && !dup; ++k) dup = !strcmp(agent->capabilities[k], reg.capabilities[i].function);
        if (!dup) (void)snprintf(agent->capabilities[agent->capability_count++], AO_MAX_ID, "%s", reg.capabilities[i].function);
    }
    pthread_mutex_unlock(&reg.mutex);
    return true;
}

json_object *connectors_capability_schema(Runtime *rt, const char *function) {
    (void)rt;
    if (!reg.initialized || !function) return NULL;
    json_object *entry = NULL;
    pthread_mutex_lock(&reg.mutex);
    for (size_t i = 0; i < MAX_CAPABILITIES && !entry; ++i) {
        Capability *cap = &reg.capabilities[i];
        if (!cap->used || strcmp(cap->function, function) != 0) continue;
        entry = json_object_new_object();
        json_object *fn = json_object_new_object();
        json_object_object_add(fn, "name", jstr(cap->function));
        json_object_object_add(fn, "description", jstr(cap->description));
        json_object_object_add(fn, "parameters", json_object_get(cap->schema));
        json_object_object_add(entry, "type", jstr("function"));
        json_object_object_add(entry, "function", fn);
    }
    pthread_mutex_unlock(&reg.mutex);
    return entry;
}

char *connectors_capability_invoke(Runtime *rt, const char *function, json_object *arguments, const char *task_id,
                                   char *err, size_t err_size) {
    (void)rt;
    int owner = -1;
    char name[LOCAL_LEN] = "";
    json_object *schema = NULL;
    pthread_mutex_lock(&reg.mutex);
    for (size_t i = 0; reg.initialized && i < MAX_CAPABILITIES && owner < 0; ++i)
        if (reg.capabilities[i].used && !strcmp(reg.capabilities[i].function, function)) {
            owner = reg.capabilities[i].owner;
            (void)snprintf(name, sizeof(name), "%s", reg.capabilities[i].name);
            schema = json_object_get(reg.capabilities[i].schema);
        }
    pthread_mutex_unlock(&reg.mutex);
    json_object *out = json_object_new_object();
    char why[300] = "";
    if (owner < 0) (void)snprintf(why, sizeof(why), "the Connector that provided %s is gone", function);
    else if (!schema_check(schema, schema, arguments, why, sizeof(why))) {
        char tmp[300];
        (void)snprintf(tmp, sizeof(tmp), "arguments do not match the schema: %.250s", why);
        (void)snprintf(why, sizeof(why), "%s", tmp);
    } else {
        ConnectorSession *s = session_of(owner);
        if (!s) (void)snprintf(why, sizeof(why), "the Connector is not connected");
        else {
            json_object *params = json_object_new_object();
            json_object_object_add(params, "name", jstr(name));
            json_object_object_add(params, "arguments", json_object_get(arguments));
            if (task_id) json_object_object_add(params, "task_id", jstr(task_id));
            json_object *result = session_request(s, "capability.invoke", params, 60000, why, sizeof(why));
            json_object_put(params);
            session_unref(s);
            if (result) {
                json_object_put(out);
                out = result;
                why[0] = '\0';
            }
        }
    }
    json_object_put(schema);
    if (why[0]) {
        json_object_object_add(out, "ok", json_object_new_boolean(false));
        json_object_object_add(out, "error", jstr(why));
        set_error(err, err_size, why);
    }
    char *text = string_duplicate(json_object_to_json_string_ext(out, JSON_C_TO_STRING_PLAIN));
    json_object_put(out);
    return text;
}

char *connectors_skill_content(Runtime *rt, const char *path) {
    (void)rt;
    if (!reg.initialized || !path || strncmp(path, "connector/", 10) != 0) return NULL;
    char *content = NULL;
    pthread_mutex_lock(&reg.mutex);
    for (size_t i = 0; i < MAX_ENTRIES && !content; ++i) {
        Entry *e = &reg.entries[i];
        if (!e->used || e->kind != CATALOG_SKILLS) continue;
        char p[AO_MAX_PATH];
        (void)snprintf(p, sizeof(p), "connector/%s/%s", reg.connectors[e->owner].id, e->name);
        if (!strcmp(p, path)) content = dup_or_null(e->content);
    }
    pthread_mutex_unlock(&reg.mutex);
    return content;
}

/* ---------- pipeline: finished tasks ---------- */

typedef struct { char task_id[AO_MAX_ID]; char status[32]; char source[ID_LEN + LOCAL_LEN + 2]; json_object *result; } Finished;

static bool json_array_has(json_object *array, const char *value) {
    for (size_t i = 0; value && i < alen(array); ++i)
        if (!strcmp(json_object_get_string(json_object_array_get_idx(array, i)), value)) return true;
    return false;
}

static void *finished_main(void *arg) {
    Finished *f = arg;
    Runtime *rt = reg.rt;
    bool failed = !strcmp(f->status, "failed");
    json_object *payload = json_object_new_object();
    json_object_object_add(payload, "status", jstr(f->status));
    if (failed) json_object_object_add(payload, "error", jstr(get_str(f->result, "error")));
    json_object *results = json_object_object_get(f->result, "agent_results");
    if (results) json_object_object_add(payload, "agent_results", json_object_get(results));
    json_object_put(connectors_run_hook(rt, failed ? "on_error" : "on_complete", f->task_id, payload, NULL));
    if (failed) json_object_put(connectors_run_hook(rt, "on_complete", f->task_id, payload, NULL));
    json_object_put(payload);
    /* Sinks. */
    struct { int owner; char id[LOCAL_LEN]; } targets[MAX_SINKS];
    size_t count = 0;
    pthread_mutex_lock(&reg.mutex);
    for (size_t i = 0; i < MAX_SINKS; ++i) {
        Sink *sink = &reg.sinks[i];
        if (!sink->used) continue;
        if (sink->sources && alen(sink->sources) && !json_array_has(sink->sources, f->source)) continue;
        if (sink->statuses && alen(sink->statuses) && !json_array_has(sink->statuses, f->status)) continue;
        targets[count].owner = sink->owner;
        (void)snprintf(targets[count].id, sizeof(targets[count].id), "%s", sink->id);
        ++count;
    }
    pthread_mutex_unlock(&reg.mutex);
    for (size_t i = 0; i < count; ++i) {
        ConnectorSession *s = session_of(targets[i].owner);
        if (!s) continue;
        json_object *params = json_object_new_object();
        json_object_object_add(params, "sink_id", jstr(targets[i].id));
        json_object_object_add(params, "task_id", jstr(f->task_id));
        json_object_object_add(params, "status", jstr(f->status));
        if (f->source[0]) json_object_object_add(params, "source", jstr(f->source));
        json_object_object_add(params, "result", json_object_get(f->result));
        char err[256] = "";
        json_object *ack = session_request(s, "sink.deliver", params, 10000, err, sizeof(err));
        if (!ack) audit(reg.connectors[targets[i].owner].id, "sink", targets[i].id, err);
        json_object_put(ack);
        json_object_put(params);
        session_unref(s);
    }
    json_object_put(f->result);
    free(f);
    return NULL;
}

void connectors_task_finished(Runtime *rt, const char *task_id, const char *status, const char *source, json_object *result) {
    (void)rt;
    if (!reg.initialized) return;
    bool wanted = false;
    pthread_mutex_lock(&reg.mutex);
    for (size_t i = 0; i < MAX_SINKS && !wanted; ++i) wanted = reg.sinks[i].used;
    for (size_t i = 0; i < MAX_HOOKS && !wanted; ++i)
        wanted = reg.hooks[i].used && (!strcmp(reg.hooks[i].hook, "on_complete") || !strcmp(reg.hooks[i].hook, "on_error"));
    pthread_mutex_unlock(&reg.mutex);
    if (!wanted) return;
    Finished *f = calloc(1, sizeof(*f));
    if (!f) return;
    (void)snprintf(f->task_id, sizeof(f->task_id), "%s", task_id);
    (void)snprintf(f->status, sizeof(f->status), "%s", status);
    (void)snprintf(f->source, sizeof(f->source), "%s", source ? source : "");
    f->result = result ? json_object_get(result) : json_object_new_object();
    pthread_t thread;
    if (pthread_create(&thread, NULL, finished_main, f) != 0) { json_object_put(f->result); free(f); return; }
    (void)pthread_detach(thread);
}
