/* libtui-demo: an interactive showcase of the widgets and the benchmark
 * driver of the backends (spec §14.4: fps, frame p95/p99, bytes per frame,
 * input latency, CPU; gpu vs term).
 *
 *   libtui-demo [--renderer auto|gpu|term-gfx|term|soft] [--headless]
 *   libtui-demo --bench SECONDS [--renderer R] [--headless] [--cols N --rows N]
 *               [--json]           stream tokens into a tile at full speed
 *   libtui-demo --snapshot FILE.png [--renderer soft|gpu] [--headless]
 *   libtui-demo --probe            print what can run here
 */
#include "libtui.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#define MAX_TILES 64

typedef struct {
    char *body;
    size_t length, capacity;
    bool expanded, streaming, user;
    char title[96];
} Tile;

typedef struct {
    Tile tiles[MAX_TILES];
    size_t count;
    TuiWidget *root, *tiles_widget, *input, *files, *right, *modal;
    bool quit;
    TuiApp *app;
} Demo;

static const char *FILES[] = {"src/main.c", "src/parser.c", "include/api.h", "docs/README.md", "tests/test.py",
                              "Cargo.toml", "web/app.ts", "Makefile"};
static const char *ICONS[] = {"⌘", "⌘", "⌘", "≡", "λ", "⚙", "λ", "◇"};
static const TuiRole ICON_COLORS[] = {TUI_BLUE, TUI_BLUE, TUI_MAUVE, TUI_TEXT, TUI_YELLOW, TUI_PEACH, TUI_SAPPHIRE, TUI_OVERLAY1};

static size_t files_count(void *ctx) { (void)ctx; return sizeof(FILES) / sizeof(FILES[0]); }
static void files_row(void *ctx, size_t i, TuiListRow *out) {
    (void)ctx;
    memset(out, 0, sizeof(*out));
    out->icon = ICONS[i];
    out->icon_color = tui_role(ICON_COLORS[i]);
    out->text = FILES[i];
    out->style = (TuiStyle){tui_role(TUI_SUBTEXT1), TUI_COLOR_KEEP, 0};
}

static size_t tiles_count(void *ctx) { return ((Demo *)ctx)->count; }
static void tiles_get(void *ctx, size_t i, TuiTileView *out) {
    Demo *d = ctx;
    Tile *t = &d->tiles[i];
    memset(out, 0, sizeof(*out));
    out->title = t->title;
    out->body = t->body;
    out->body_length = t->length;
    out->expanded = t->expanded;
    out->streaming = t->streaming;
    out->user = t->user;
    out->key = i + 1;
    out->header = (TuiStyle){tui_role(t->user ? TUI_LAVENDER : TUI_TEXT), TUI_COLOR_KEEP, TUI_ATTR_BOLD};
    out->body_style = (TuiStyle){tui_role(t->user ? TUI_TEXT : TUI_SUBTEXT1), TUI_COLOR_KEEP, 0};
}
static void tiles_toggle(void *ctx, size_t i) { Demo *d = ctx; d->tiles[i].expanded = !d->tiles[i].expanded; }

static void tile_append(Tile *t, const char *text, size_t n) {
    if (t->length + n + 1 > t->capacity) {
        size_t cap = t->capacity ? t->capacity * 2 : 256;
        while (cap < t->length + n + 1) cap *= 2;
        char *next = realloc(t->body, cap);
        if (!next) return;
        t->body = next;
        t->capacity = cap;
    }
    memcpy(t->body + t->length, text, n);
    t->length += n;
    t->body[t->length] = '\0';
}

static Tile *add_tile(Demo *d, const char *title, const char *body, bool user) {
    if (d->count == MAX_TILES) {
        free(d->tiles[0].body);
        memmove(&d->tiles[0], &d->tiles[1], sizeof(Tile) * (MAX_TILES - 1));
        --d->count;
    }
    Tile *t = &d->tiles[d->count++];
    memset(t, 0, sizeof(*t));
    (void)snprintf(t->title, sizeof(t->title), "%s", title);
    if (body) tile_append(t, body, strlen(body));
    t->expanded = true;
    t->user = user;
    return t;
}

