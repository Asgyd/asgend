/* Isolated command execution in a sandbox workspace (spec §13.2).
 *
 * Order: policy check (audited) -> action begin (checkpoint) -> fork.
 * Child: new process group, wait for the parent to place it in a cgroup,
 * unshare user/mount/PID/IPC/UTS (+network when not allowed) namespaces,
 * map its own uid/gid, fork the namespace's init, which sets rlimits,
 * enters the workspace, enforces Landlock (prepared by the parent) and
 * seccomp, and execs. Everything between fork and exec is async-signal-safe:
 * strings, the environment and the Landlock ruleset are prepared before fork.
 * The child reports the layers it applied (or the step that failed) over a
 * close-on-exec pipe.
 * Parent: captures stdout/stderr (bounded), enforces the timeout by killing
 * the process group, then ends the action (checkpoint, touched paths).
 */
#include "sb_internal.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define SB_ASAN 1
#endif
#endif
#if defined(__SANITIZE_ADDRESS__) && !defined(SB_ASAN)
#define SB_ASAN 1
#endif

void sb_policy_defaults(SbPolicy *p) {
    memset(p, 0, sizeof(*p));
    p->enabled = true;
    p->require_isolation = false;
    p->allow_network = false;
    p->cpu_seconds = 60;
    p->memory_mb = 1024;
    p->file_size_mb = 256;
    p->open_files = 256;
    p->max_processes = 128;
    p->timeout_ms = 60000;
    p->output_limit = 64 * 1024;
}

void sb_exec_result_free(SbExecResult *r) {
    if (!r) return;
    free(r->out);
    free(r->err);
    if (r->isolation) json_object_put(r->isolation);
    memset(r, 0, sizeof(*r));
}

static bool command_matches(const char *pattern, const char *argv0, const char *resolved) {
    const char *base = strrchr(argv0, '/');
    base = base ? base + 1 : argv0;
    return fnmatch(pattern, argv0, 0) == 0 || fnmatch(pattern, base, 0) == 0 ||
           (resolved && fnmatch(pattern, resolved, 0) == 0);
}

static bool resolve_command(const char *cmd, const char *workspace, char *out, size_t out_size) {
    if (strchr(cmd, '/')) {
        if (cmd[0] == '/') (void)snprintf(out, out_size, "%s", cmd);
        else (void)snprintf(out, out_size, "%s/%s", workspace, cmd);
        return access(out, X_OK) == 0;
    }
    static const char *const dirs[] = {"/usr/local/bin", "/usr/bin", "/bin", "/usr/local/sbin", "/usr/sbin", "/sbin", NULL};
    for (size_t i = 0; dirs[i]; ++i) {
        (void)snprintf(out, out_size, "%s/%s", dirs[i], cmd);
        struct stat st;
        if (stat(out, &st) == 0 && S_ISREG(st.st_mode) && access(out, X_OK) == 0) return true;
    }
    out[0] = '\0';
    return false;
}

static char *join_argv(const char *const argv[]) {
    size_t len = 1;
    for (size_t i = 0; argv[i]; ++i) len += strlen(argv[i]) + 1;
    char *s = malloc(len);
    if (!s) return NULL;
    s[0] = '\0';
    for (size_t i = 0; argv[i]; ++i) { if (i) strcat(s, " "); strcat(s, argv[i]); }
    return s;
}

int sb_policy_check_command(SbStore *store, const SbPolicy *policy, const char *const argv[],
                            const char *actor, char *err, size_t err_size) {
    if (!argv || !argv[0] || !*argv[0]) { sb_err(err, err_size, "empty command"); return -1; }
    char resolved[PATH_MAX];
    bool found = resolve_command(argv[0], store->workspace, resolved, sizeof(resolved));
    char *line = join_argv(argv);
    const char *reason = NULL;
    for (size_t i = 0; !reason && i < policy->deny_command_count; ++i)
        if (command_matches(policy->deny_commands[i], argv[0], found ? resolved : NULL)) reason = "denied by the command policy";
    if (!reason && policy->allow_command_count) {
        bool allowed = false;
        for (size_t i = 0; !allowed && i < policy->allow_command_count; ++i)
            allowed = command_matches(policy->allow_commands[i], argv[0], found ? resolved : NULL);
        if (!allowed) reason = "not in the allowed commands";
    }
    if (!reason && !found) reason = "command not found";
    sb_audit(store, actor, reason ? "deny" : "allow", "command", line ? line : argv[0], reason);
    if (reason) sb_err(err, err_size, "%s: %s", argv[0], reason);
    free(line);
    return reason ? -1 : 0;
}

