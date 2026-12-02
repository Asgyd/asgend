/* libtui — the terminal/graphical UI library of ASGEND (spec §14).
 *
 * One cell model and one widget graph, several output backends:
 *   term      ANSI/truecolor terminal (default fallback), DEC 2026 synchronized
 *             output, minimal escape sequences;
 *   term-gfx  the same plus image protocols (kitty graphics, sixel, iTerm2);
 *   gpu       own window: OpenGL 3.3 core / GLES 3, instanced quads from a
 *             glyph atlas, damage tracking, vsync, HiDPI;
 *   soft      offscreen software rasterizer (CI, golden tests, asgend-mcp-ui).
 *
 * Rendering is asynchronous: the application mutates its model under
 * tui_app_lock() from any thread and calls tui_app_invalidate(); a render
 * thread draws the widget graph into a back buffer, diffs it against the
 * front buffer and sends only the changed cells to the backend. Input is read
 * by a separate thread into an event queue. No borders are ever drawn: areas
 * are separated by background accents of the Catppuccin Mocha palette.
 *
 * The library depends only on libc and pthreads; FreeType, HarfBuzz,
 * fontconfig, X11 and OpenGL/EGL are optional (the GL and X11 libraries are
 * loaded at run time, so a binary built with the GPU backend still starts on a
 * machine without them and falls back to the terminal).
 */
#ifndef LIBTUI_H
#define LIBTUI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LIBTUI_VERSION "1.0.0"

/* ---------------------------------------------------------------- colors */

typedef uint32_t TuiColor;                 /* 0x00RRGGBB */
#define TUI_COLOR_DEFAULT 0xFF000000u      /* terminal default (fg or bg) */
#define TUI_COLOR_KEEP    0xFE000000u      /* drawing: keep the cell's color */

/* Palette roles, Catppuccin Mocha (§14.1). */
typedef enum {
    TUI_BASE, TUI_MANTLE, TUI_CRUST, TUI_SURFACE0, TUI_SURFACE1, TUI_SURFACE2,
    TUI_OVERLAY0, TUI_OVERLAY1, TUI_OVERLAY2, TUI_SUBTEXT0, TUI_SUBTEXT1, TUI_TEXT,
    TUI_LAVENDER, TUI_BLUE, TUI_SAPPHIRE, TUI_SKY, TUI_TEAL, TUI_GREEN, TUI_YELLOW,
    TUI_PEACH, TUI_MAROON, TUI_RED, TUI_MAUVE, TUI_PINK, TUI_FLAMINGO, TUI_ROSEWATER,
    TUI_ROLE_COUNT
} TuiRole;

TuiColor tui_role(TuiRole role);
const char *tui_role_name(TuiRole role);
/* Linear blend of two colors, t in [0, 1]. */
TuiColor tui_mix(TuiColor a, TuiColor b, double t);

/* ---------------------------------------------------------------- cells */

enum {
    TUI_ATTR_BOLD = 1, TUI_ATTR_ITALIC = 2, TUI_ATTR_UNDERLINE = 4, TUI_ATTR_DIM = 8,
    TUI_ATTR_REVERSE = 16, TUI_ATTR_STRIKE = 32
};

typedef struct {
    uint32_t cp;        /* Unicode scalar; 0 = continuation of a wide cell */
    TuiColor fg, bg;
    uint16_t attr;
    uint8_t width;      /* 1 or 2 for the leading cell, 0 for a continuation */
    uint8_t image;      /* image placement id + 1 covering the cell, 0 = none */
} TuiCell;

typedef struct {
    TuiColor fg, bg;    /* TUI_COLOR_KEEP keeps the existing color */
    uint16_t attr;
} TuiStyle;

typedef struct { int x, y, w, h; } TuiRect;

typedef struct {
    int cols, rows;
    TuiCell *cells;
} TuiBuffer;

