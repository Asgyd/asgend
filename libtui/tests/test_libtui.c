/* Unit tests of libtui: cells, wrap, diff, input parser (incl. fuzz), images,
 * fonts, widgets, the soft renderer, the async app, the fallback chain and
 * the golden comparison soft <-> gpu (headless EGL or Xvfb, skipped when no
 * GL is available). */
#include "libtui.h"
#include "internal.h"

#include <assert.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int failures;
#define CHECK(cond)                                                                 \
    do {                                                                            \
        if (!(cond)) {                                                              \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);\
            ++failures;                                                             \
        }                                                                           \
    } while (0)

static TuiStyle st(TuiRole fg, TuiRole bg) { return (TuiStyle){tui_role(fg), tui_role(bg), 0}; }

/* ---------------------------------------------------------------- cells */

static void test_palette(void) {
    CHECK(tui_role(TUI_BASE) == 0x1e1e2e);
    CHECK(tui_role(TUI_TEXT) == 0xcdd6f4);
    CHECK(tui_role(TUI_LAVENDER) == 0xb4befe);
    CHECK(tui_role(TUI_CRUST) == 0x11111b);
    CHECK(strcmp(tui_role_name(TUI_MAUVE), "mauve") == 0);
    CHECK(tui_mix(0x000000, 0xffffff, 0.5) == 0x808080 || tui_mix(0x000000, 0xffffff, 0.5) == 0x7f7f7f);
}

static void test_utf8_width(void) {
    uint32_t cp = 0;
    CHECK(tui_utf8_decode("\xd0\x96", 2, &cp) == 2 && cp == 0x416);
    CHECK(tui_utf8_decode("\xf0\x9f\x98\x80", 4, &cp) == 4 && cp == 0x1f600);
    char out[4];
    CHECK(tui_utf8_encode(0x20ac, out) == 3 && memcmp(out, "\xe2\x82\xac", 3) == 0);
    CHECK(tui_wcwidth('a') == 1);
    CHECK(tui_wcwidth(0x4e2d) == 2);
    CHECK(tui_wcwidth(0x1f600) == 2);
    CHECK(tui_wcwidth(0x301) == 0);
    CHECK(tui_text_width("Привет") == 6);
    CHECK(tui_text_width("中文") == 4);
}

static void test_wrap(void) {
    TuiLine lines[16];
    const char *text = "alpha beta gamma delta";
    size_t n = tui_wrap(text, strlen(text), 11, lines, 16);
    CHECK(n == 2);
    CHECK(lines[0].width <= 11 && lines[1].width <= 11);
    CHECK(tui_wrap(text, strlen(text), 11, NULL, 0) == 2);
    const char *longword = "abcdefghijklmnopqrstuvwxyz";
    CHECK(tui_wrap(longword, strlen(longword), 10, lines, 16) == 3);
    const char *para = "a\n\nb";
    CHECK(tui_wrap(para, strlen(para), 10, lines, 16) == 3);
    CHECK(tui_wrap("", 0, 10, lines, 16) == 1);
}

static void test_buffer_diff(void) {
    TuiBuffer a, b;
    CHECK(tui_buffer_init(&a, 40, 10) == 0);
    CHECK(tui_buffer_init(&b, 40, 10) == 0);
    tui_buffer_clear(&a, tui_role(TUI_TEXT), tui_role(TUI_BASE));
    tui_buffer_clear(&b, tui_role(TUI_TEXT), tui_role(TUI_BASE));
    TuiSpan spans[64];
    CHECK(tui_buffer_diff(&a, &b, 3, spans, 64) == 0);
    TuiRect all = {0, 0, 40, 10};
    tui_print(&b, all, 2, 3, "hi", st(TUI_TEXT, TUI_BASE));
    tui_print(&b, all, 6, 3, "x", st(TUI_TEXT, TUI_BASE));
    size_t n = tui_buffer_diff(&a, &b, 3, spans, 64);
    CHECK(n == 1 && spans[0].row == 3 && spans[0].x0 == 2 && spans[0].x1 == 7);
    CHECK(tui_buffer_diff(&a, &b, 0, spans, 64) == 2);
    CHECK(tui_buffer_changed_cells(&a, &b) == 3);
    /* wide characters: span covers the whole glyph, overwrite blanks the partner */
    tui_buffer_copy(&a, &b);
    tui_print(&b, all, 10, 5, "中", st(TUI_TEXT, TUI_BASE));
    CHECK(tui_cell(&b, 10, 5)->width == 2 && tui_cell(&b, 11, 5)->width == 0);
    tui_put(&b, all, 11, 5, 'z', st(TUI_TEXT, TUI_BASE));
    CHECK(tui_cell(&b, 10, 5)->cp == ' ' && tui_cell(&b, 11, 5)->cp == 'z');
    /* clipping */
    TuiRect clip = {0, 0, 4, 10};
    int end = tui_print(&b, clip, 2, 0, "abcdef", st(TUI_TEXT, TUI_BASE));
    CHECK(end == 8 && tui_cell(&b, 3, 0)->cp == 'b' && tui_cell(&b, 4, 0)->cp == ' ');
    tui_print_ellipsis(&b, all, 0, 8, "a long line of text", 8, st(TUI_TEXT, TUI_BASE));
    CHECK(tui_cell(&b, 7, 8)->cp == 0x2026);
    CHECK(tui_buffer_resize(&b, 20, 5, tui_role(TUI_BASE)) == 0 && b.cols == 20 && b.rows == 5);
    tui_buffer_free(&a);
    tui_buffer_free(&b);
}

