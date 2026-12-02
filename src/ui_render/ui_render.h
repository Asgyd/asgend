/* Offscreen renderer of Connector surfaces (spec §9.2, §14 `soft` backend).
 *
 * Content (plain text, or an HTML subset that is sanitized: scripts, styles,
 * frames and event attributes are dropped) is laid out into a grid of cells,
 * like a terminal; the grid is the single source for the image (rasterized
 * with an embedded bitmap font in the Catppuccin palette), the text dump and
 * the semantic tree, so the three always agree. Rendering is deterministic:
 * the same input gives the same pixels on every machine.
 *
 * Secrets: elements marked data-secret, password inputs and values that look
 * like keys or tokens are masked in all three outputs.
 */
#ifndef ASGEND_UI_RENDER_H
#define ASGEND_UI_RENDER_H

#include <json-c/json.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum { UI_THEME_DARK = 0, UI_THEME_LIGHT = 1 } UiTheme;

enum { UI_ATTR_BOLD = 1, UI_ATTR_UNDERLINE = 2, UI_ATTR_MASKED = 4, UI_ATTR_ITALIC = 8 };

/* Palette roles; colors come from the theme. */
enum {
    UI_C_BASE, UI_C_MANTLE, UI_C_CRUST, UI_C_SURFACE0, UI_C_SURFACE1, UI_C_OVERLAY0, UI_C_TEXT, UI_C_SUBTEXT,
    UI_C_BLUE, UI_C_MAUVE, UI_C_RED, UI_C_GREEN, UI_C_YELLOW, UI_C_PEACH, UI_C_TEAL, UI_C_LAVENDER, UI_C_COUNT
};

typedef struct {
    uint32_t cp;
    uint8_t fg, bg, attrs;
} UiCell;

typedef struct {
    int cols, rows;
    UiCell *cells;
    json_object *nodes;     /* semantic nodes: {role, text, x, y, w, h, ...} in cells */
    json_object *issues;    /* accessibility findings */
    int masked;             /* masked cells */
    int removed;            /* dropped unsafe elements */
} UiScreen;

typedef struct {
    const char *title;      /* tab title */
    const char *badge;
    const char *kind;       /* text | html | url */
    const char *content;    /* text or HTML; for url: an optional description */
    const char *url;
    const char *owner;      /* Connector id */
    bool focused;           /* the active tab */
} UiPanel;

typedef struct {
    int width, height;
    uint8_t *rgb;           /* width * height * 3 */
} UiImage;

typedef struct {
    long changed_pixels;
    int changed_cells;      /* -1 when screens were not compared */
    int x, y, w, h;         /* bounding box of the change in pixels (w = 0: none) */
} UiDiff;

/* rows = 0: as tall as the content (at most 400 rows). */
UiScreen *ui_render_panel(const UiPanel *panel, int cols, int rows);
/* items: [{item_id, text, tone}] -> one status line. */
UiScreen *ui_render_status(json_object *items, int cols);
void ui_screen_free(UiScreen *screen);
/* UTF-8 text of the grid, one line per row, masked cells as '•'. */
char *ui_screen_text(const UiScreen *screen);
/* {cols, rows, cell: {w, h}, nodes: [... with px rects for scale], issues, masked, removed} */
json_object *ui_screen_tree(const UiScreen *screen, double scale);
int ui_screen_diff_cells(const UiScreen *a, const UiScreen *b);

UiImage *ui_rasterize(const UiScreen *screen, UiTheme theme);
UiImage *ui_image_crop(const UiImage *image, int x, int y, int w, int h);
/* Box-filter scaling (0 < factor <= 4). */
UiImage *ui_image_scale(const UiImage *image, double factor);
/* Highlights differences of b against a (sizes may differ: compared on the overlap). */
UiImage *ui_image_diff(const UiImage *a, const UiImage *b, UiDiff *out);
void ui_image_free(UiImage *image);
/* PNG (RGB8). Returns malloc'd bytes. */
unsigned char *ui_png_encode(const UiImage *image, size_t *length);
/* PNG decoder for 8-bit gray, RGB, gray+alpha and RGBA, not interlaced
   (alpha is composited over black). NULL with err on anything else. */
UiImage *ui_png_decode(const unsigned char *data, size_t length, char *err, size_t err_size);
/* Fill a rectangle (masking a secret in a foreign image). */
void ui_image_fill(UiImage *image, int x, int y, int w, int h, uint8_t r, uint8_t g, uint8_t b);
/* SHA-256 hex of the pixels (golden tests). */
void ui_image_hash(const UiImage *image, char out[65]);
int ui_cell_width(void);
int ui_cell_height(void);

#endif