int tui_buffer_init(TuiBuffer *buffer, int cols, int rows);
void tui_buffer_free(TuiBuffer *buffer);
/* Content is not preserved; the buffer is cleared to `bg`. */
int tui_buffer_resize(TuiBuffer *buffer, int cols, int rows, TuiColor bg);
void tui_buffer_clear(TuiBuffer *buffer, TuiColor fg, TuiColor bg);
void tui_buffer_copy(TuiBuffer *dst, const TuiBuffer *src);
TuiCell *tui_cell(TuiBuffer *buffer, int x, int y);

/* Drawing, clipped to `clip` and to the buffer. */
void tui_fill(TuiBuffer *buffer, TuiRect rect, TuiStyle style);
void tui_put(TuiBuffer *buffer, TuiRect clip, int x, int y, uint32_t cp, TuiStyle style);
/* Prints UTF-8 on one row; returns the column after the text. A wide character
 * that does not fit is replaced by a space. Control characters are skipped. */
int tui_print(TuiBuffer *buffer, TuiRect clip, int x, int y, const char *text, TuiStyle style);
int tui_printn(TuiBuffer *buffer, TuiRect clip, int x, int y, const char *text, size_t bytes, TuiStyle style);
/* Like tui_print, but ends with "…" when the text is wider than max_cols. */
int tui_print_ellipsis(TuiBuffer *buffer, TuiRect clip, int x, int y, const char *text, int max_cols, TuiStyle style);
TuiRect tui_rect_intersect(TuiRect a, TuiRect b);
bool tui_rect_contains(TuiRect r, int x, int y);

/* ---------------------------------------------------------------- text */

/* Decodes one UTF-8 scalar; invalid bytes decode as U+FFFD and consume 1 byte.
 * Returns the number of bytes consumed (0 at end). */
size_t tui_utf8_decode(const char *text, size_t length, uint32_t *cp);
size_t tui_utf8_encode(uint32_t cp, char out[4]);
/* Display width: 0 (combining, controls), 1 or 2 (East Asian wide, emoji). */
int tui_wcwidth(uint32_t cp);
int tui_text_width(const char *text);
int tui_text_width_n(const char *text, size_t bytes);

typedef struct { size_t start, length; int width; } TuiLine;
/* Word-wraps `text` to `width` columns (hard-breaking long words, honoring
 * '\n'). Writes up to `cap` lines and returns the total count. */
size_t tui_wrap(const char *text, size_t length, int width, TuiLine *lines, size_t cap);

/* ---------------------------------------------------------------- diff */

typedef struct { int row, x0, x1; } TuiSpan;   /* columns [x0, x1) of one row */

/* Changed spans of `back` relative to `front` (same size). Spans closer than
 * `merge_gap` cells are merged. Returns the number of spans (may exceed cap:
 * then only the first cap were written). */
size_t tui_buffer_diff(const TuiBuffer *front, const TuiBuffer *back, int merge_gap,
                       TuiSpan *spans, size_t cap);
size_t tui_buffer_changed_cells(const TuiBuffer *front, const TuiBuffer *back);

/* ---------------------------------------------------------------- events */

enum {
    TUI_KEY_NONE = 0,
    TUI_KEY_ENTER = 0x110000, TUI_KEY_TAB, TUI_KEY_BACKTAB, TUI_KEY_BACKSPACE, TUI_KEY_ESCAPE,
    TUI_KEY_UP, TUI_KEY_DOWN, TUI_KEY_LEFT, TUI_KEY_RIGHT, TUI_KEY_HOME, TUI_KEY_END,
    TUI_KEY_PAGE_UP, TUI_KEY_PAGE_DOWN, TUI_KEY_INSERT, TUI_KEY_DELETE,
    TUI_KEY_F1, TUI_KEY_F2, TUI_KEY_F3, TUI_KEY_F4, TUI_KEY_F5, TUI_KEY_F6,
    TUI_KEY_F7, TUI_KEY_F8, TUI_KEY_F9, TUI_KEY_F10, TUI_KEY_F11, TUI_KEY_F12
};
enum { TUI_MOD_SHIFT = 1, TUI_MOD_ALT = 2, TUI_MOD_CTRL = 4 };

