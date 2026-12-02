#include "connector.h"
#include "runtime.h"

#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <locale.h>
#include <signal.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>

#include "config_templates.h"
#include "orchestration.h"

static Runtime *signal_runtime = NULL;

static void handle_signal(int signo) {
    if (!signal_runtime) return;
    if (signo == SIGHUP) signal_runtime->reload_requested = 1;
    else signal_runtime->stopping = 1;
}

static void usage(const char *program) {
    fprintf(stderr,
            "Usage: %s [-c config.toml] [--check-config] [--version]\n"
            "       %s --init-config [DIR]   create the configuration tree (default ~/.config/asgend)\n"
            "Without -c the configuration is searched in $ASGEND_CONFIG, $XDG_CONFIG_HOME/asgend/config.toml,\n"
            "~/.config/asgend/config.toml and finally config/config.json (source tree).\n", program, program);
}

/* $XDG_CONFIG_HOME/asgend or ~/.config/asgend. */
static int user_config_dir(char *out, size_t size) {
    const char *xdg = getenv("XDG_CONFIG_HOME");
    const char *home = getenv("HOME");
    int n = xdg && *xdg ? snprintf(out, size, "%s/asgend", xdg)
                        : home && *home ? snprintf(out, size, "%s/.config/asgend", home) : -1;
    return n > 0 && (size_t)n < size ? 0 : -1;
}

/* Search order (DECISIONS D-004). */
static const char *default_config_path(char *buffer, size_t size) {
    const char *env = getenv("ASGEND_CONFIG");
    if (env && *env) return env;
    char dir[AO_MAX_PATH];
    if (user_config_dir(dir, sizeof(dir)) == 0) {
        int n = snprintf(buffer, size, "%s/config.toml", dir);
        if (n > 0 && (size_t)n < size && access(buffer, R_OK) == 0) return buffer;
    }
    return "config/config.json";
}

static int write_new_file(const char *dir, const char *name, const char *content) {
    char path[AO_MAX_PATH];
    int n = snprintf(path, sizeof(path), "%s/%s", dir, name);
    if (n < 0 || (size_t)n >= sizeof(path)) return -1;
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) {
        if (errno == EEXIST) { printf("kept     %s\n", path); return 0; }
        fprintf(stderr, "cannot create %s: %s\n", path, strerror(errno));
        return -1;
    }
    size_t length = strlen(content);
    ssize_t written = write(fd, content, length);
    int rc = written == (ssize_t)length && close(fd) == 0 ? 0 : -1;
    if (rc != 0) fprintf(stderr, "cannot write %s\n", path);
    else printf("created  %s\n", path);
    return rc;
}

/* Create the §3 directory tree and default files; existing files are kept. */
static int init_config(const char *requested_dir) {
    char dir[AO_MAX_PATH];
    if (requested_dir) (void)snprintf(dir, sizeof(dir), "%s", requested_dir);
    else if (user_config_dir(dir, sizeof(dir)) != 0) { fprintf(stderr, "cannot determine the configuration directory\n"); return 1; }
    static const char *const subdirs[] = {"", "nodes", "system_prompts", "skills", "mcp", "connectors",
                                          "knowledge", "instructions", "state"};
    for (size_t i = 0; i < sizeof(subdirs) / sizeof(subdirs[0]); ++i) {
        char path[AO_MAX_PATH];
        int n = snprintf(path, sizeof(path), "%s/%s", dir, subdirs[i]);
        if (n < 0 || (size_t)n >= sizeof(path) || path_mkdirs(path, 0700) != 0) {
            fprintf(stderr, "cannot create %s: %s\n", path, strerror(errno));
            return 1;
        }
    }
    if (write_new_file(dir, "config.toml", TEMPLATE_CONFIG_TOML) != 0 ||
        write_new_file(dir, "nodes/models.toml", TEMPLATE_MODELS_TOML) != 0) return 1;
    char instructions[AO_MAX_PATH], seed_err[512] = {0};
    if (snprintf(instructions, sizeof(instructions), "%s/instructions", dir) >= (int)sizeof(instructions) ||
        instructions_seed_dir(instructions, seed_err, sizeof(seed_err)) != 0) {
        fprintf(stderr, "cannot seed instructions: %s\n", seed_err);
        return 1;
    }
    printf("seeded   %s (existing files kept)\n", instructions);
    printf("Configuration ready: %s/config.toml\n", dir);
    return 0;
}