/* ---------------------------------------------------------------- input */

typedef struct { char log[2048]; size_t count; } Collect;

static void collect(void *ctx, TuiEvent *ev) {
    Collect *c = ctx;
    char d[96];
    tui_event_describe(ev, d, sizeof(d));
    size_t used = strlen(c->log);
    (void)snprintf(c->log + used, sizeof(c->log) - used, "%s%s", used ? "|" : "", d);
    ++c->count;
    tui_event_free(ev);
}

static void feed(const char *bytes, Collect *c) {
    TuiInputParser p;
    tui_parser_init(&p);
    memset(c, 0, sizeof(*c));
    tui_parser_feed(&p, (const unsigned char *)bytes, strlen(bytes), collect, c);
    tui_parser_timeout(&p, tui_now_ns() + 1000000000ull, 25, collect, c);
    tui_parser_free(&p);
}

static void test_parser(void) {
    Collect c;
    feed("a\xd0\x96", &c);
    CHECK(c.count == 2);
    feed("\x1b[A\x1b[1;5B\x1b[5~\x1bOP", &c);
    CHECK(strstr(c.log, "Up") && strstr(c.log, "Ctrl+Down") && strstr(c.log, "PageUp") && strstr(c.log, "F1"));
    feed("\x1b", &c);
    CHECK(c.count == 1 && strstr(c.log, "Esc"));
    feed("\x1bx", &c);
    CHECK(c.count == 1 && strstr(c.log, "Alt+x"));
    feed("\x1b[<0;10;5M\x1b[<0;10;5m\x1b[<64;3;3M", &c);
    CHECK(c.count == 3 && strstr(c.log, "Mouse"));
    feed("\x1b[200~hello\nworld\x1b[201~", &c);
    CHECK(c.count == 1 && strstr(c.log, "Paste(11)"));
    feed("\x1b[I\x1b[O", &c);
    CHECK(c.count == 2);
    feed("\x1b[13;2u\x1b[27;5;13~", &c);
    CHECK(c.count == 2 && strstr(c.log, "Shift+Enter") && strstr(c.log, "Ctrl+Enter"));
    feed("\x03\x7f\r\t\x1b[Z", &c);
    CHECK(strstr(c.log, "Ctrl+c") && strstr(c.log, "Backspace") && strstr(c.log, "Enter") && strstr(c.log, "Tab") &&
          strstr(c.log, "BackTab"));
    /* split feeding: same result as one chunk */
    TuiInputParser p;
    tui_parser_init(&p);
    memset(&c, 0, sizeof(c));
    const char *seq = "\x1b[1;3C\xe2\x82\xac";
    for (size_t i = 0; seq[i]; ++i) tui_parser_feed(&p, (const unsigned char *)seq + i, 1, collect, &c);
    CHECK(c.count == 2 && strstr(c.log, "Alt+Right"));
    tui_parser_free(&p);
}

static void test_parser_fuzz(void) {
    unsigned seed = 12345;
    TuiInputParser p;
    tui_parser_init(&p);
    Collect c;
    memset(&c, 0, sizeof(c));
    unsigned char chunk[257];
    for (int round = 0; round < 4000; ++round) {
        size_t n = 1 + (seed = seed * 1103515245u + 12345u) % 256;
        for (size_t i = 0; i < n; ++i) {
            seed = seed * 1103515245u + 12345u;
            unsigned v = (seed >> 16) & 0xff;
            chunk[i] = (v % 5 == 0) ? 0x1b : (v % 7 == 0) ? '[' : (unsigned char)v;
        }
        tui_parser_feed(&p, chunk, n, collect, &c);
        c.log[0] = '\0';
        if (round % 50 == 0) tui_parser_timeout(&p, tui_now_ns() + 1000000000ull, 25, collect, &c);
    }
    tui_parser_free(&p);
    CHECK(c.count > 0);
}