typedef enum {
    TUI_EV_NONE = 0, TUI_EV_KEY, TUI_EV_PASTE, TUI_EV_MOUSE, TUI_EV_RESIZE,
    TUI_EV_FOCUS, TUI_EV_USER, TUI_EV_QUIT
} TuiEventType;

typedef enum {
    TUI_MOUSE_PRESS, TUI_MOUSE_RELEASE, TUI_MOUSE_MOVE, TUI_MOUSE_DRAG,
    TUI_MOUSE_WHEEL_UP, TUI_MOUSE_WHEEL_DOWN, TUI_MOUSE_WHEEL_LEFT, TUI_MOUSE_WHEEL_RIGHT
} TuiMouseAction;

typedef struct {
    TuiEventType type;
    uint32_t key;           /* KEY: Unicode scalar or TUI_KEY_* */
    uint32_t mods;          /* TUI_MOD_* */
    TuiMouseAction action;  /* MOUSE */
    int button;             /* MOUSE: 0 left, 1 middle, 2 right */
    int x, y;               /* MOUSE: cell, 0-based */
    int cols, rows;         /* RESIZE */
    bool focused;           /* FOCUS */
    char *text;             /* PASTE (and IME commit): UTF-8, owned by the event */
    uintptr_t user;         /* USER */
    uint64_t time_ns;       /* CLOCK_MONOTONIC when received */
} TuiEvent;

void tui_event_free(TuiEvent *event);
/* "Ctrl+Up", "a", "Enter", "Paste(12)", ... for logs and tests. */
void tui_event_describe(const TuiEvent *event, char *out, size_t size);

/* Incremental parser of terminal input: UTF-8 text, CSI/SS3 keys with
 * modifiers, xterm modifyOtherKeys and CSI-u (kitty) keys, SGR mouse,
 * bracketed paste, focus reports. Never blocks and never fails: unknown
 * sequences are dropped. */
typedef void (*TuiEmitFn)(void *ctx, TuiEvent *event);   /* takes ownership of event->text */
typedef struct {
    unsigned char pending[64];
    size_t pending_length;
    bool in_paste;
    char *paste;
    size_t paste_length, paste_capacity;
    uint64_t pending_since_ns;
} TuiInputParser;

void tui_parser_init(TuiInputParser *parser);
void tui_parser_free(TuiInputParser *parser);
void tui_parser_feed(TuiInputParser *parser, const unsigned char *data, size_t length,
                     TuiEmitFn emit, void *ctx);
/* Resolves a lone ESC (or an incomplete sequence) after `timeout_ms` of silence. */
void tui_parser_timeout(TuiInputParser *parser, uint64_t now_ns, int timeout_ms, TuiEmitFn emit, void *ctx);
bool tui_parser_has_pending(const TuiInputParser *parser);

/* ---------------------------------------------------------------- images */

typedef struct {
    int width, height;
    uint8_t *rgba;          /* width * height * 4 */
} TuiImage;

TuiImage *tui_image_new(int width, int height);
void tui_image_free(TuiImage *image);
/* PNG (RGBA8, stored deflate blocks: no zlib needed). Returns malloc'd bytes. */
unsigned char *tui_png_encode(const TuiImage *image, size_t *length);
/* Pixel difference: count of pixels whose channels differ by more than
 * `tolerance`, and the maximum channel difference. */
long tui_image_compare(const TuiImage *a, const TuiImage *b, int tolerance, int *max_delta);

/* Encoders of terminal image protocols (term-gfx). Each returns a malloc'd
 * escape sequence that draws `image` at the cursor into cols x rows cells. */
char *tui_kitty_encode(const TuiImage *image, unsigned id, int cols, int rows, size_t *length);
char *tui_sixel_encode(const TuiImage *image, size_t *length);
char *tui_iterm2_encode(const TuiImage *image, int cols, int rows, size_t *length);

/* ---------------------------------------------------------------- fonts */

