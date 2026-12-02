/* Isolation primitives of the shared execution library (spec §13.2):
 * Landlock rulesets, the seccomp filter and host capability probes.
 * Moved here from the MCP launcher, which now uses them too.
 */
#include "sb_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/landlock.h>
#include <linux/seccomp.h>
#include <sched.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__x86_64__)
#define SB_AUDIT_ARCH AUDIT_ARCH_X86_64
#elif defined(__i386__)
#define SB_AUDIT_ARCH AUDIT_ARCH_I386
#elif defined(__aarch64__)
#define SB_AUDIT_ARCH AUDIT_ARCH_AARCH64
#elif defined(__arm__)
#define SB_AUDIT_ARCH AUDIT_ARCH_ARM
#elif defined(__riscv) && __riscv_xlen == 64
#define SB_AUDIT_ARCH AUDIT_ARCH_RISCV64
#elif defined(__powerpc64__) && defined(__LITTLE_ENDIAN__)
#define SB_AUDIT_ARCH AUDIT_ARCH_PPC64LE
#elif defined(__powerpc64__)
#define SB_AUDIT_ARCH AUDIT_ARCH_PPC64
#elif defined(__s390x__)
#define SB_AUDIT_ARCH AUDIT_ARCH_S390X
#endif

#define SB_MAX_RULES 512

/* ------------------------------------------------------------------ Landlock */

typedef struct { char path[PATH_MAX]; unsigned access; } SbRule;

struct SbLandlock {
    SbRule *rules;
    size_t count;
};

int sb_landlock_abi(void) {
#ifdef SYS_landlock_create_ruleset
    int abi = (int)syscall(SYS_landlock_create_ruleset, NULL, 0, LANDLOCK_CREATE_RULESET_VERSION);
    return abi > 0 ? abi : 0;
#else
    return 0;
#endif
}

SbLandlock *sb_landlock_new(void) {
    SbLandlock *l = calloc(1, sizeof(*l));
    if (l) l->rules = calloc(SB_MAX_RULES, sizeof(*l->rules));
    if (l && !l->rules) { free(l); return NULL; }
    return l;
}

void sb_landlock_free(SbLandlock *rules) {
    if (!rules) return;
    free(rules->rules);
    free(rules);
}

static int add_resolved(SbLandlock *l, const char *resolved, unsigned access) {
    for (size_t i = 0; i < l->count; ++i)
        if (!strcmp(l->rules[i].path, resolved)) { l->rules[i].access |= access; return 0; }
    if (l->count >= SB_MAX_RULES) { errno = ENOSPC; return -1; }
    if (strlen(resolved) >= PATH_MAX) { errno = ENAMETOOLONG; return -1; }
    (void)snprintf(l->rules[l->count].path, PATH_MAX, "%s", resolved);
    l->rules[l->count++].access = access;
    return 0;
}

int sb_landlock_allow(SbLandlock *l, const char *path, unsigned access, bool optional) {
    char resolved[PATH_MAX];
    struct stat st;
    if (!path || !*path || !realpath(path, resolved) || stat(resolved, &st) != 0) {
        if (optional) return 0;
        if (!errno) errno = ENOENT;
        return -1;
    }
    if (!S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode) && !S_ISCHR(st.st_mode)) return 0;
    /* Landlock does not restrict path lookup, so ancestors need no rights: they stay unlistable. */
    return add_resolved(l, resolved, access);
}

int sb_landlock_allow_system(SbLandlock *l) {
    static const char *const dirs[] = {"/usr", "/bin", "/sbin", "/lib", "/lib64", "/lib32", "/libx32",
                                       "/etc/ssl/certs", "/usr/share/ca-certificates", "/etc/alternatives", NULL};
    for (size_t i = 0; dirs[i]; ++i)
        if (sb_landlock_allow(l, dirs[i], SB_ACCESS_READ | SB_ACCESS_EXEC, true) != 0) return -1;
    static const char *const files[] = {"/etc/ld.so.cache", "/etc/ld.so.preload", "/etc/passwd", "/etc/group",
                                        "/etc/nsswitch.conf", "/etc/hosts", "/etc/resolv.conf", "/etc/localtime",
                                        "/dev/urandom", "/dev/random", "/dev/zero", "/dev/null", NULL};
    for (size_t i = 0; files[i]; ++i)
        if (sb_landlock_allow(l, files[i], SB_ACCESS_READ, true) != 0) return -1;
    return 0;
}