/* ---------------------------------------------------------------- images */

static void test_images(void) {
    TuiImage *img = tui_image_new(13, 7);
    CHECK(img != NULL);
    for (int i = 0; i < 13 * 7; ++i) {
        img->rgba[i * 4] = (uint8_t)(i * 3);
        img->rgba[i * 4 + 1] = 0x40;
        img->rgba[i * 4 + 2] = 0x80;
        img->rgba[i * 4 + 3] = 255;
    }
    size_t len = 0;
    unsigned char *png = tui_png_encode(img, &len);
    CHECK(png && len > 60 && memcmp(png, "\x89PNG\r\n\x1a\n", 8) == 0);
    free(png);
    char *kitty = tui_kitty_encode(img, 7, 4, 2, &len);
    CHECK(kitty && strncmp(kitty, "\x1b_G", 3) == 0 && strstr(kitty, "a=T"));
    free(kitty);
    char *sixel = tui_sixel_encode(img, &len);
    CHECK(sixel && strncmp(sixel, "\x1bP", 2) == 0 && sixel[len - 2] == '\x1b' && sixel[len - 1] == '\\');
    free(sixel);
    char *iterm = tui_iterm2_encode(img, 4, 2, &len);
    CHECK(iterm && strncmp(iterm, "\x1b]1337;File=", 12) == 0);
    free(iterm);
    TuiImage *copy = tui_image_new(13, 7);
    memcpy(copy->rgba, img->rgba, 13 * 7 * 4);
    int max_delta = -1;
    CHECK(tui_image_compare(img, copy, 0, &max_delta) == 0 && max_delta == 0);
    copy->rgba[5] = (uint8_t)(copy->rgba[5] + 9);
    CHECK(tui_image_compare(img, copy, 8, &max_delta) == 1 && max_delta == 9);
    CHECK(tui_image_compare(img, copy, 10, NULL) == 0);
    tui_image_free(copy);
    tui_image_free(img);
}

/* ---------------------------------------------------------------- fonts */

static void test_fonts(void) {
    char err[256] = "";
    TuiFontOptions fo = {.embedded = true};
    TuiFont *f = tui_font_open(&fo, err, sizeof(err));
    CHECK(f != NULL);
    int w = 0, h = 0;
    tui_font_cell_size(f, &w, &h);
    CHECK(w == 9 && h == 18);
    CHECK(strcmp(tui_font_engine(f), "embedded") == 0);
    tui_font_close(f);
    fo.scale = 2;
    f = tui_font_open(&fo, err, sizeof(err));
    tui_font_cell_size(f, &w, &h);
    CHECK(w == 18 && h == 36);
    tui_font_close(f);
#ifdef LIBTUI_WITH_FREETYPE
    TuiFontOptions ft = {.size_pt = 11};
    f = tui_font_open(&ft, err, sizeof(err));
    if (f) {
        tui_font_cell_size(f, &w, &h);
        CHECK(w > 4 && h > w);
        CHECK(strncmp(tui_font_engine(f), "freetype", 8) == 0);
        tui_font_close(f);
    } else {
        printf("  freetype font unavailable: %s\n", err);
    }
#endif
}

/* ---------------------------------------------------------------- widgets */

static const char *ITEMS[] = {"one.c", "two.py", "three.md", "four.rs", "five.go"};
static size_t list_count(void *ctx) { (void)ctx; return 5; }
static size_t activated = 99;
static void list_row(void *ctx, size_t i, TuiListRow *out) {
    (void)ctx;
    memset(out, 0, sizeof(*out));
    out->text = ITEMS[i];
    out->icon = "•";
    out->style = (TuiStyle){tui_role(TUI_TEXT), TUI_COLOR_KEEP, 0};
}
static void list_activate(void *ctx, size_t i) { (void)ctx; activated = i; }

typedef struct { char body[4][128]; bool expanded[4]; size_t n; } TileModel;
static size_t tile_count(void *ctx) { return ((TileModel *)ctx)->n; }
static void tile_get(void *ctx, size_t i, TuiTileView *out) {
    TileModel *m = ctx;
    memset(out, 0, sizeof(*out));
    out->title = i == 0 ? "You" : "◆ Model • Reasoning ↓";
    out->body = m->body[i];
    out->body_length = strlen(m->body[i]);
    out->expanded = m->expanded[i];
    out->user = i == 0;
    out->key = i + 1;
    out->header = st(TUI_TEXT, TUI_BASE);
    out->body_style = st(TUI_SUBTEXT1, TUI_BASE);
}
static void tile_toggle(void *ctx, size_t i) { TileModel *m = ctx; m->expanded[i] = !m->expanded[i]; }