typedef struct TuiFont TuiFont;
typedef struct {
    const char *family;     /* fontconfig pattern; NULL/"" = monospace */
    double size_pt;         /* 0 = 11 pt */
    double scale;           /* HiDPI factor; 0 = 1 */
    bool embedded;          /* force the embedded bitmap font (deterministic) */
    double gamma;           /* coverage gamma of FreeType glyphs; 0 = 1.2 */
    bool no_ligatures;      /* disable HarfBuzz shaping of runs */
} TuiFontOptions;

TuiFont *tui_font_open(const TuiFontOptions *options, char *err, size_t err_size);
void tui_font_close(TuiFont *font);
void tui_font_cell_size(const TuiFont *font, int *cell_w, int *cell_h);
/* "embedded", "freetype", "freetype+harfbuzz" */
const char *tui_font_engine(const TuiFont *font);

/* ---------------------------------------------------------------- backends */

typedef struct TuiBackend TuiBackend;

typedef struct {
    const char *renderer;   /* auto | gpu | term-gfx | term | soft (NULL = auto) */
    int in_fd, out_fd;      /* term backends; -1 = stdin/stdout */
    int cols, rows;         /* soft: grid; gpu: initial window size in cells */
    int color_depth;        /* 0 auto, 24 truecolor, 256, 16 */
    bool no_mouse;
    bool no_alt_screen;
    bool sync_output;       /* DEC 2026 even when not detected */
    bool no_vsync;          /* gpu: present without waiting for vblank */
    bool headless;          /* gpu: offscreen surface (tests, snapshots) */
    bool gui_preferred;     /* auto: try gpu even when started from a terminal */
    const char *title;
    TuiFontOptions font;
} TuiOptions;

typedef struct {
    char name[16];          /* the backend actually opened */
    char fallback[512];     /* why earlier candidates were skipped */
    int color_depth;
    bool sync_output, mouse, focus_events, bracketed_paste;
    bool kitty_graphics, sixel, iterm2;
    bool gpu, headless;
    char gl_version[96], gl_renderer[96], window_system[24];
    bool vulkan;
    double scale;
    int cell_w, cell_h;     /* pixels (gpu, soft) */
    char font_engine[24];
    char terminal[48];
} TuiCaps;

TuiBackend *tui_backend_open(const TuiOptions *options, char *err, size_t err_size);
void tui_backend_close(TuiBackend *backend);
const TuiCaps *tui_backend_caps(const TuiBackend *backend);
void tui_backend_size(TuiBackend *backend, int *cols, int *rows);
/* Applies the changed spans of `back` (vs `front`) and the cursor. */
typedef struct { int x, y; bool visible; bool block; } TuiCursor;
int tui_backend_present(TuiBackend *backend, const TuiBuffer *front, const TuiBuffer *back,
                        const TuiSpan *spans, size_t count, const TuiCursor *cursor, bool full);
/* Waits for input up to timeout_ms, emits events; returns <0 on fatal error. */
int tui_backend_pump(TuiBackend *backend, int timeout_ms, TuiEmitFn emit, void *ctx);
void tui_backend_wake(TuiBackend *backend);
/* Pixels of the last presented frame (gpu, soft); NULL elsewhere. */
TuiImage *tui_backend_snapshot(TuiBackend *backend);
/* Bytes written to the terminal since open (term backends). */
uint64_t tui_backend_bytes(const TuiBackend *backend);
/* Images (term-gfx, gpu, soft): placed at cell rect; id 1..255. */
int tui_backend_image(TuiBackend *backend, unsigned id, const TuiImage *image, TuiRect cells);
/* Leaves/re-enters the full-screen mode (to run an editor). */
void tui_backend_suspend(TuiBackend *backend);
void tui_backend_resume(TuiBackend *backend);
/* Clipboard (gpu: CLIPBOARD selection; terminals: OSC 52). */
int tui_backend_set_clipboard(TuiBackend *backend, const char *text);
void tui_backend_set_title(TuiBackend *backend, const char *title);
/* gpu/soft: change the scale (DPI) at run time; the grid size changes. */
int tui_backend_set_scale(TuiBackend *backend, double scale);

