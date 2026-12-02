/* Backend selection, capability probe and the fallback chain
 * gpu -> term-gfx -> term (soft only on request). */
#include "internal.h"

#include <dlfcn.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

const char *tui_backends_built(void) {
#ifdef LIBTUI_WITH_GPU
    return "gpu,term-gfx,term,soft";
#else
    return "term-gfx,term,soft";
#endif
}

static bool library_present(const char *name) {
    void *handle = dlopen(name, RTLD_LAZY | RTLD_LOCAL);
    if (!handle) return false;
    dlclose(handle);
    return true;
}

void tui_probe(TuiProbe *probe) {
    memset(probe, 0, sizeof(*probe));
    probe->tty = isatty(STDIN_FILENO) && isatty(STDOUT_FILENO);
    const char *display = getenv("DISPLAY");
    probe->display = display && *display;
    probe->gl_library = library_present("libGL.so.1") || library_present("libOpenGL.so.0");
    probe->egl_library = library_present("libEGL.so.1");
    probe->x11_library = library_present("libX11.so.6");
    probe->vulkan_library = library_present("libvulkan.so.1");
#ifdef LIBTUI_WITH_FREETYPE
    probe->freetype = true;
#endif
#ifdef LIBTUI_WITH_HARFBUZZ
    probe->harfbuzz = true;
#endif
#ifdef LIBTUI_WITH_FONTCONFIG
    probe->fontconfig = true;
#endif
    tui_term_detect(probe);
}

static const TuiBackendOps *ops_for(const char *name) {
    if (!strcmp(name, "term") || !strcmp(name, "term-gfx")) return &TUI_TERM_OPS;
    if (!strcmp(name, "soft")) return &TUI_SOFT_OPS;
#ifdef LIBTUI_WITH_GPU
    if (!strcmp(name, "gpu")) return &TUI_GPU_OPS;
#endif
    return NULL;
}

static void note(char *log, size_t size, const char *name, const char *reason) {
    size_t used = strlen(log);
    if (used + 4 >= size) return;
    (void)snprintf(log + used, size - used, "%s%s: %s", used ? "; " : "", name, reason);
}

TuiBackend *tui_backend_open(const TuiOptions *options, char *err, size_t err_size) {
    TuiOptions defaults;
    memset(&defaults, 0, sizeof(defaults));
    defaults.in_fd = defaults.out_fd = -1;
    if (!options) options = &defaults;
    const char *requested = options->renderer && *options->renderer ? options->renderer : "auto";
    const char *chain[4];
    size_t chain_length = 0;
    if (!strcmp(requested, "soft")) {
        chain[chain_length++] = "soft";
    } else if (!strcmp(requested, "gpu")) {
        chain[chain_length++] = "gpu";
        chain[chain_length++] = "term-gfx";
        chain[chain_length++] = "term";
    } else if (!strcmp(requested, "term-gfx")) {
        chain[chain_length++] = "term-gfx";
        chain[chain_length++] = "term";
    } else if (!strcmp(requested, "term")) {
        chain[chain_length++] = "term";
    } else {
        if (strcmp(requested, "auto") != 0) {
            tui_errf(err, err_size, "unknown renderer \"%s\" (auto, gpu, term-gfx, term, soft)", requested);
            return NULL;
        }
        /* auto: a window only for a graphical launch (no terminal) or on
         * request; from a terminal the terminal is the UI (D-042). */
        TuiProbe probe;
        tui_probe(&probe);
        if (options->gui_preferred || (!probe.tty && probe.display)) chain[chain_length++] = "gpu";
        chain[chain_length++] = "term-gfx";
        chain[chain_length++] = "term";
    }
    char log[512] = "";
    for (size_t i = 0; i < chain_length; ++i) {
        const TuiBackendOps *ops = ops_for(chain[i]);
        if (!ops) { note(log, sizeof(log), chain[i], "not built"); continue; }
        TuiBackend *backend = calloc(1, sizeof(*backend));
        if (!backend) break;
        backend->ops = ops;
        backend->options = *options;
        backend->options.renderer = chain[i];
        if (options->font.family) {
            (void)snprintf(backend->font_family, sizeof(backend->font_family), "%s", options->font.family);
        }
        backend->options.font.family = NULL;
        backend->options.title = NULL;
        (void)snprintf(backend->title, sizeof(backend->title), "%s", options->title ? options->title : "ASGEND");
        if (options->in_fd == 0 && options->out_fd == 0) backend->options.in_fd = backend->options.out_fd = -1;
        (void)snprintf(backend->caps.name, sizeof(backend->caps.name), "%s", chain[i]);
        char reason[256] = "";
        if (ops->open(backend, &backend->options, reason, sizeof(reason)) == 0) {
            (void)snprintf(backend->caps.fallback, sizeof(backend->caps.fallback), "%s", log);
            if (backend->caps.name[0] == '\0') (void)snprintf(backend->caps.name, sizeof(backend->caps.name), "%s", chain[i]);
            return backend;
        }
        note(log, sizeof(log), chain[i], reason[0] ? reason : "failed");
        free(backend);
    }
    tui_errf(err, err_size, "no renderer available (%s)", log);
    return NULL;
}

void tui_backend_close(TuiBackend *backend) {
    if (!backend) return;
    backend->ops->close(backend);
    free(backend);
}

const TuiCaps *tui_backend_caps(const TuiBackend *backend) { return backend ? &backend->caps : NULL; }

void tui_backend_size(TuiBackend *backend, int *cols, int *rows) { backend->ops->size(backend, cols, rows); }

int tui_backend_present(TuiBackend *backend, const TuiBuffer *front, const TuiBuffer *back, const TuiSpan *spans,
                        size_t count, const TuiCursor *cursor, bool full) {
    return backend->ops->present(backend, front, back, spans, count, cursor, full);
}

int tui_backend_pump(TuiBackend *backend, int timeout_ms, TuiEmitFn emit, void *ctx) {
    return backend->ops->pump(backend, timeout_ms, emit, ctx);
}

void tui_backend_wake(TuiBackend *backend) {
    if (backend->ops->wake) backend->ops->wake(backend);
}

TuiImage *tui_backend_snapshot(TuiBackend *backend) {
    return backend->ops->snapshot ? backend->ops->snapshot(backend) : NULL;
}

uint64_t tui_backend_bytes(const TuiBackend *backend) { return backend ? backend->bytes : 0; }

int tui_backend_image(TuiBackend *backend, unsigned id, const TuiImage *image, TuiRect cells) {
    if (id == 0 || id > 255) return -1;
    return backend->ops->image ? backend->ops->image(backend, id, image, cells) : -1;
}

void tui_backend_suspend(TuiBackend *backend) {
    if (backend->ops->suspend) backend->ops->suspend(backend);
}

void tui_backend_resume(TuiBackend *backend) {
    if (backend->ops->resume) backend->ops->resume(backend);
}

int tui_backend_set_clipboard(TuiBackend *backend, const char *text) {
    return backend->ops->clipboard && text ? backend->ops->clipboard(backend, text) : -1;
}

void tui_backend_set_title(TuiBackend *backend, const char *title) {
    if (!title) return;
    (void)snprintf(backend->title, sizeof(backend->title), "%s", title);
    if (backend->ops->title) backend->ops->title(backend, title);
}

int tui_backend_set_scale(TuiBackend *backend, double scale) {
    if (scale < 0.5 || scale > 8) return -1;
    return backend->ops->scale ? backend->ops->scale(backend, scale) : -1;
}