int main(int argc, char **argv) {
    /* MCP sandbox/environment setup runs in a fresh single-threaded image,
       not in the post-fork child of the multithreaded service. */
    if (argc == 2 && strcmp(argv[1], "--mcp-launcher") == 0)
        return mcp_launcher_main(3);
    (void)setlocale(LC_CTYPE, "");
    if (argc >= 2 && strcmp(argv[1], "--init-config") == 0) return init_config(argc >= 3 ? argv[2] : NULL);
    char default_path[AO_MAX_PATH];
    const char *config_path = default_config_path(default_path, sizeof(default_path));
    bool check_only = false;
    static const struct option long_options[] = {
        {"config", required_argument, NULL, 'c'},
        {"check-config", no_argument, NULL, 'k'},
        {"version", no_argument, NULL, 'v'},
        {"help", no_argument, NULL, 'h'},
        {NULL, 0, NULL, 0}
    };
    int opt;
    while ((opt = getopt_long(argc, argv, "c:kvh", long_options, NULL)) != -1) {
        switch (opt) {
            case 'c': config_path = optarg; break;
            case 'k': check_only = true; break;
            case 'v': puts("agent-orchestrator-c " AGEND_VERSION); return 0;
            case 'h': usage(argv[0]); return 0;
            default: usage(argv[0]); return 2;
        }
    }
    /* Runtime contains fixed-size registries and is too large for the default
       8 MiB process stack on some configurations. Keep it on the heap. */
    Runtime *rt = calloc(1, sizeof(*rt));
    if (!rt) { fprintf(stderr, "fatal: cannot allocate runtime\n"); return 1; }
    rt->listen_fd = -1;
    rt->unix_listen_fd = -1;
    rt->ui_listen_fd = -1;
    if (pthread_mutex_init(&rt->db_mutex, NULL) != 0 ||
        pthread_mutex_init(&rt->queue_mutex, NULL) != 0 ||
        pthread_cond_init(&rt->queue_cond, NULL) != 0 ||
        pthread_mutex_init(&rt->plan_mutex, NULL) != 0 ||
        pthread_cond_init(&rt->plan_cond, NULL) != 0 ||
        pthread_mutex_init(&rt->connections_mutex, NULL) != 0 ||
        pthread_mutex_init(&rt->models_mutex, NULL) != 0 ||
        pthread_mutex_init(&rt->model_scheduler_mutex, NULL) != 0) {
        fprintf(stderr, "fatal: cannot initialize synchronization primitives\n");
        free(rt); return 1;
    }
    rt->plan_sync_initialized = true;
    rt->models_mutex_initialized = true;
    rt->model_scheduler_mutex_initialized = true;
    char err[2048] = {0};
    if (config_load(&rt->config, config_path, err, sizeof(err)) != 0) {
        fprintf(stderr, "configuration error: %s\n", err);
        goto fail;
    }
    /* Daemons must not keep a deleted interactive-shell CWD. Shell-based probes
       (for example the optional nvidia-smi check) otherwise print getcwd errors.
       Configured runtime paths are already resolved, so this fallback is safe. */
    char working_directory[AO_MAX_PATH];
    if (!getcwd(working_directory, sizeof(working_directory))) {
        if (chdir(rt->config.root_dir) != 0 && chdir("/") != 0) {
            fprintf(stderr, "warning: cannot recover from unavailable working directory: %s\n", strerror(errno));
        }
    }
    if (models_load(rt, err, sizeof(err)) != 0) {
        fprintf(stderr, "model configuration error: %s\n", err);
        goto fail;
    }
    rt->active_config_fingerprint = config_editor_fingerprint(rt);
    if (check_only) {
        printf("Configuration OK. Models: %zu, decision models: %zu\n", rt->model_count, rt->decision_model_count);
        goto success;
    }
    /* Initialize libcurl before creating worker/listener threads. Managed model
       processes may be started lazily later from worker threads. */
    if (instructions_seed(rt, err, sizeof(err)) != 0) {
        fprintf(stderr, "warning: could not initialize user instructions directory: %s\n", err);
    }
    if (curl_runtime_init() != 0) {
        fprintf(stderr, "fatal: cannot initialize HTTP client runtime\n");
        goto fail;
    }
    if (db_init(rt, err, sizeof(err)) != 0) {
        fprintf(stderr, "database initialization error: %s\n", err);
        goto fail;
    }
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);
    (void)sigaction(SIGINT, &sa, NULL);
    (void)sigaction(SIGTERM, &sa, NULL);
    (void)sigaction(SIGHUP, &sa, NULL);
    (void)signal(SIGPIPE, SIG_IGN);
    signal_runtime = rt;
    if (models_start_autostart(rt, err, sizeof(err)) != 0) {
        fprintf(stderr, "model supervisor initialization error: %s\n", err);
        goto fail;
    }
    if (mcp_start_all(rt, err, sizeof(err)) != 0) {
        fprintf(stderr, "MCP initialization error: %s\n", err[0] ? err : "unknown error");
        goto fail;
    }
    if (lsp_init_all(rt, err, sizeof(err)) != 0) {
        fprintf(stderr, "LSP initialization error: %s\n", err[0] ? err : "unknown error");
        goto fail;
    }
    if (connectors_init(rt, err, sizeof(err)) != 0) {
        fprintf(stderr, "Connector runtime initialization error: %s\n", err[0] ? err : "unknown error");
        goto fail;
    }
    int rc = server_run(rt, err, sizeof(err));
    connectors_shutdown(rt);
    lsp_stop_all(rt);
    mcp_stop_all(rt);
    models_stop_all(rt);
    signal_runtime = NULL;
    if (rc != 0) {
        fprintf(stderr, "server error: %s\n", err[0] ? err : "unknown error");
        goto fail;
    }
    db_close(rt);
    goto success;