static void on_submit(void *ctx, const char *text) {
    Demo *d = ctx;
    if (!strcmp(text, "/quit")) { d->quit = true; return; }
    add_tile(d, "You", text, true);
    Tile *t = add_tile(d, "◆ demo-model • Answer ↓", "Echo: ", false);
    tile_append(t, text, strlen(text));
    tui_input_clear(d->input);
    tui_tiles_follow(d->tiles_widget, true);
}

static void build(Demo *d) {
    TuiStyle mantle = {tui_role(TUI_TEXT), tui_role(TUI_MANTLE), 0};
    TuiStyle base = {tui_role(TUI_TEXT), tui_role(TUI_BASE), 0};
    TuiStyle crust = {tui_role(TUI_SUBTEXT0), tui_role(TUI_CRUST), 0};
    TuiWidget *stack = tui_stack("stack");
    TuiWidget *root = tui_hbox("root");
    d->files = tui_list("files", (TuiListSource){files_count, files_row, NULL, d}, false);
    d->files->fixed = 28;
    d->files->hide_order = 2;
    d->files->style = mantle;
    TuiWidget *center = tui_vbox("center");
    center->style = base;
    tui_box_set_padding(center, 1, 2, 1, 2);
    tui_box_set_gap(center, 1);
    d->tiles_widget = tui_tiles("tiles", (TuiTileSource){tiles_count, tiles_get, tiles_toggle, NULL, d});
    d->input = tui_input("input", "Спросите что-нибудь… (/quit — выход)");
    d->input->fixed = -1;
    tui_input_on_submit(d->input, on_submit, d);
    tui_widget_add(center, d->tiles_widget);
    tui_widget_add(center, d->input);
    d->right = tui_label("right", "Goals\n\n▸ render without borders\n▸ async streaming\n\nMCP\n\n● fs  ● git", crust);
    d->right->fixed = 30;
    d->right->hide_order = 3;
    d->right->style = crust;
    tui_widget_add(root, d->files);
    tui_widget_add(root, center);
    tui_widget_add(root, d->right);
    tui_widget_add(stack, root);
    d->root = stack;
    tui_widget_focus(stack, d->input);
    add_tile(d, "You", "Покажи, как выглядит libtui.", true);
    add_tile(d, "◆ demo-model • Reasoning ↓",
             "Areas are separated only by background accents (Catppuccin Mocha).\n"
             "Tiles collapse with Enter or a click on the header; the chat follows the stream tail.", false);
}

static void draw(void *user, TuiBuffer *b, TuiCursor *cursor, uint64_t now, uint64_t *next) {
    Demo *d = user;
    tui_widget_render(d->root, b, cursor);
    uint64_t deadline = tui_widget_animate(d->root, now);
    if (deadline && (!*next || deadline < *next)) *next = deadline;
}

static double cpu_seconds(void) {
    struct rusage ru;
    getrusage(RUSAGE_SELF, &ru);
    return (double)ru.ru_utime.tv_sec + ru.ru_utime.tv_usec / 1e6 + (double)ru.ru_stime.tv_sec + ru.ru_stime.tv_usec / 1e6;
}

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void free_demo(Demo *d) {
    for (size_t i = 0; i < d->count; ++i) free(d->tiles[i].body);
    tui_widget_free(d->root);
}

static int probe(void) {
    TuiProbe p;
    tui_probe(&p);
    printf("built: %s\n", tui_backends_built());
    printf("tty=%d display=%d gl=%d egl=%d x11=%d vulkan=%d freetype=%d harfbuzz=%d fontconfig=%d\n", p.tty, p.display,
           p.gl_library, p.egl_library, p.x11_library, p.vulkan_library, p.freetype, p.harfbuzz, p.fontconfig);
    printf("terminal=%s truecolor=%d sync=%d kitty=%d sixel=%d iterm2=%d\n", p.terminal, p.truecolor, p.sync_output,
           p.kitty, p.sixel, p.iterm2);
    return 0;
}