static char *buffer_text(const TuiBuffer *b) {
    char *out = calloc((size_t)b->rows * ((size_t)b->cols * 4 + 1) + 1, 1);
    size_t p = 0;
    for (int y = 0; y < b->rows; ++y) {
        for (int x = 0; x < b->cols; ++x) {
            const TuiCell *c = &b->cells[(size_t)y * (size_t)b->cols + (size_t)x];
            if (!c->width) continue;
            p += tui_utf8_encode(c->cp ? c->cp : ' ', out + p);
        }
        out[p++] = '\n';
    }
    return out;
}

static bool has_box_drawing(const TuiBuffer *b) {
    for (int i = 0; i < b->cols * b->rows; ++i) {
        uint32_t cp = b->cells[i].cp;
        if (cp >= 0x2500 && cp <= 0x257f) return true;
    }
    return false;
}

static void test_widgets(void) {
    TuiWidget *root = tui_hbox("root");
    TuiWidget *left = tui_list("files", (TuiListSource){list_count, list_row, list_activate, NULL}, false);
    left->fixed = 20;
    left->hide_order = 2;
    left->style = st(TUI_TEXT, TUI_MANTLE);
    TileModel model = {.n = 2};
    strcpy(model.body[0], "Привет, сделай задачу");
    strcpy(model.body[1], "line one\nline two\nline three");
    model.expanded[1] = true;
    TuiWidget *center = tui_vbox("center");
    TuiWidget *tiles = tui_tiles("tiles", (TuiTileSource){tile_count, tile_get, tile_toggle, NULL, &model});
    tui_tiles_set_animation(tiles, false);
    TuiWidget *input = tui_input("input", "Спросите что-нибудь…");
    input->fixed = -1;
    tui_widget_add(center, tiles);
    tui_widget_add(center, input);
    TuiWidget *right = tui_label("right", "Goals", st(TUI_TEXT, TUI_CRUST));
    right->fixed = 24;
    right->hide_order = 3;
    right->style = st(TUI_TEXT, TUI_CRUST);
    tui_widget_add(root, left);
    tui_widget_add(root, center);
    tui_widget_add(root, right);
    CHECK(tui_widget_find(root, "tiles") == tiles);

    TuiBuffer b;
    tui_buffer_init(&b, 120, 30);
    TuiCursor cursor = {0};
    tui_widget_render(root, &b, &cursor);
    char *text = buffer_text(&b);
    if (getenv("LIBTUI_DUMP")) fputs(text, stderr);
    CHECK(strstr(text, "one.c") && strstr(text, "Goals") && strstr(text, "line three") && strstr(text, "Привет"));
    CHECK(!has_box_drawing(&b));
    CHECK(tui_widget_visible(right) && tui_widget_visible(left));
    free(text);
    /* backgrounds separate the areas */
    CHECK(tui_cell(&b, 1, 10)->bg == tui_role(TUI_MANTLE));
    CHECK(tui_cell(&b, 119, 10)->bg == tui_role(TUI_CRUST));

    /* responsive: the right column goes first, then the left one */
    tui_buffer_resize(&b, 70, 30, tui_role(TUI_BASE));
    center->min_size = 40;
    tui_widget_render(root, &b, &cursor);
    CHECK(!tui_widget_visible(right) && tui_widget_visible(left));
    tui_buffer_resize(&b, 50, 30, tui_role(TUI_BASE));
    tui_widget_render(root, &b, &cursor);
    CHECK(!tui_widget_visible(right) && !tui_widget_visible(left));

    /* input: typing, cursor, submit */
    tui_widget_focus(root, input);
    CHECK(tui_widget_focused(root) == input);
    TuiEvent ev = {.type = TUI_EV_KEY, .key = 'h'};
    CHECK(tui_widget_dispatch(root, &ev));
    ev.key = 0x416;
    tui_widget_dispatch(root, &ev);
    CHECK(strcmp(tui_input_text(input), "hЖ") == 0);
    ev.key = TUI_KEY_BACKSPACE;
    tui_widget_dispatch(root, &ev);
    CHECK(strcmp(tui_input_text(input), "h") == 0 && tui_input_cursor(input) == 1);
    tui_widget_render(root, &b, &cursor);
    CHECK(cursor.visible && cursor.block);

    /* list: navigation and activation */
    tui_buffer_resize(&b, 120, 30, tui_role(TUI_BASE));
    tui_widget_render(root, &b, &cursor);
    tui_widget_focus(root, left);
    ev = (TuiEvent){.type = TUI_EV_KEY, .key = TUI_KEY_DOWN};
    tui_widget_dispatch(root, &ev);
    tui_widget_dispatch(root, &ev);
    CHECK(tui_list_selected(left) == 2);
    ev.key = TUI_KEY_ENTER;
    tui_widget_dispatch(root, &ev);
    CHECK(activated == 2);
    ev = (TuiEvent){.type = TUI_EV_MOUSE, .action = TUI_MOUSE_PRESS, .x = 3, .y = left->rect.y + 4};
    tui_widget_dispatch(root, &ev);
    CHECK(tui_list_selected(left) == 4);

    /* tiles: collapse via click on the header */
    CHECK(tui_tiles_index_at(tiles, tiles->rect.y) == 0);
    int header1 = -1;
    for (int y = tiles->rect.y; y < tiles->rect.y + tiles->rect.h && header1 < 0; ++y)
        if (tui_tiles_index_at(tiles, y) == 1) header1 = y;
    CHECK(header1 > tiles->rect.y);
    ev = (TuiEvent){.type = TUI_EV_MOUSE, .action = TUI_MOUSE_PRESS, .x = tiles->rect.x + 3, .y = header1};
    tui_widget_dispatch(root, &ev);
    CHECK(!model.expanded[1]);
    tui_tiles_follow(tiles, true);
    CHECK(tui_tiles_following(tiles));
    tui_tiles_scroll_by(tiles, -3);
    tui_widget_free(root);
    tui_buffer_free(&b);
}

