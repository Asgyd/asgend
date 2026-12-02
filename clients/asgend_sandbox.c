/* asgend-sandbox: the shared execution library from the command line
 * (spec §13.2: the sandbox is available to a local asgend, not only to the
 * server). Every command prints JSON.
 *
 *   asgend-sandbox [--workspace DIR] [--state DIR] [--actor NAME] COMMAND ...
 *     caps                              what the host offers
 *     checkpoint [LABEL]                snapshot the workspace
 *     list                              checkpoints, actions, disk use
 *     diff FROM [TO] [--text]           changes between checkpoints (TO: now)
 *     rollback ID                       workspace := checkpoint ID
 *     revert ACTION [--force]           undo one action
 *     import SOURCE                     copy a host directory in, pin the base
 *     review                            diff against the base, with text
 *     apply [PATH...] [--force]         write changes back to the source
 *     reject [PATH...]                  drop changes (restore from the base)
 *     exec [--network] [--timeout MS] [--no-isolation] [--require-isolation]
 *          [--allow PATTERN]... [--deny PATTERN]... -- ARGV...
 *     gc [--keep N]                     prune checkpoints and objects
 *     bench --files N --size BYTES      checkpoint/rollback benchmark (§16.3)
 *
 * Defaults: the workspace is the current directory and the state lives in
 * $XDG_STATE_HOME/asgend/sandbox/<hash of the workspace path>.
 */
#include "asgend_sandbox.h"

#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <limits.h>
#include <openssl/evp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static void print_json(json_object *value) {
    puts(json_object_to_json_string_ext(value, JSON_C_TO_STRING_PRETTY | JSON_C_TO_STRING_NOSLASHESCAPE));
}

static int fail_json(const char *message) {
    json_object *o = json_object_new_object();
    json_object_object_add(o, "ok", json_object_new_boolean(false));
    json_object_object_add(o, "error", json_object_new_string(message));
    print_json(o);
    json_object_put(o);
    return 1;
}

static int finish(int rc, json_object *report, const char *err) {
    json_object *o = report ? report : json_object_new_object();
    json_object_object_add(o, "ok", json_object_new_boolean(rc == 0));
    if (rc != 0 && err && *err) json_object_object_add(o, "error", json_object_new_string(err));
    print_json(o);
    json_object_put(o);
    return rc == 0 ? 0 : 1;
}

static void default_state(const char *workspace, char *out, size_t size) {
    char real[PATH_MAX];
    if (!realpath(workspace, real)) (void)snprintf(real, sizeof(real), "%s", workspace);
    unsigned char md[32];
    unsigned int len = 0;
    EVP_Digest(real, strlen(real), md, &len, EVP_sha256(), NULL);
    const char *xdg = getenv("XDG_STATE_HOME"), *home = getenv("HOME");
    char base[PATH_MAX];
    if (xdg && *xdg) (void)snprintf(base, sizeof(base), "%s/asgend/sandbox", xdg);
    else (void)snprintf(base, sizeof(base), "%s/.local/state/asgend/sandbox", home ? home : "/tmp");
    (void)snprintf(out, size, "%.4000s/%02x%02x%02x%02x%02x%02x%02x%02x", base, md[0], md[1], md[2], md[3], md[4], md[5], md[6], md[7]);
}

static json_object *paths_from(int argc, char **argv, int from, bool *force) {
    json_object *paths = NULL;
    for (int i = from; i < argc; ++i) {
        if (!strcmp(argv[i], "--force")) { *force = true; continue; }
        if (!paths) paths = json_object_new_array();
        json_object_array_add(paths, json_object_new_string(argv[i]));
    }
    return paths;
}

/* ------------------------------------------------------------------ bench */

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

/* Printable pseudo-random text (xorshift64*: no repeats across files, unlike rand_r). */
static int write_random(const char *path, size_t size, uint64_t *state) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    char buf[4096];
    while (size) {
        size_t n = size < sizeof(buf) ? size : sizeof(buf);
        for (size_t i = 0; i < n; i += 8) {
            *state ^= *state >> 12; *state ^= *state << 25; *state ^= *state >> 27;
            uint64_t r = *state * UINT64_C(2685821657736338717);
            for (size_t k = 0; k < 8 && i + k < n; ++k) buf[i + k] = (char)('a' + (r >> (k * 8)) % 26);
        }
        fwrite(buf, 1, n, f);
        size -= n;
    }
    return fclose(f);
}