/* ------------------------------------------------------------------ cgroups */

typedef struct {
    char dir[PATH_MAX + 96];
    bool v2;
} SbCgroup;

static int write_text(const char *dir, const char *file, const char *value) {
    char path[PATH_MAX + 256];
    (void)snprintf(path, sizeof(path), "%s/%s", dir, file);
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = write(fd, value, strlen(value));
    close(fd);
    return n == (ssize_t)strlen(value) ? 0 : -1;
}

static bool cgroup_create(const SbPolicy *p, const char *action_id, SbCgroup *cg) {
    char base[PATH_MAX];
    sb_cgroup_detect(p->cgroup_parent, base, sizeof(base), &cg->v2);
    if (!base[0]) return false;
    (void)snprintf(cg->dir, sizeof(cg->dir), "%.4000s/asgend-%d-%.31s", base, (int)getpid(), action_id);
    if (mkdir(cg->dir, 0700) != 0) { cg->dir[0] = '\0'; return false; }
    char value[64];
    if (p->memory_mb > 0) {
        (void)snprintf(value, sizeof(value), "%lld", (long long)p->memory_mb * 1024 * 1024);
        (void)write_text(cg->dir, cg->v2 ? "memory.max" : "memory.limit_in_bytes", value);
    }
    if (cg->v2 && p->max_processes > 0) {
        (void)snprintf(value, sizeof(value), "%d", p->max_processes);
        (void)write_text(cg->dir, "pids.max", value);
    }
    return true;
}

static void cgroup_attach(const SbCgroup *cg, pid_t pid) {
    char value[32];
    (void)snprintf(value, sizeof(value), "%d", (int)pid);
    (void)write_text(cg->dir, "cgroup.procs", value);
}

static void cgroup_destroy(SbCgroup *cg) {
    if (!cg->dir[0]) return;
    if (cg->v2) (void)write_text(cg->dir, "cgroup.kill", "1");
    for (int i = 0; i < 50 && rmdir(cg->dir) != 0 && errno == EBUSY; ++i) usleep(10000);
    cg->dir[0] = '\0';
}

/* ------------------------------------------------------------------ child */

typedef struct {
    const SbPolicy *policy;
    const char *workspace;
    const char *path;            /* resolved executable */
    char *const *argv;
    char *const *envp;
    int ruleset;                 /* Landlock, -1: none */
    int report_fd, go_fd, out_fd, err_fd;
    bool namespaces;
    char uid_map[64], gid_map[64];
} ChildSpec;

static void report(int fd, const char *text) {
    size_t n = 0;
    while (text[n]) ++n;
    ssize_t rc = write(fd, text, n);
    (void)rc;
}

/* "Efail:<step>:<errno digits>" then exit 127. */
static void fail(int fd, const char *step) {
    int e = errno;
    char buf[96];
    size_t n = 0;
    const char *prefix = "E";
    while (*prefix && n < sizeof(buf) - 1) buf[n++] = *prefix++;
    while (*step && n < sizeof(buf) - 16) buf[n++] = *step++;
    buf[n++] = ':';
    char digits[12];
    int d = 0;
    do { digits[d++] = (char)('0' + e % 10); e /= 10; } while (e && d < 11);
    while (d) buf[n++] = digits[--d];
    buf[n++] = ';';
    buf[n] = '\0';
    report(fd, buf);
    _exit(127);
}

static int write_file(const char *path, const char *value) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    size_t n = 0;
    while (value[n]) ++n;
    ssize_t rc = write(fd, value, n);
    close(fd);
    return rc == (ssize_t)n ? 0 : -1;
}

static void set_limit(int resource, rlim_t value) {
    struct rlimit lim = {value, value};
    (void)setrlimit(resource, &lim);
}