#if defined(SYS_landlock_create_ruleset) && defined(SYS_landlock_add_rule) && defined(SYS_landlock_restrict_self)
static uint64_t landlock_write_access(int abi) {
    uint64_t write = LANDLOCK_ACCESS_FS_WRITE_FILE | LANDLOCK_ACCESS_FS_REMOVE_DIR | LANDLOCK_ACCESS_FS_REMOVE_FILE |
        LANDLOCK_ACCESS_FS_MAKE_CHAR | LANDLOCK_ACCESS_FS_MAKE_DIR | LANDLOCK_ACCESS_FS_MAKE_REG |
        LANDLOCK_ACCESS_FS_MAKE_SOCK | LANDLOCK_ACCESS_FS_MAKE_FIFO | LANDLOCK_ACCESS_FS_MAKE_BLOCK |
        LANDLOCK_ACCESS_FS_MAKE_SYM;
    if (abi >= 2) write |= LANDLOCK_ACCESS_FS_REFER;
#ifdef LANDLOCK_ACCESS_FS_TRUNCATE
    if (abi >= 3) write |= LANDLOCK_ACCESS_FS_TRUNCATE;
#endif
#ifdef LANDLOCK_ACCESS_FS_IOCTL_DEV
    if (abi >= 5) write |= LANDLOCK_ACCESS_FS_IOCTL_DEV;
#endif
    return write;
}
#endif

int sb_landlock_build(SbLandlock *l) {
#if defined(SYS_landlock_create_ruleset) && defined(SYS_landlock_add_rule) && defined(SYS_landlock_restrict_self)
    int abi = sb_landlock_abi();
    if (abi < 1) { errno = ENOSYS; return -1; }
    uint64_t read_dir = LANDLOCK_ACCESS_FS_READ_DIR, read_file = LANDLOCK_ACCESS_FS_READ_FILE,
             execute = LANDLOCK_ACCESS_FS_EXECUTE, write = landlock_write_access(abi);
    uint64_t handled = read_dir | read_file | execute | write;
    struct landlock_ruleset_attr attr = {.handled_access_fs = handled};
    int ruleset = (int)syscall(SYS_landlock_create_ruleset, &attr, sizeof(attr), 0);
    if (ruleset < 0) return -1;
    for (size_t i = 0; i < l->count; ++i) {
        struct stat st;
        if (stat(l->rules[i].path, &st) != 0) continue;
        unsigned a = l->rules[i].access;
        uint64_t allowed = 0;
        if (a & SB_ACCESS_WRITE) allowed = handled;
        else {
            if (a & SB_ACCESS_TRAVERSE) allowed |= read_dir;
            if (a & SB_ACCESS_READ) allowed |= read_file | (S_ISDIR(st.st_mode) ? read_dir : 0);
            if (a & SB_ACCESS_EXEC) allowed |= execute;
        }
        if (!S_ISDIR(st.st_mode)) {
            /* only file rights apply beneath a file */
            uint64_t file_rights = read_file | execute | LANDLOCK_ACCESS_FS_WRITE_FILE;
#ifdef LANDLOCK_ACCESS_FS_TRUNCATE
            if (abi >= 3) file_rights |= LANDLOCK_ACCESS_FS_TRUNCATE;
#endif
#ifdef LANDLOCK_ACCESS_FS_IOCTL_DEV
            if (abi >= 5) file_rights |= LANDLOCK_ACCESS_FS_IOCTL_DEV;
#endif
            allowed &= file_rights;
            if (!strcmp(l->rules[i].path, "/dev/null")) allowed |= LANDLOCK_ACCESS_FS_WRITE_FILE;
        }
        if (!allowed) continue;
        int pathfd = open(l->rules[i].path, O_PATH | O_CLOEXEC);
        if (pathfd < 0) { int e = errno; close(ruleset); errno = e; return -1; }
        struct landlock_path_beneath_attr beneath = {.allowed_access = allowed & handled, .parent_fd = pathfd};
        int rc = (int)syscall(SYS_landlock_add_rule, ruleset, LANDLOCK_RULE_PATH_BENEATH, &beneath, 0);
        int e = errno;
        close(pathfd);
        if (rc < 0) { close(ruleset); errno = e; return -1; }
    }
    return ruleset;
#else
    (void)l;
    errno = ENOSYS;
    return -1;
#endif
}

int sb_landlock_add_read(int ruleset_fd, const char *path) {
#ifdef SYS_landlock_add_rule
    int pathfd = open(path, O_PATH | O_CLOEXEC);
    if (pathfd < 0) return -1;
    struct landlock_path_beneath_attr beneath = {
        .allowed_access = LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_READ_DIR, .parent_fd = pathfd};
    int rc = (int)syscall(SYS_landlock_add_rule, ruleset_fd, LANDLOCK_RULE_PATH_BENEATH, &beneath, 0);
    close(pathfd);
    return rc;
#else
    (void)ruleset_fd; (void)path;
    errno = ENOSYS;
    return -1;
#endif
}