/* ---------------------------------------------------------------- tabs / modal */

static size_t tab_count(void *ctx) { (void)ctx; return 3; }
static void tab_get(void *ctx, size_t i, const char **title, bool *pinned, bool *modified) {
    (void)ctx;
    static const char *names[] = {"main.c", "diff", "README.md"};
    *title = names[i];
    *pinned = i == 0;
    *modified = i == 1;
}
static size_t closed = 99;
static void tab_close(void *ctx, size_t i) { (void)ctx; closed = i; }
static void tab_activate(void *ctx, size_t i) { (void)ctx; (void)i; }

static size_t code_count(void *ctx) { (void)ctx; return 3; }
static const char *code_line(void *ctx, size_t i, size_t *len, TuiStyle *style, char gutter[8]) {
    (void)ctx;
    static const char *lines[] = {"int main(void) {", "-    return 1;", "+    return 0;"};
    *len = strlen(lines[i]);
    *style = st(i == 1 ? TUI_RED : i == 2 ? TUI_GREEN : TUI_TEXT, TUI_MANTLE);
    (void)snprintf(gutter, 8, "%zu", i + 1);
    return lines[i];
}

static void test_tabs_modal(void) {
    TuiWidget *stack = tui_stack("stack");
    TuiWidget *view = tui_textview("code", (TuiTextSource){code_count, code_line, NULL});
    TuiWidget *tabs = tui_tabs("tabs", (TuiTabSource){tab_count, tab_get, tab_activate, tab_close, NULL}, view);
    tui_widget_add(stack, tabs);
    TuiWidget *picker = tui_list("picker", (TuiListSource){list_count, list_row, NULL, NULL}, true);
    TuiWidget *modal = tui_modal("modal", picker, 60, 80);
    tui_widget_add(stack, modal);
    TuiBuffer b;
    tui_buffer_init(&b, 100, 24);
    TuiCursor cursor = {0};
    tui_widget_render(stack, &b, &cursor);
    char *text = buffer_text(&b);
    CHECK(strstr(text, "main.c") && strstr(text, "README.md") && strstr(text, "five.go"));
    CHECK(strstr(text, "return 0;"));
    CHECK(!has_box_drawing(&b));
    free(text);
    tui_tabs_set_active(tabs, 2);
    CHECK(tui_tabs_active(tabs) == 2);
    modal->hidden = true;
    tui_widget_render(stack, &b, &cursor);
    TuiEvent ev = {.type = TUI_EV_KEY, .key = TUI_KEY_PAGE_DOWN, .mods = TUI_MOD_CTRL};
    tui_widget_focus(stack, view);
    tui_widget_dispatch(stack, &ev);
    CHECK(tui_tabs_active(tabs) == 0);
    CHECK(tui_spinner_frame(0) != NULL);
    tui_widget_free(stack);
    tui_buffer_free(&b);
}

/* ---------------------------------------------------------------- soft / app */

typedef struct { TuiWidget *root; int frames; } Scene;
static void draw_scene(void *user, TuiBuffer *b, TuiCursor *cursor, uint64_t now, uint64_t *next) {
    (void)now; (void)next;
    Scene *s = user;
    ++s->frames;
    tui_widget_render(s->root, b, cursor);
}