/* The namespace's init (or the only child without namespaces): restrict and exec. */
static void exec_child(const ChildSpec *c) {
    const SbPolicy *p = c->policy;
    (void)prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0);
    if (c->namespaces) {
        if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) == 0) report(c->report_fd, "m");
        /* the namespace's own /proc: host processes become invisible (best effort: some containers lock /proc) */
        if (mount("proc", "/proc", "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) == 0) {
            report(c->report_fd, "P");
            if (c->ruleset >= 0) (void)sb_landlock_add_read(c->ruleset, "/proc");   /* only this namespace's processes */
        }
    }
    if (p->cpu_seconds > 0) { struct rlimit lim = {(rlim_t)p->cpu_seconds, (rlim_t)p->cpu_seconds + 1}; (void)setrlimit(RLIMIT_CPU, &lim); }
#ifndef SB_ASAN
    if (p->memory_mb > 0) set_limit(RLIMIT_AS, (rlim_t)p->memory_mb * 1024 * 1024);
#endif
    if (p->file_size_mb > 0) set_limit(RLIMIT_FSIZE, (rlim_t)p->file_size_mb * 1024 * 1024);
    if (p->open_files > 0) set_limit(RLIMIT_NOFILE, (rlim_t)p->open_files);
    set_limit(RLIMIT_CORE, 0);
    report(c->report_fd, "r");
    if (chdir(c->workspace) != 0) fail(c->report_fd, "chdir");
    if (c->ruleset >= 0) {
        if (sb_landlock_enforce(c->ruleset) != 0) {
            if (p->require_isolation) fail(c->report_fd, "landlock");
        } else report(c->report_fd, "l");
        close(c->ruleset);
    }
    if (p->enabled) {
        if (sb_seccomp_apply(!p->allow_network) != 0) {
            if (p->require_isolation) fail(c->report_fd, "seccomp");
        } else report(c->report_fd, "s");
    }
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) fail(c->report_fd, "no_new_privs");
    int devnull = open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (devnull < 0 || dup2(devnull, STDIN_FILENO) < 0 || dup2(c->out_fd, STDOUT_FILENO) < 0 ||
        dup2(c->err_fd, STDERR_FILENO) < 0) fail(c->report_fd, "stdio");
    report(c->report_fd, "x");
    execve(c->path, c->argv, c->envp);
    fail(c->report_fd, "exec");
}

static void child_main(const ChildSpec *c) {
    (void)setpgid(0, 0);
    char go;
    while (read(c->go_fd, &go, 1) < 0 && errno == EINTR) {}
    close(c->go_fd);
    bool ns = false;
    if (c->namespaces) {
        int flags = CLONE_NEWUSER | CLONE_NEWNS | CLONE_NEWPID | CLONE_NEWIPC | CLONE_NEWUTS;
        if (!c->policy->allow_network) flags |= CLONE_NEWNET;
        if (unshare(flags) == 0) {
            ns = true;
            if (write_file("/proc/self/setgroups", "deny") != 0 || write_file("/proc/self/uid_map", c->uid_map) != 0 ||
                write_file("/proc/self/gid_map", c->gid_map) != 0) fail(c->report_fd, "idmap");
            report(c->report_fd, c->policy->allow_network ? "u" : "un");
        } else if (c->policy->require_isolation) fail(c->report_fd, "unshare");
    }
    if (!ns) { ChildSpec copy = *c; copy.namespaces = false; exec_child(&copy); }
    pid_t init = fork();
    if (init < 0) fail(c->report_fd, "fork");
    if (init == 0) { report(c->report_fd, "p"); exec_child(c); }
    close(c->report_fd);
    close(c->out_fd);
    close(c->err_fd);
    int status = 0;
    while (waitpid(init, &status, 0) < 0 && errno == EINTR) {}
    if (WIFSIGNALED(status)) {
        /* die the same way, so the parent sees the signal */
        signal(WTERMSIG(status), SIG_DFL);
        kill(getpid(), WTERMSIG(status));
        _exit(128 + WTERMSIG(status));
    }
    _exit(WIFEXITED(status) ? WEXITSTATUS(status) : 127);
}

/* ------------------------------------------------------------------ parent */

typedef struct { char *data; size_t len, cap, limit; bool truncated; } Capture;