/* Detection without opening anything: which backends could work here. */
typedef struct {
    bool tty, display, gl_library, egl_library, x11_library, freetype, harfbuzz, fontconfig, vulkan_library;
    bool kitty, sixel, iterm2, truecolor, sync_output;
    char terminal[48];
} TuiProbe;
void tui_probe(TuiProbe *probe);
/* Comma separated list of backends compiled in. */
const char *tui_backends_built(void);

/* ---------------------------------------------------------------- widgets */

typedef struct TuiWidget TuiWidget;
typedef struct TuiWidgetClass {
    const char *name;
    /* Preferred size for the given space (may return 0 to use flex). */
    void (*measure)(TuiWidget *widget, int avail_w, int avail_h, int *w, int *h);
    void (*layout)(TuiWidget *widget);           /* containers: place children */
    void (*draw)(TuiWidget *widget, TuiBuffer *buffer, TuiCursor *cursor);
    bool (*event)(TuiWidget *widget, const TuiEvent *event);
    void (*destroy)(TuiWidget *widget);
    /* Animation: next frame deadline (0 = none). */
    uint64_t (*animate)(TuiWidget *widget, uint64_t now_ns);
} TuiWidgetClass;

struct TuiWidget {
    const TuiWidgetClass *cls;
    TuiWidget *parent;
    TuiWidget **children;
    size_t child_count, child_capacity;
    char id[32];
    TuiRect rect;           /* assigned by the parent's layout */
    int fixed;              /* box child: fixed size along the axis (0 = flex) */
    int flex;               /* box child: flex weight (default 1) */
    int min_size;           /* box child: minimum along the axis */
    int percent;            /* box child: share of the box (0 = none) */
    int hide_order;         /* adaptive: hidden first when space is short (0 = never) */
    bool hidden;            /* set by the application */
    bool squeezed;          /* set by the layout (adaptive hiding) */
    bool focusable, focused;
    TuiStyle style;         /* background accent of the area */
    void *data;             /* class data */
    void *user;
};

TuiWidget *tui_widget_new(const TuiWidgetClass *cls, const char *id, size_t data_size);
void tui_widget_free(TuiWidget *widget);
int tui_widget_add(TuiWidget *parent, TuiWidget *child);
TuiWidget *tui_widget_find(TuiWidget *root, const char *id);
bool tui_widget_visible(const TuiWidget *widget);
/* Lays out and draws the tree rooted at `root` into `buffer`. */
void tui_widget_render(TuiWidget *root, TuiBuffer *buffer, TuiCursor *cursor);
/* Dispatches to the deepest visible widget under the mouse, or to the focused
 * one for keys; bubbles to parents. Returns true when handled. */
bool tui_widget_dispatch(TuiWidget *root, const TuiEvent *event);
TuiWidget *tui_widget_at(TuiWidget *root, int x, int y);
uint64_t tui_widget_animate(TuiWidget *root, uint64_t now_ns);
void tui_widget_focus(TuiWidget *root, TuiWidget *widget);
TuiWidget *tui_widget_focused(TuiWidget *root);
/* Moves focus to the next/previous visible focusable widget. */
void tui_widget_focus_next(TuiWidget *root, int direction);

/* Containers. A box lays children along its axis: fixed sizes first, then
 * percentages, then flex weights; when space is short, children with the
 * highest hide_order are squeezed out first (responsive columns). A stack
 * draws all visible children over the same rect (overlays, modals). */
TuiWidget *tui_hbox(const char *id);
TuiWidget *tui_vbox(const char *id);
TuiWidget *tui_stack(const char *id);
void tui_box_set_gap(TuiWidget *box, int gap);
void tui_box_set_padding(TuiWidget *box, int top, int right, int bottom, int left);

/* Label: one or more lines of text (wrapped), aligned. */
TuiWidget *tui_label(const char *id, const char *text, TuiStyle style);
void tui_label_set(TuiWidget *label, const char *text);
void tui_label_set_style(TuiWidget *label, TuiStyle style);
enum { TUI_ALIGN_LEFT = 0, TUI_ALIGN_CENTER = 1, TUI_ALIGN_RIGHT = 2 };
void tui_label_set_align(TuiWidget *label, int align);