static TuiWidget *demo_scene(TileModel *model) {
    TuiWidget *root = tui_hbox("root");
    TuiWidget *left = tui_list("files", (TuiListSource){list_count, list_row, list_activate, NULL}, false);
    left->fixed = 16;
    left->style = st(TUI_TEXT, TUI_MANTLE);
    TuiWidget *tiles = tui_tiles("tiles", (TuiTileSource){tile_count, tile_get, tile_toggle, NULL, model});
    tui_tiles_set_animation(tiles, false);
    tui_widget_add(root, left);
    tui_widget_add(root, tiles);
    return root;
}

static void test_soft_app(void) {
    TileModel model = {.n = 2};
    strcpy(model.body[0], "hello");
    strcpy(model.body[1], "fn main() { -> => != }");
    model.expanded[1] = true;
    Scene scene = {demo_scene(&model), 0};
    TuiOptions o = {.renderer = "soft", .cols = 60, .rows = 12, .in_fd = -1, .out_fd = -1};
    o.font.embedded = true;
    char err[256] = "";
    TuiBackend *be = tui_backend_open(&o, err, sizeof(err));
    CHECK(be != NULL);
    if (!be) { tui_widget_free(scene.root); return; }
    CHECK(strcmp(tui_backend_caps(be)->name, "soft") == 0);
    TuiApp *app = tui_app_new(be, draw_scene, &scene);
    CHECK(tui_app_start(app) == 0);
    tui_app_invalidate(app);
    tui_app_flush(app, 2000);
    char *text = tui_app_screen_text(app);
    CHECK(text && strstr(text, "one.c") && strstr(text, "fn main()"));
    free(text);
    TuiImage *snap = tui_backend_snapshot(be);
    CHECK(snap && snap->width == 60 * 9 && snap->height == 12 * 18);
    /* a pixel of the left column is mantle, of the chat is base */
    if (snap) {
        const uint8_t *px = snap->rgba + ((size_t)100 * (size_t)snap->width + 4) * 4;
        CHECK(px[0] == 0x18 && px[1] == 0x18 && px[2] == 0x25);
    }
    tui_image_free(snap);
    /* async: a burst of invalidations is coalesced, model changes under the lock */
    int before = scene.frames;
    for (int i = 0; i < 200; ++i) {
        tui_app_lock(app);
        (void)snprintf(model.body[1], sizeof(model.body[1]), "tick %d", i);
        tui_app_unlock(app);
        tui_app_invalidate(app);
    }
    tui_app_flush(app, 2000);
    CHECK(scene.frames - before < 200);
    text = tui_app_screen_text(app);
    CHECK(text && strstr(text, "tick 199"));
    free(text);
    /* events posted from another thread arrive in order */
    TuiEvent ev = {.type = TUI_EV_USER, .user = 7};
    tui_app_post(app, &ev);
    ev.user = 8;
    tui_app_post(app, &ev);
    TuiEvent got;
    CHECK(tui_app_wait_event(app, &got, 1000) == 1 && got.type == TUI_EV_USER && got.user == 7);
    CHECK(tui_app_wait_event(app, &got, 1000) == 1 && got.user == 8);
    CHECK(tui_app_wait_event(app, &got, 10) == 0);
    /* resize/DPI: scale 2 doubles the snapshot */
    CHECK(tui_backend_set_scale(be, 2.0) == 0);
    tui_app_redraw_full(app);
    tui_app_flush(app, 2000);
    snap = tui_backend_snapshot(be);
    CHECK(snap && snap->width == 60 * 18 && snap->height == 12 * 36);
    tui_image_free(snap);
    TuiStats stats = tui_app_stats(app);
    CHECK(stats.frames >= 2 && stats.full_redraws >= 1);
    tui_app_stop(app);
    tui_app_free(app);
    tui_backend_close(be);
    tui_widget_free(scene.root);
}

/* ---------------------------------------------------------------- term backend */

/* A pseudo terminal: the backend talks to the slave, the test reads and
 * writes the master like a terminal emulator would. */
static int open_pty(int *master, int *slave, int cols, int rows) {
    *master = posix_openpt(O_RDWR | O_NOCTTY);
    if (*master < 0 || grantpt(*master) != 0 || unlockpt(*master) != 0) return -1;
    *slave = open(ptsname(*master), O_RDWR | O_NOCTTY);
    if (*slave < 0) return -1;
    struct winsize ws = {.ws_row = (unsigned short)rows, .ws_col = (unsigned short)cols};
    (void)ioctl(*slave, TIOCSWINSZ, &ws);
    (void)fcntl(*master, F_SETFL, O_NONBLOCK);
    return 0;
}