int main(int argc, char **argv) {
    TuiOptions o = {.in_fd = -1, .out_fd = -1};
    double bench = 0;
    const char *snapshot = NULL;
    bool json = false;
    for (int i = 1; i < argc; ++i) {
        const char *a = argv[i];
        const char *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "--renderer") && v) { o.renderer = v; ++i; }
        else if (!strcmp(a, "--headless")) o.headless = true;
        else if (!strcmp(a, "--gui")) o.gui_preferred = true;
        else if (!strcmp(a, "--no-vsync")) o.no_vsync = true;
        else if (!strcmp(a, "--embedded-font")) o.font.embedded = true;
        else if (!strcmp(a, "--font") && v) { o.font.family = v; ++i; }
        else if (!strcmp(a, "--scale") && v) { o.font.scale = atof(v); ++i; }
        else if (!strcmp(a, "--cols") && v) { o.cols = atoi(v); ++i; }
        else if (!strcmp(a, "--rows") && v) { o.rows = atoi(v); ++i; }
        else if (!strcmp(a, "--bench") && v) { bench = atof(v); ++i; }
        else if (!strcmp(a, "--snapshot") && v) { snapshot = v; ++i; }
        else if (!strcmp(a, "--json")) json = true;
        else if (!strcmp(a, "--probe")) return probe();
        else {
            fprintf(stderr, "usage: %s [--renderer R] [--headless] [--bench SEC [--json]] [--snapshot FILE] [--probe]\n",
                    argv[0]);
            return 2;
        }
    }
    if (snapshot && !o.renderer) o.renderer = "soft";
    if ((snapshot || bench > 0) && !o.cols) { o.cols = 120; o.rows = 36; }
    o.title = "libtui demo";
    char err[512] = "";
    TuiBackend *be = tui_backend_open(&o, err, sizeof(err));
    if (!be) { fprintf(stderr, "libtui-demo: %s\n", err); return 1; }
    const TuiCaps *caps = tui_backend_caps(be);
    Demo d;
    memset(&d, 0, sizeof(d));
    build(&d);
    TuiApp *app = tui_app_new(be, draw, &d);
    d.app = app;
    if (!app || tui_app_start(app) != 0) { fprintf(stderr, "libtui-demo: cannot start\n"); return 1; }
    int rc = 0;
    if (snapshot) {
        tui_app_redraw_full(app);
        tui_app_flush(app, 3000);
        TuiImage *img = tui_backend_snapshot(be);
        size_t len = 0;
        unsigned char *png = img ? tui_png_encode(img, &len) : NULL;
        FILE *f = png ? fopen(snapshot, "wb") : NULL;
        if (!f || fwrite(png, 1, len, f) != len) { fprintf(stderr, "libtui-demo: snapshot failed\n"); rc = 1; }
        if (f) fclose(f);
        free(png);
        tui_image_free(img);
    } else if (bench > 0) {
        /* Streaming benchmark: tokens are appended as fast as the model
         * would deliver them (1 token / 2 ms) plus input events; the UI
         * thread is never blocked by the producer. */
        tui_app_lock(app);
        Tile *t = add_tile(&d, "◆ bench-model • Answer ↓", "", false);
        t->streaming = true;
        tui_app_unlock(app);
        tui_app_reset_stats(app);
        double cpu0 = cpu_seconds();
        uint64_t start = now_ns(), end = start + (uint64_t)(bench * 1e9);
        static const char *words[] = {"render ", "diff ", "cells ", "async ", "stream ", "tile ", "glyph ", "atlas\n"};
        unsigned tokens = 0;
        while (now_ns() < end) {
            tui_app_lock(app);
            if (d.tiles[d.count - 1].length > 64 * 1024) {
                t = add_tile(&d, "◆ bench-model • Answer ↓", "", false);
                t->streaming = true;
            }
            tile_append(&d.tiles[d.count - 1], words[tokens % 8], strlen(words[tokens % 8]));
            tui_app_unlock(app);
            tui_app_invalidate(app);
            if (tokens % 50 == 0) {   /* synthetic keypress: measured until the next frame */
                TuiEvent ev = {.type = TUI_EV_KEY, .key = 'x', .time_ns = now_ns()};
                tui_app_post(app, &ev);
                TuiEvent got;
                while (tui_app_wait_event(app, &got, 0) == 1) tui_event_free(&got);
            }
            ++tokens;
            struct timespec ts = {0, 2000000};
            nanosleep(&ts, NULL);
        }
        tui_app_flush(app, 2000);
        double wall = (now_ns() - start) / 1e9, cpu = cpu_seconds() - cpu0;
        TuiStats s = tui_app_stats(app);
        double fps = s.frames / wall;
        double bytes_per_frame = s.frames ? (double)s.bytes / (double)s.frames : 0;
        if (json) {
            printf("{\"renderer\":\"%s\",\"gl\":\"%s\",\"cols\":%d,\"rows\":%d,\"seconds\":%.2f,\"tokens\":%u,"
                   "\"frames\":%llu,\"fps\":%.1f,\"frame_ms_p50\":%.3f,\"frame_ms_p95\":%.3f,\"frame_ms_p99\":%.3f,"
                   "\"frame_ms_max\":%.3f,\"input_ms_p50\":%.3f,\"input_ms_p95\":%.3f,\"input_ms_p99\":%.3f,"
                   "\"bytes_per_frame\":%.1f,\"cells_per_frame\":%.1f,\"cpu_percent\":%.1f}\n",
                   caps->name, caps->gl_renderer, o.cols, o.rows, wall, tokens, (unsigned long long)s.frames, fps,
                   s.frame_ms_p50, s.frame_ms_p95, s.frame_ms_p99, s.frame_ms_max, s.input_ms_p50, s.input_ms_p95,
                   s.input_ms_p99, bytes_per_frame, s.frames ? (double)s.cells / (double)s.frames : 0, cpu / wall * 100);
        } else {
            fprintf(stderr, "renderer %s (%s)  frames %llu  fps %.1f  frame p95 %.2f ms p99 %.2f ms  input p95 %.2f ms  "
                            "bytes/frame %.0f  cpu %.0f%%\n",
                    caps->name, caps->gl_renderer[0] ? caps->gl_renderer : caps->terminal,
                    (unsigned long long)s.frames, fps, s.frame_ms_p95, s.frame_ms_p99, s.input_ms_p95, bytes_per_frame,
                    cpu / wall * 100);
        }
    } else {
        signal(SIGPIPE, SIG_IGN);
        while (!d.quit) {
            TuiEvent ev;
            int got = tui_app_wait_event(app, &ev, 1000);
            if (got <= 0) continue;
            tui_app_lock(app);
            if (ev.type == TUI_EV_QUIT || (ev.type == TUI_EV_KEY && ev.key == 'q' && (ev.mods & TUI_MOD_CTRL))) d.quit = true;
            else if (ev.type == TUI_EV_KEY && ev.key == 'c' && (ev.mods & TUI_MOD_CTRL)) d.quit = true;
            else if (ev.type == TUI_EV_KEY && ev.key == TUI_KEY_TAB) tui_widget_focus_next(d.root, 1);
            else tui_widget_dispatch(d.root, &ev);
            tui_app_unlock(app);
            tui_event_free(&ev);
            tui_app_invalidate(app);
        }
    }
    tui_app_stop(app);
    tui_app_free(app);
    tui_backend_close(be);
    free_demo(&d);
    return rc;
}