/* List: rows from a data source; selection, scrolling, mouse, two lines per
 * row optional (title + meta). */
typedef struct {
    const char *icon;       /* may be NULL */
    TuiColor icon_color;
    const char *text;
    const char *meta;       /* second line, may be NULL */
    const char *right;      /* right-aligned badge, may be NULL */
    TuiStyle style;         /* text style (bg KEEP = list bg) */
    int indent;             /* tree depth */
    bool disabled;
} TuiListRow;
typedef struct {
    size_t (*count)(void *ctx);
    void (*row)(void *ctx, size_t index, TuiListRow *out);
    void (*activate)(void *ctx, size_t index);       /* Enter / click */
    void *ctx;
} TuiListSource;
TuiWidget *tui_list(const char *id, TuiListSource source, bool two_line);
size_t tui_list_selected(const TuiWidget *list);
void tui_list_select(TuiWidget *list, size_t index);
void tui_list_set_placeholder(TuiWidget *list, const char *text);
size_t tui_list_scroll(const TuiWidget *list);

/* Tree: a list whose rows carry depth and expandable state. */
typedef struct {
    size_t (*count)(void *ctx);                      /* visible nodes */
    void (*node)(void *ctx, size_t index, TuiListRow *out, bool *expandable, bool *expanded);
    void (*toggle)(void *ctx, size_t index);
    void (*activate)(void *ctx, size_t index);
    void *ctx;
} TuiTreeSource;
TuiWidget *tui_tree(const char *id, TuiTreeSource source);

/* Text view: scrollable lines with optional per-line styling (code, diff). */
typedef struct {
    size_t (*count)(void *ctx);
    /* Returns the line's bytes; fills style/gutter. */
    const char *(*line)(void *ctx, size_t index, size_t *length, TuiStyle *style, char gutter[8]);
    void *ctx;
} TuiTextSource;
TuiWidget *tui_textview(const char *id, TuiTextSource source);
void tui_textview_scroll_to(TuiWidget *view, size_t line);
size_t tui_textview_scroll(const TuiWidget *view);
void tui_textview_set_wrap(TuiWidget *view, bool wrap);
void tui_textview_set_hscroll(TuiWidget *view, int columns);

/* Input: a rectangular editor of one logical line (soft-wrapped), cursor,
 * history-less; Enter calls submit. */
typedef void (*TuiSubmitFn)(void *ctx, const char *text);
TuiWidget *tui_input(const char *id, const char *placeholder);
void tui_input_set_text(TuiWidget *input, const char *text);
const char *tui_input_text(const TuiWidget *input);
void tui_input_set_placeholder(TuiWidget *input, const char *text);
void tui_input_on_submit(TuiWidget *input, TuiSubmitFn fn, void *ctx);
bool tui_input_insert(TuiWidget *input, const char *text);
void tui_input_backspace(TuiWidget *input);
void tui_input_clear(TuiWidget *input);
void tui_input_set_secret(TuiWidget *input, bool secret);
size_t tui_input_cursor(const TuiWidget *input);

/* Tiles: the chat timeline. Each tile has a header line (icon, title, state
 * arrow) and a body; collapsed tiles show only the header. Expanding and
 * collapsing is animated; a streaming tile shows an animated icon. */