static size_t drain(int fd, char *buf, size_t size) {
    size_t used = 0;
    for (int idle = 0; idle < 5 && used + 1 < size;) {
        ssize_t got = read(fd, buf + used, size - 1 - used);
        if (got > 0) { used += (size_t)got; idle = 0; continue; }
        ++idle;
        usleep(2000);
    }
    buf[used] = '\0';
    return used;
}

static void test_term_backend(void) {
    int master, slave;
    CHECK(open_pty(&master, &slave, 40, 6) == 0);
    setenv("LIBTUI_NO_QUERY", "1", 1);
    setenv("COLORTERM", "truecolor", 1);
    TuiOptions o = {.renderer = "term", .in_fd = slave, .out_fd = slave, .sync_output = true};
    char err[256] = "";
    TuiBackend *be = tui_backend_open(&o, err, sizeof(err));
    CHECK(be != NULL);
    if (!be) { fprintf(stderr, "  term: %s\n", err); close(master); close(slave); return; }
    CHECK(strcmp(tui_backend_caps(be)->name, "term") == 0);
    int cols = 0, rows = 0;
    tui_backend_size(be, &cols, &rows);
    CHECK(cols == 40 && rows == 6);
    static char buf[65536];
    drain(master, buf, sizeof(buf));
    CHECK(strstr(buf, "\x1b[?1049h") && strstr(buf, "\x1b[?2004h") && strstr(buf, "\x1b[?1006h"));
    TuiBuffer front, back;
    tui_buffer_init(&front, cols, rows);
    tui_buffer_init(&back, cols, rows);
    tui_buffer_clear(&back, tui_role(TUI_TEXT), tui_role(TUI_BASE));
    TuiRect all = {0, 0, cols, rows};
    tui_print(&back, all, 1, 1, "Привет", st(TUI_TEXT, TUI_BASE));
    TuiSpan spans[256];
    size_t n = tui_buffer_diff(&front, &back, 3, spans, 256);
    TuiCursor cursor = {1, 1, true, true};
    CHECK(tui_backend_present(be, &front, &back, spans, n, &cursor, true) == 0);
    drain(master, buf, sizeof(buf));
    CHECK(strstr(buf, "\x1b[?2026h") && strstr(buf, "\x1b[?2026l"));
    CHECK(strstr(buf, "Привет") != NULL);
    CHECK(strstr(buf, "48;2;30;30;46") != NULL);
    /* the second frame sends only the change */
    tui_buffer_copy(&front, &back);
    tui_put(&back, all, 3, 3, 'Z', st(TUI_PEACH, TUI_BASE));
    n = tui_buffer_diff(&front, &back, 3, spans, 256);
    uint64_t before = tui_backend_bytes(be);
    tui_backend_present(be, &front, &back, spans, n, &cursor, false);
    CHECK(tui_backend_bytes(be) - before < 80);
    drain(master, buf, sizeof(buf));
    /* input through the terminal */
    CHECK(write(master, "q\x1b[B", 4) == 4);
    Collect c;
    memset(&c, 0, sizeof(c));
    for (int i = 0; i < 10 && c.count < 2; ++i) tui_backend_pump(be, 50, collect, &c);
    CHECK(c.count == 2 && strstr(c.log, "Down"));
    tui_backend_close(be);
    drain(master, buf, sizeof(buf));
    CHECK(strstr(buf, "\x1b[?1049l") != NULL);   /* the terminal is restored */
    tui_buffer_free(&front);
    tui_buffer_free(&back);
    close(master);
    close(slave);
}

/* ---------------------------------------------------------------- fallback */

static void test_fallback(void) {
    char err[256] = "";
    TuiOptions bad = {.renderer = "vulkan"};
    CHECK(tui_backend_open(&bad, err, sizeof(err)) == NULL && strstr(err, "unknown renderer"));
    /* gpu without a display falls back to the terminal and says why */
    char *display = getenv("DISPLAY") ? strdup(getenv("DISPLAY")) : NULL;
    unsetenv("DISPLAY");
    int master, slave;
    CHECK(open_pty(&master, &slave, 40, 6) == 0);
    TuiOptions o = {.renderer = "gpu", .in_fd = slave, .out_fd = slave, .cols = 40, .rows = 6};
    TuiBackend *be = tui_backend_open(&o, err, sizeof(err));
    CHECK(be != NULL);
    if (be) {
        const TuiCaps *caps = tui_backend_caps(be);
        CHECK(strcmp(caps->name, "term") == 0 || strcmp(caps->name, "term-gfx") == 0);
        CHECK(strstr(caps->fallback, "gpu") != NULL);
        tui_backend_close(be);
    }
    /* auto without a display: the terminal chain */
    o.renderer = "auto";
    be = tui_backend_open(&o, err, sizeof(err));
    CHECK(be && strncmp(tui_backend_caps(be)->name, "term", 4) == 0);
    if (be) tui_backend_close(be);
    if (display) { setenv("DISPLAY", display, 1); free(display); }
    static char buf[65536];
    drain(master, buf, sizeof(buf));
    close(master);
    close(slave);
    /* pipes are not terminals: nothing to fall back to */
    int p[2];
    CHECK(pipe(p) == 0);
    o.renderer = "term";
    o.in_fd = p[0];
    o.out_fd = p[1];
    CHECK(tui_backend_open(&o, err, sizeof(err)) == NULL && strstr(err, "not a terminal"));
    close(p[0]);
    close(p[1]);
    TuiProbe probe;
    tui_probe(&probe);
    CHECK(strstr(tui_backends_built(), "term") != NULL);
}