int sb_landlock_enforce(int ruleset_fd) {
#ifdef SYS_landlock_restrict_self
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) return -1;
    return (int)syscall(SYS_landlock_restrict_self, ruleset_fd, 0);
#else
    (void)ruleset_fd;
    errno = ENOSYS;
    return -1;
#endif
}

/* ------------------------------------------------------------------ seccomp */

int sb_seccomp_apply(bool block_network) {
#ifdef SYS_seccomp
    struct sock_filter f[160];
    unsigned short n = 0;
#define SB_EMIT(x) (f[n++] = (struct sock_filter)x)
#define SB_DENY_ERRNO BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | (EPERM & SECCOMP_RET_DATA))
#define SB_DENY(nr) do { SB_EMIT(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (nr), 0, 1)); SB_EMIT(SB_DENY_ERRNO); } while (0)
#ifdef SB_AUDIT_ARCH
    SB_EMIT(BPF_STMT(BPF_LD | BPF_W | BPF_ABS, (unsigned int)offsetof(struct seccomp_data, arch)));
    SB_EMIT(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SB_AUDIT_ARCH, 1, 0));
    SB_EMIT(BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS));
#endif
    SB_EMIT(BPF_STMT(BPF_LD | BPF_W | BPF_ABS, (unsigned int)offsetof(struct seccomp_data, nr)));
#if defined(__x86_64__) && defined(__X32_SYSCALL_BIT)
    SB_EMIT(BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, __X32_SYSCALL_BIT, 0, 1));
    SB_EMIT(SB_DENY_ERRNO);
#endif
    if (block_network) {
        /* AF_UNIX socketpairs stay (multi-process programs need them); IP sockets do not. */
#ifdef __NR_socket
        SB_EMIT(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_socket, 0, 4));
        SB_EMIT(BPF_STMT(BPF_LD | BPF_W | BPF_ABS, (unsigned int)offsetof(struct seccomp_data, args)));
        SB_EMIT(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AF_UNIX, 1, 0));
        SB_EMIT(SB_DENY_ERRNO);
        SB_EMIT(BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW));
#endif
#ifdef __NR_socketpair
        SB_EMIT(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_socketpair, 0, 4));
        SB_EMIT(BPF_STMT(BPF_LD | BPF_W | BPF_ABS, (unsigned int)offsetof(struct seccomp_data, args)));
        SB_EMIT(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AF_UNIX, 1, 0));
        SB_EMIT(SB_DENY_ERRNO);
        SB_EMIT(BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW));
#endif
#ifdef __NR_connect
        SB_DENY(__NR_connect);
#endif
#ifdef __NR_bind
        SB_DENY(__NR_bind);
#endif
#ifdef __NR_listen
        SB_DENY(__NR_listen);
#endif
#ifdef __NR_accept
        SB_DENY(__NR_accept);
#endif
#ifdef __NR_accept4
        SB_DENY(__NR_accept4);
#endif
#ifdef __NR_socketcall
        SB_DENY(__NR_socketcall);
#endif
        /* io_uring can submit socket operations indirectly */
#ifdef __NR_io_uring_setup
        SB_DENY(__NR_io_uring_setup);
#endif
#ifdef __NR_io_uring_enter
        SB_DENY(__NR_io_uring_enter);
#endif
#ifdef __NR_io_uring_register
        SB_DENY(__NR_io_uring_register);
#endif
    }
#ifdef __NR_ptrace
    SB_DENY(__NR_ptrace);
#endif
#ifdef __NR_mount
    SB_DENY(__NR_mount);
#endif
#ifdef __NR_umount2
    SB_DENY(__NR_umount2);
#endif
#ifdef __NR_pivot_root
    SB_DENY(__NR_pivot_root);
#endif
#ifdef __NR_setns
    SB_DENY(__NR_setns);
#endif
#ifdef __NR_unshare
    SB_DENY(__NR_unshare);
#endif
#ifdef __NR_bpf
    SB_DENY(__NR_bpf);
#endif
#ifdef __NR_kexec_load
    SB_DENY(__NR_kexec_load);
#endif
#ifdef __NR_init_module
    SB_DENY(__NR_init_module);
#endif
#ifdef __NR_finit_module
    SB_DENY(__NR_finit_module);
#endif
#ifdef __NR_delete_module
    SB_DENY(__NR_delete_module);