static int bench(int files, long size, const char *root) {
    char ws[PATH_MAX + 16], st[PATH_MAX + 16], err[512];
    (void)snprintf(ws, sizeof(ws), "%.4000s/workspace", root);
    (void)snprintf(st, sizeof(st), "%.4000s/state", root);
    if (mkdir(ws, 0700) != 0) return fail_json("cannot create the bench workspace");
    uint64_t seed = UINT64_C(0x9E3779B97F4A7C15);
    for (int i = 0; i < files; ++i) {
        char dir[PATH_MAX + 32], path[PATH_MAX + 64];
        (void)snprintf(dir, sizeof(dir), "%s/d%03d", ws, i / 100);
        (void)mkdir(dir, 0700);
        (void)snprintf(path, sizeof(path), "%s/f%05d.txt", dir, i);
        if (write_random(path, (size_t)size, &seed) != 0) return fail_json("cannot write bench files");
    }
    SbStore *s = sb_open(ws, st, err, sizeof(err));
    if (!s) return fail_json(err);
    char base[SB_ID_MAX], warm[SB_ID_MAX], changed[SB_ID_MAX];
    double t = now_ms();
    if (sb_checkpoint(s, "bench base", "bench", base, NULL, err, sizeof(err)) != 0) { sb_close(s); return fail_json(err); }
    double cold = now_ms() - t;
    t = now_ms();
    if (sb_checkpoint(s, "bench unchanged", "bench", warm, NULL, err, sizeof(err)) != 0) { sb_close(s); return fail_json(err); }
    double unchanged = now_ms() - t;
    int modified = files / 10 > 0 ? files / 10 : 1;
    for (int i = 0; i < modified; ++i) {
        char path[PATH_MAX + 64];
        int k = (i * 10) % files;
        (void)snprintf(path, sizeof(path), "%s/d%03d/f%05d.txt", ws, k / 100, k);
        if (write_random(path, (size_t)size, &seed) != 0) return fail_json("cannot modify bench files");
    }
    char extra[PATH_MAX + 32];
    (void)snprintf(extra, sizeof(extra), "%s/new-file.txt", ws);
    (void)write_random(extra, (size_t)size, &seed);
    t = now_ms();
    if (sb_checkpoint(s, "bench changed", "bench", changed, NULL, err, sizeof(err)) != 0) { sb_close(s); return fail_json(err); }
    double incremental = now_ms() - t;
    int64_t disk = sb_disk_usage(s);
    json_object *report = NULL;
    t = now_ms();
    int rc = sb_rollback(s, base, "bench", &report, err, sizeof(err));
    double rollback = now_ms() - t;
    bool identical = false;
    json_object *v = NULL;
    if (report && json_object_object_get_ex(report, "identical", &v)) identical = json_object_get_boolean(v);
    if (report) json_object_put(report);
    json_object *o = json_object_new_object();
    json_object_object_add(o, "backend", json_object_new_string(sb_backend(s)));
    json_object_object_add(o, "files", json_object_new_int(files));
    json_object_object_add(o, "file_size", json_object_new_int64(size));
    json_object_object_add(o, "workspace_bytes", json_object_new_int64((int64_t)files * size));
    json_object_object_add(o, "checkpoint_cold_ms", json_object_new_double(cold));
    json_object_object_add(o, "checkpoint_unchanged_ms", json_object_new_double(unchanged));
    json_object_object_add(o, "checkpoint_10pct_changed_ms", json_object_new_double(incremental));
    json_object_object_add(o, "rollback_ms", json_object_new_double(rollback));
    json_object_object_add(o, "rollback_identical", json_object_new_boolean(rc == 0 && identical));
    json_object_object_add(o, "state_bytes_after_3_checkpoints", json_object_new_int64(disk));
    json_object_object_add(o, "disk_overhead_ratio", json_object_new_double(files && size ? (double)disk / ((double)files * (double)size) : 0));
    sb_close(s);
    return finish(rc, o, err);
}

static int remove_entry(const char *path, const struct stat *st, int flag, struct FTW *ftw) {
    (void)st; (void)ftw;
    return flag == FTW_DP ? rmdir(path) : unlink(path);
}

/* ------------------------------------------------------------------ main */

static int usage(void) {
    fputs("usage: asgend-sandbox [--workspace DIR] [--state DIR] [--actor NAME] "
          "caps|checkpoint|list|diff|rollback|revert|import|review|apply|reject|exec|gc|bench ...\n", stderr);
    return 2;
}