/* ---------------------------------------------------------------- golden soft <-> gpu */

static TuiImage *render_with(const char *renderer, bool headless, char *why, size_t why_size) {
    TileModel model = {.n = 2};
    strcpy(model.body[0], "Привет, ASGEND");
    strcpy(model.body[1], "golden ▸ frame 中文 ok");
    model.expanded[1] = true;
    Scene scene = {demo_scene(&model), 0};
    TuiOptions o = {.renderer = renderer, .cols = 48, .rows = 10, .headless = headless, .in_fd = -1, .out_fd = -1,
                    .no_vsync = true};
    o.font.embedded = true;
    TuiBackend *be = tui_backend_open(&o, why, why_size);
    if (!be || strcmp(tui_backend_caps(be)->name, renderer) != 0) {
        if (be) {
            (void)snprintf(why, why_size, "%s", tui_backend_caps(be)->fallback);
            tui_backend_close(be);
        }
        tui_widget_free(scene.root);
        return NULL;
    }
    TuiApp *app = tui_app_new(be, draw_scene, &scene);
    tui_app_start(app);
    tui_app_redraw_full(app);
    tui_app_flush(app, 3000);
    TuiImage *img = tui_backend_snapshot(be);
    tui_app_stop(app);
    tui_app_free(app);
    tui_backend_close(be);
    tui_widget_free(scene.root);
    return img;
}

static void test_golden_gpu(void) {
#ifdef LIBTUI_WITH_GPU
    char why[512] = "";
    TuiImage *soft = render_with("soft", true, why, sizeof(why));
    CHECK(soft != NULL);
    TuiImage *gpu = render_with("gpu", true, why, sizeof(why));
    if (!gpu) {
        printf("  golden soft<->gpu skipped: %s\n", why);
        tui_image_free(soft);
        return;
    }
    CHECK(gpu->width == soft->width && gpu->height == soft->height);
    int max_delta = 0;
    long bad = tui_image_compare(soft, gpu, 2, &max_delta);
    printf("  golden soft<->gpu: %dx%d, %ld px over tolerance, max delta %d\n", gpu->width, gpu->height, bad, max_delta);
    CHECK(bad <= (long)gpu->width * gpu->height / 500);   /* <= 0.2 % */
    if (getenv("LIBTUI_GOLDEN_DIR")) {
        char path[512];
        size_t len = 0;
        unsigned char *png;
        for (int k = 0; k < 2; ++k) {
            (void)snprintf(path, sizeof(path), "%s/golden-%s.png", getenv("LIBTUI_GOLDEN_DIR"), k ? "gpu" : "soft");
            png = tui_png_encode(k ? gpu : soft, &len);
            FILE *f = fopen(path, "wb");
            if (f && png) fwrite(png, 1, len, f);
            if (f) fclose(f);
            free(png);
        }
    }
    tui_image_free(soft);
    tui_image_free(gpu);
#endif
}

int main(int argc, char **argv) {
    const char *only = argc > 1 ? argv[1] : NULL;
    struct { const char *name; void (*fn)(void); } tests[] = {
        {"palette", test_palette}, {"utf8", test_utf8_width}, {"wrap", test_wrap}, {"diff", test_buffer_diff},
        {"parser", test_parser}, {"fuzz", test_parser_fuzz}, {"images", test_images}, {"fonts", test_fonts},
        {"widgets", test_widgets}, {"tabs", test_tabs_modal}, {"soft", test_soft_app}, {"term", test_term_backend},
        {"fallback", test_fallback}, {"golden", test_golden_gpu},
    };
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); ++i) {
        if (only && strcmp(only, tests[i].name) != 0) continue;
        int before = failures;
        tests[i].fn();
        printf("%-10s %s\n", tests[i].name, failures == before ? "ok" : "FAIL");
    }
    if (failures) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    puts("libtui: all tests passed");
    return 0;
}