#endif
#ifdef __NR_reboot
    SB_DENY(__NR_reboot);
#endif
#ifdef __NR_swapon
    SB_DENY(__NR_swapon);
#endif
#ifdef __NR_swapoff
    SB_DENY(__NR_swapoff);
#endif
#ifdef __NR_perf_event_open
    SB_DENY(__NR_perf_event_open);
#endif
#ifdef __NR_process_vm_writev
    SB_DENY(__NR_process_vm_writev);
#endif
#ifdef __NR_open_by_handle_at
    SB_DENY(__NR_open_by_handle_at);
#endif
    SB_EMIT(BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW));
#undef SB_DENY
#undef SB_DENY_ERRNO
#undef SB_EMIT
    struct sock_fprog prog = {.len = n, .filter = f};
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) return -1;
    return prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog);
#else
    (void)block_network;
    errno = ENOSYS;
    return -1;
#endif
}

/* ------------------------------------------------------------------ probes */

static int probe_userns(void) {
    pid_t pid = fork();
    if (pid < 0) return 0;
    if (pid == 0) _exit(unshare(CLONE_NEWUSER | CLONE_NEWNS | CLONE_NEWPID | CLONE_NEWNET) == 0 ? 0 : 1);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

/* The writable cgroup directory a sandbox would use, or "" (v2 delegated, else v1 memory). */
void sb_cgroup_detect(const char *configured, char *out, size_t out_size, bool *v2) {
    out[0] = '\0';
    *v2 = access("/sys/fs/cgroup/cgroup.controllers", F_OK) == 0;
    char base[PATH_MAX] = "";
    if (configured && *configured) (void)snprintf(base, sizeof(base), "%s", configured);
    else {
        FILE *f = fopen("/proc/self/cgroup", "re");
        char line[1024];
        while (f && fgets(line, sizeof(line), f)) {
            line[strcspn(line, "\n")] = '\0';
            char *first = strchr(line, ':'), *second = first ? strchr(first + 1, ':') : NULL;
            if (!second) continue;
            *second = '\0';
            const char *controllers = first + 1, *path = second + 1;
            if (*v2 && !strcmp(line, "0") && !*controllers) { (void)snprintf(base, sizeof(base), "/sys/fs/cgroup%s", path); break; }
            if (!*v2 && strstr(controllers, "memory")) { (void)snprintf(base, sizeof(base), "/sys/fs/cgroup/memory%s", path); break; }
        }
        if (f) fclose(f);
    }
    if (!base[0]) return;
    char probe[PATH_MAX + 32];
    (void)snprintf(probe, sizeof(probe), "%s/asgend-probe-%d", base, (int)getpid());
    if (mkdir(probe, 0700) == 0) { (void)rmdir(probe); (void)snprintf(out, out_size, "%s", base); }
}

json_object *sb_capabilities(const char *state_dir) {
    json_object *o = json_object_new_object();
    bool reflink = false;
    if (state_dir) {
        char err[256];
        char ws[PATH_MAX + 16];
        (void)snprintf(ws, sizeof(ws), "%s/.probe-ws", state_dir);
        char st[PATH_MAX + 16];
        (void)snprintf(st, sizeof(st), "%s/.probe-state", state_dir);
        SbStore *s = sb_open(ws, st, err, sizeof(err));
        if (s) { reflink = s->reflink; sb_close(s); }
        (void)rmdir(ws);
        const char *sub[] = {"objects", "checkpoints", "actions", "tmp"};
        for (size_t i = 0; i < 4; ++i) { char p[PATH_MAX + 64]; (void)snprintf(p, sizeof(p), "%s/%s", st, sub[i]); (void)rmdir(p); }
        char lock[PATH_MAX + 32];
        (void)snprintf(lock, sizeof(lock), "%s/lock", st);
        (void)unlink(lock);
        (void)rmdir(st);
    }
    json_object_object_add(o, "backend", json_object_new_string(reflink ? "reflink" : "objects"));
    json_object_object_add(o, "userns", json_object_new_boolean(probe_userns()));
    json_object_object_add(o, "landlock_abi", json_object_new_int(sb_landlock_abi()));
    json_object_object_add(o, "seccomp", json_object_new_boolean(prctl(PR_GET_SECCOMP, 0, 0, 0, 0) >= 0));
    char cg[PATH_MAX];
    bool v2 = false;
    sb_cgroup_detect(NULL, cg, sizeof(cg), &v2);
    json_object_object_add(o, "cgroup", json_object_new_string(cg[0] ? (v2 ? "v2" : "v1") : "unavailable"));
    return o;
}