static void capture_add(Capture *c, const char *data, size_t n) {
    size_t room = c->limit > c->len ? c->limit - c->len : 0;
    if (n > room) { c->truncated = true; n = room; }
    if (!n) return;
    if (c->len + n + 1 > c->cap) {
        size_t cap = c->cap ? c->cap : 4096;
        while (cap < c->len + n + 1) cap *= 2;
        char *g = realloc(c->data, cap);
        if (!g) { c->truncated = true; return; }
        c->data = g; c->cap = cap;
    }
    memcpy(c->data + c->len, data, n);
    c->len += n;
    c->data[c->len] = '\0';
}

static void rm_tree(const char *path) {
    DIR *d = opendir(path);
    struct dirent *de;
    while (d && (de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char child[PATH_MAX + 256];
        (void)snprintf(child, sizeof(child), "%s/%s", path, de->d_name);
        struct stat st;
        if (lstat(child, &st) == 0 && S_ISDIR(st.st_mode)) { (void)chmod(child, 0700); rm_tree(child); }
        else (void)unlink(child);
    }
    if (d) closedir(d);
    (void)rmdir(path);
}

int sb_exec(SbStore *store, const SbPolicy *policy, const char *const argv[], const char *actor,
            SbExecResult *result, char *err, size_t err_size) {
    memset(result, 0, sizeof(*result));
    result->exit_code = -1;
    if (sb_policy_check_command(store, policy, argv, actor, err, err_size) != 0) return -1;
    char path[PATH_MAX];
    if (!resolve_command(argv[0], store->workspace, path, sizeof(path))) { sb_err(err, err_size, "%s: command not found", argv[0]); return -1; }
    bool userns = false;
    if (policy->enabled) {
        json_object *caps = sb_capabilities(NULL);
        json_object *v = NULL;
        userns = json_object_object_get_ex(caps, "userns", &v) && json_object_get_boolean(v);
        json_object_put(caps);
        if (policy->require_isolation && (!userns || sb_landlock_abi() < 1)) {
            sb_err(err, err_size, "isolation is required but %s is unavailable on this host", userns ? "Landlock" : "user namespaces");
            sb_audit(store, actor, "deny", "isolation", argv[0], "isolation unavailable");
            return -1;
        }
    }
    sb_lock(store);
    char *summary = join_argv(argv);
    int rc = -1;
    if (sb_action_begin(store, "exec", summary, actor, result->action_id, err, err_size) != 0) { free(summary); sb_unlock(store); return -1; }
    char tmpdir[PATH_MAX + 64];
    (void)snprintf(tmpdir, sizeof(tmpdir), "%s/tmp/%s", store->state, result->action_id);
    (void)mkdir(tmpdir, 0700);

    /* everything the child needs, prepared before fork */
    int ruleset = -1;
    if (policy->enabled && sb_landlock_abi() > 0) {
        SbLandlock *rules = sb_landlock_new();
        bool ok = rules && sb_landlock_allow_system(rules) == 0 &&
                  sb_landlock_allow(rules, store->workspace, SB_ACCESS_WRITE, false) == 0 &&
                  sb_landlock_allow(rules, tmpdir, SB_ACCESS_WRITE, false) == 0 &&
                  sb_landlock_allow(rules, path, SB_ACCESS_READ | SB_ACCESS_EXEC, true) == 0;
        for (size_t i = 0; ok && i < policy->read_path_count; ++i)
            ok = sb_landlock_allow(rules, policy->read_paths[i], SB_ACCESS_READ | SB_ACCESS_EXEC, true) == 0;
        if (ok) ruleset = sb_landlock_build(rules);
        sb_landlock_free(rules);
    }
    char env_home[PATH_MAX + 8], env_tmp[PATH_MAX + 80];
    (void)snprintf(env_home, sizeof(env_home), "HOME=%s", store->workspace);
    (void)snprintf(env_tmp, sizeof(env_tmp), "TMPDIR=%s", tmpdir);
    char *envp[] = {"PATH=/usr/local/bin:/usr/bin:/bin", env_home, env_tmp, "LANG=C.UTF-8", "TERM=dumb", NULL};
    size_t argc = 0;
    while (argv[argc]) ++argc;
    char **args = calloc(argc + 1, sizeof(*args));
    for (size_t i = 0; args && i < argc; ++i) args[i] = (char *)argv[i];
    int out_pipe[2] = {-1, -1}, err_pipe[2] = {-1, -1}, rep_pipe[2] = {-1, -1}, go_pipe[2] = {-1, -1};
    if (!args || pipe2(out_pipe, O_CLOEXEC) != 0 || pipe2(err_pipe, O_CLOEXEC) != 0 || pipe2(rep_pipe, O_CLOEXEC) != 0 ||
        pipe2(go_pipe, O_CLOEXEC) != 0) {
        sb_err(err, err_size, "cannot create pipes: %s", strerror(errno));
        goto finish;
    }
    ChildSpec spec = {.policy = policy, .workspace = store->workspace, .path = path, .argv = args, .envp = envp,
                      .ruleset = ruleset, .report_fd = rep_pipe[1], .go_fd = go_pipe[0], .out_fd = out_pipe[1],
                      .err_fd = err_pipe[1], .namespaces = policy->enabled && userns};
    (void)snprintf(spec.uid_map, sizeof(spec.uid_map), "%u %u 1\n", (unsigned)geteuid(), (unsigned)geteuid());
    (void)snprintf(spec.gid_map, sizeof(spec.gid_map), "%u %u 1\n", (unsigned)getegid(), (unsigned)getegid());
    SbCgroup cg = {0};
    bool have_cgroup = policy->enabled && cgroup_create(policy, result->action_id, &cg);
    int64_t t0 = sb_mono_ms();
    pid_t pid = fork();
    if (pid < 0) { sb_err(err, err_size, "fork failed: %s", strerror(errno)); cgroup_destroy(&cg); goto finish; }
    if (pid == 0) {
        close(out_pipe[0]); close(err_pipe[0]); close(rep_pipe[0]); close(go_pipe[1]);
        child_main(&spec);
        _exit(127);
    }
    (void)setpgid(pid, pid);
    close(out_pipe[1]); close(err_pipe[1]); close(rep_pipe[1]); close(go_pipe[0]);
    out_pipe[1] = err_pipe[1] = rep_pipe[1] = go_pipe[0] = -1;
    if (have_cgroup) cgroup_attach(&cg, pid);
    if (write(go_pipe[1], "g", 1) != 1) { /* the child sees EOF and goes on */ }
    close(go_pipe[1]);
    go_pipe[1] = -1;
    if (ruleset >= 0) { close(ruleset); ruleset = -1; }

    Capture out = {.limit = policy->output_limit ? policy->output_limit : 65536};
    Capture errc = {.limit = out.limit};
    Capture rep = {.limit = 4096};
    struct pollfd fds[3] = {{out_pipe[0], POLLIN, 0}, {err_pipe[0], POLLIN, 0}, {rep_pipe[0], POLLIN, 0}};
    Capture *caps[3] = {&out, &errc, &rep};
    int open_fds = 3;
    bool killed = false;
    while (open_fds > 0) {
        int64_t elapsed = sb_mono_ms() - t0;
        int wait_ms = policy->timeout_ms > 0 ? (int)(policy->timeout_ms - elapsed) : 1000;
        if (policy->timeout_ms > 0 && wait_ms <= 0) {
            if (!killed) { (void)kill(-pid, SIGKILL); (void)kill(pid, SIGKILL); killed = true; result->timed_out = true; }
            wait_ms = 200;
        }
        int ready = poll(fds, 3, wait_ms);
        if (ready < 0 && errno == EINTR) continue;
        if (ready <= 0) {
            if (killed && ready == 0) break;   /* descendants holding pipes: give up on them */
            continue;
        }
        for (int i = 0; i < 3; ++i) {
            if (fds[i].fd < 0 || !(fds[i].revents & (POLLIN | POLLHUP | POLLERR))) continue;
            char buf[8192];
            ssize_t n = read(fds[i].fd, buf, sizeof(buf));
            if (n > 0) capture_add(caps[i], buf, (size_t)n);
            else if (n == 0 || errno != EINTR) { close(fds[i].fd); fds[i].fd = -1; --open_fds; }
        }
    }
    for (int i = 0; i < 3; ++i) if (fds[i].fd >= 0) close(fds[i].fd);
    out_pipe[0] = err_pipe[0] = rep_pipe[0] = -1;
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    (void)kill(-pid, SIGKILL);   /* stragglers left in the process group */
    if (have_cgroup) cgroup_destroy(&cg);
    result->duration_ms = (long)(sb_mono_ms() - t0);
    if (WIFEXITED(status)) result->exit_code = WEXITSTATUS(status);
    else if (WIFSIGNALED(status)) { result->signal = WTERMSIG(status); result->exit_code = -1; }
    result->out = out.data ? out.data : strdup("");
    result->err = errc.data ? errc.data : strdup("");
    result->out_truncated = out.truncated;
    result->err_truncated = errc.truncated;

    const char *r = rep.data ? rep.data : "";
    const char *failure = strchr(r, 'E');
    json_object *iso = json_object_new_object();
    json_object_object_add(iso, "enabled", json_object_new_boolean(policy->enabled));
    json_object_object_add(iso, "user_namespace", json_object_new_boolean(strchr(r, 'u') != NULL));
    json_object_object_add(iso, "pid_namespace", json_object_new_boolean(strchr(r, 'p') != NULL));
    json_object_object_add(iso, "network_namespace", json_object_new_boolean(strchr(r, 'n') != NULL));
    json_object_object_add(iso, "mount_namespace", json_object_new_boolean(strchr(r, 'm') != NULL));
    json_object_object_add(iso, "private_proc", json_object_new_boolean(strchr(r, 'P') != NULL));
    json_object_object_add(iso, "landlock", json_object_new_boolean(strchr(r, 'l') != NULL && (!failure || strchr(r, 'l') < failure)));
    json_object_object_add(iso, "seccomp", json_object_new_boolean(strchr(r, 's') != NULL && (!failure || strchr(r, 's') < failure)));
    json_object_object_add(iso, "rlimits", json_object_new_boolean(strchr(r, 'r') != NULL));
    json_object_object_add(iso, "cgroup", json_object_new_boolean(have_cgroup));
    json_object_object_add(iso, "network", json_object_new_boolean(policy->allow_network));
    if (failure) {
        char step[64];
        (void)snprintf(step, sizeof(step), "%.*s", (int)strcspn(failure + 1, ";"), failure + 1);
        json_object_object_add(iso, "failed_step", json_object_new_string(step));
    }
    result->isolation = iso;
    rc = 0;
    if (failure) {
        sb_err(err, err_size, "sandbox setup failed at %s", failure + 1);
        rc = -1;
    }
    free(rep.data);
finish:
    {
        json_object *detail = json_object_new_object();
        json_object *jargv = json_object_new_array();
        for (size_t i = 0; argv[i]; ++i) json_object_array_add(jargv, json_object_new_string(argv[i]));
        json_object_object_add(detail, "argv", jargv);
        json_object_object_add(detail, "exit_code", json_object_new_int(result->exit_code));
        if (result->signal) json_object_object_add(detail, "signal", json_object_new_int(result->signal));
        json_object_object_add(detail, "timed_out", json_object_new_boolean(result->timed_out));
        json_object_object_add(detail, "duration_ms", json_object_new_int64(result->duration_ms));
        if (result->isolation) json_object_object_add(detail, "isolation", json_object_get(result->isolation));
        char end_err[256];
        int status_code = rc == 0 ? (result->exit_code == 0 ? 0 : (result->exit_code > 0 ? result->exit_code : 1)) : 1;
        (void)sb_action_end(store, result->action_id, status_code, detail, NULL, end_err, sizeof(end_err));
        json_object_put(detail);
    }
    if (ruleset >= 0) close(ruleset);
    int fds_all[] = {out_pipe[0], out_pipe[1], err_pipe[0], err_pipe[1], rep_pipe[0], rep_pipe[1], go_pipe[0], go_pipe[1]};
    for (size_t i = 0; i < sizeof(fds_all) / sizeof(fds_all[0]); ++i) if (fds_all[i] >= 0) close(fds_all[i]);
    rm_tree(tmpdir);
    free(args);
    free(summary);
    sb_unlock(store);
    return rc;
}