fail:
    signal_runtime = NULL;
    connectors_shutdown(rt);
    lsp_stop_all(rt);
    mcp_stop_all(rt);
    models_stop_all(rt);
    db_close(rt);
    free(rt->workers);
    pthread_mutex_destroy(&rt->db_mutex);
    pthread_mutex_destroy(&rt->queue_mutex);
    pthread_cond_destroy(&rt->queue_cond);
    if (rt->plan_sync_initialized) {
        pthread_mutex_destroy(&rt->plan_mutex);
        pthread_cond_destroy(&rt->plan_cond);
    }
    pthread_mutex_destroy(&rt->connections_mutex);
    if (rt->models_mutex_initialized) pthread_mutex_destroy(&rt->models_mutex);
    if (rt->model_scheduler_mutex_initialized) pthread_mutex_destroy(&rt->model_scheduler_mutex);
    free(rt);
    return 1;

success:
    pthread_mutex_destroy(&rt->db_mutex);
    pthread_mutex_destroy(&rt->queue_mutex);
    pthread_cond_destroy(&rt->queue_cond);
    if (rt->plan_sync_initialized) {
        pthread_mutex_destroy(&rt->plan_mutex);
        pthread_cond_destroy(&rt->plan_cond);
    }
    pthread_mutex_destroy(&rt->connections_mutex);
    if (rt->models_mutex_initialized) pthread_mutex_destroy(&rt->models_mutex);
    if (rt->model_scheduler_mutex_initialized) pthread_mutex_destroy(&rt->model_scheduler_mutex);
    free(rt);
    return 0;
}