typedef struct {
    const char *title;
    const char *icon;           /* drawn before the title in icon_color; may be NULL */
    TuiColor icon_color;
    const char *meta;           /* right-aligned in the header (tokens, time); may be NULL */
    const char *body;           /* may be NULL */
    size_t body_length;
    TuiStyle header, body_style;
    bool expanded, streaming, selected, user;   /* user: a framed rectangle (bg accent) */
    int depth;                  /* nested (orchestrator group) */
    uint64_t key;               /* stable identity for animations */
} TuiTileView;
typedef struct {
    size_t (*count)(void *ctx);
    void (*tile)(void *ctx, size_t index, TuiTileView *out);
    void (*toggle)(void *ctx, size_t index);
    void (*select)(void *ctx, size_t index);
    void *ctx;
} TuiTileSource;
TuiWidget *tui_tiles(const char *id, TuiTileSource source);
/* Follow the end of the timeline (stream tail) until the user scrolls up. */
void tui_tiles_follow(TuiWidget *tiles, bool follow);
bool tui_tiles_following(const TuiWidget *tiles);
void tui_tiles_scroll_by(TuiWidget *tiles, int lines);
void tui_tiles_reveal(TuiWidget *tiles, size_t index);
size_t tui_tiles_index_at(TuiWidget *tiles, int y);
void tui_tiles_set_placeholder(TuiWidget *tiles, const char *text);
void tui_tiles_set_animation(TuiWidget *tiles, bool enabled);

/* Tabs: a bar of tabs (pinned first) above the active tab's content. */
typedef struct {
    size_t (*count)(void *ctx);
    void (*tab)(void *ctx, size_t index, const char **title, bool *pinned, bool *modified);
    void (*activate)(void *ctx, size_t index);
    void (*close)(void *ctx, size_t index);
    void *ctx;
} TuiTabSource;
TuiWidget *tui_tabs(const char *id, TuiTabSource source, TuiWidget *content);
void tui_tabs_set_active(TuiWidget *tabs, size_t index);
size_t tui_tabs_active(const TuiWidget *tabs);

/* Modal: centered over its stack; width as a share of the parent (percent)
 * capped at max_cols; height = content's preferred height. */
TuiWidget *tui_modal(const char *id, TuiWidget *content, int percent, int max_cols);

/* Spinner frames for streaming indicators. */
const char *tui_spinner_frame(uint64_t now_ns);

/* ---------------------------------------------------------------- app */

typedef struct TuiApp TuiApp;
/* Called on the render thread with the app lock held. */
typedef void (*TuiDrawFn)(void *user, TuiBuffer *buffer, TuiCursor *cursor, uint64_t now_ns,
                          uint64_t *next_frame_ns);

typedef struct {
    uint64_t frames, skipped, full_redraws;
    uint64_t bytes;             /* written to the terminal */
    uint64_t cells;             /* changed cells sent */
    double frame_ms_p50, frame_ms_p95, frame_ms_p99, frame_ms_max;
    double input_ms_p50, input_ms_p95, input_ms_p99;  /* event -> next presented frame */
    double fps;                 /* over the last second */
} TuiStats;

TuiApp *tui_app_new(TuiBackend *backend, TuiDrawFn draw, void *user);
/* Starts the render and input threads. */
int tui_app_start(TuiApp *app);
void tui_app_stop(TuiApp *app);
void tui_app_free(TuiApp *app);
void tui_app_lock(TuiApp *app);         /* recursive */
void tui_app_unlock(TuiApp *app);
void tui_app_invalidate(TuiApp *app);   /* cheap; coalesced into the next frame */
void tui_app_redraw_full(TuiApp *app);
/* Blocks until a frame containing every change made before the call is on
 * screen (tests, before suspending). */
void tui_app_flush(TuiApp *app, int timeout_ms);
/* 1 = event, 0 = timeout. Caller frees with tui_event_free. */
int tui_app_wait_event(TuiApp *app, TuiEvent *event, int timeout_ms);
void tui_app_post(TuiApp *app, const TuiEvent *event);
void tui_app_size(TuiApp *app, int *cols, int *rows);
void tui_app_set_fps(TuiApp *app, int fps);
void tui_app_suspend(TuiApp *app);
void tui_app_resume(TuiApp *app);
TuiStats tui_app_stats(TuiApp *app);
void tui_app_reset_stats(TuiApp *app);
TuiBackend *tui_app_backend(TuiApp *app);
/* Text dump of the front buffer (what is on screen), one line per row. */
char *tui_app_screen_text(TuiApp *app);

#ifdef __cplusplus
}
#endif
#endif