int main(int argc, char **argv) {
    const char *workspace = ".", *state = NULL, *actor = "cli";
    int i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1] == '-'; i += 2) {
        if (i + 1 >= argc) return usage();
        if (!strcmp(argv[i], "--workspace")) workspace = argv[i + 1];
        else if (!strcmp(argv[i], "--state")) state = argv[i + 1];
        else if (!strcmp(argv[i], "--actor")) actor = argv[i + 1];
        else return usage();
    }
    if (i >= argc) return usage();
    const char *cmd = argv[i++];
    char err[1024] = "";
    if (!strcmp(cmd, "bench")) {
        int files = 100;
        long size = 4096;
        const char *dir = NULL;
        for (; i + 1 < argc; i += 2) {
            if (!strcmp(argv[i], "--files")) files = atoi(argv[i + 1]);
            else if (!strcmp(argv[i], "--size")) size = atol(argv[i + 1]);
            else if (!strcmp(argv[i], "--dir")) dir = argv[i + 1];
        }
        char tmpl[PATH_MAX];
        if (!dir) {
            const char *tmp = getenv("TMPDIR");
            (void)snprintf(tmpl, sizeof(tmpl), "%s/asgend-sandbox-bench.XXXXXX", tmp && *tmp ? tmp : "/tmp");
            if (!mkdtemp(tmpl)) return fail_json("cannot create a bench directory");
            dir = tmpl;
        }
        int rc = bench(files > 0 ? files : 1, size > 0 ? size : 1, dir);
        if (dir == tmpl) (void)nftw(dir, remove_entry, 16, FTW_DEPTH | FTW_PHYS);
        return rc;
    }
    if (!strcmp(cmd, "caps")) {
        char st[PATH_MAX];
        if (!state) { default_state(workspace, st, sizeof(st)); state = st; }
        return finish(0, sb_capabilities(state), NULL);
    }
    char st[PATH_MAX];
    if (!state) { default_state(workspace, st, sizeof(st)); state = st; }
    SbStore *s = sb_open(workspace, state, err, sizeof(err));
    if (!s) return fail_json(err);
    int rc = 1;
    json_object *report = NULL;
    if (!strcmp(cmd, "checkpoint")) {
        char id[SB_ID_MAX];
        rc = sb_checkpoint(s, i < argc ? argv[i] : "manual", actor, id, &report, err, sizeof(err));
    } else if (!strcmp(cmd, "list")) {
        report = sb_list(s);
        rc = 0;
    } else if (!strcmp(cmd, "diff") && i < argc) {
        const char *from = argv[i++], *to = NULL;
        bool text = false;
        for (; i < argc; ++i) { if (!strcmp(argv[i], "--text")) text = true; else to = argv[i]; }
        report = sb_diff(s, from, to, text, err, sizeof(err));
        rc = report ? 0 : -1;
    } else if (!strcmp(cmd, "rollback") && i < argc) {
        rc = sb_rollback(s, argv[i], actor, &report, err, sizeof(err));
    } else if (!strcmp(cmd, "revert") && i < argc) {
        bool force = i + 1 < argc && !strcmp(argv[i + 1], "--force");
        rc = sb_action_revert(s, argv[i], force, actor, &report, err, sizeof(err));
    } else if (!strcmp(cmd, "import") && i < argc) {
        rc = sb_import(s, argv[i], actor, &report, err, sizeof(err));
    } else if (!strcmp(cmd, "review")) {
        report = sb_review(s, err, sizeof(err));
        rc = report ? 0 : -1;
    } else if (!strcmp(cmd, "apply") || !strcmp(cmd, "reject")) {
        bool force = false;
        json_object *paths = paths_from(argc, argv, i, &force);
        rc = !strcmp(cmd, "apply") ? sb_apply(s, paths, force, actor, &report, err, sizeof(err))
                                   : sb_reject(s, paths, actor, &report, err, sizeof(err));
        if (paths) json_object_put(paths);
    } else if (!strcmp(cmd, "gc")) {
        for (; i + 1 < argc; i += 2) if (!strcmp(argv[i], "--keep")) sb_set_retention(s, atoi(argv[i + 1]));
        report = sb_gc(s);
        rc = 0;
    } else if (!strcmp(cmd, "exec")) {
        SbPolicy policy;
        sb_policy_defaults(&policy);
        for (; i < argc && strcmp(argv[i], "--"); ++i) {
            if (!strcmp(argv[i], "--network")) policy.allow_network = true;
            else if (!strcmp(argv[i], "--no-isolation")) policy.enabled = false;
            else if (!strcmp(argv[i], "--require-isolation")) policy.require_isolation = true;
            else if (!strcmp(argv[i], "--timeout") && i + 1 < argc) policy.timeout_ms = atoi(argv[++i]);
            else if (!strcmp(argv[i], "--read") && i + 1 < argc && policy.read_path_count < SB_MAX_PATTERNS)
                policy.read_paths[policy.read_path_count++] = argv[++i];
            else if (!strcmp(argv[i], "--allow") && i + 1 < argc && policy.allow_command_count < SB_MAX_PATTERNS)
                policy.allow_commands[policy.allow_command_count++] = argv[++i];
            else if (!strcmp(argv[i], "--deny") && i + 1 < argc && policy.deny_command_count < SB_MAX_PATTERNS)
                policy.deny_commands[policy.deny_command_count++] = argv[++i];
        }
        if (i >= argc - 1) { sb_close(s); return usage(); }
        SbExecResult result;
        rc = sb_exec(s, &policy, (const char *const *)&argv[i + 1], actor, &result, err, sizeof(err));
        report = json_object_new_object();
        json_object_object_add(report, "action", json_object_new_string(result.action_id));
        json_object_object_add(report, "exit_code", json_object_new_int(result.exit_code));
        if (result.signal) json_object_object_add(report, "signal", json_object_new_int(result.signal));
        json_object_object_add(report, "timed_out", json_object_new_boolean(result.timed_out));
        json_object_object_add(report, "duration_ms", json_object_new_int64(result.duration_ms));
        json_object_object_add(report, "stdout", json_object_new_string(result.out ? result.out : ""));
        json_object_object_add(report, "stderr", json_object_new_string(result.err ? result.err : ""));
        if (result.isolation) json_object_object_add(report, "isolation", json_object_get(result.isolation));
        sb_exec_result_free(&result);
    } else {
        sb_close(s);
        return usage();
    }
    sb_close(s);
    return finish(rc, report, err);
}
