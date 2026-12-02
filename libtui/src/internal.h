/* libtui internals shared by the backends. */
#ifndef LIBTUI_INTERNAL_H
#define LIBTUI_INTERNAL_H

#include "libtui.h"

#include <pthread.h>
#include <stdio.h>

uint64_t tui_now_ns(void);
void tui_errf(char *err, size_t size, const char *fmt, ...) __attribute__((format(printf, 3, 4)));

/* Growable byte buffer for escape output. */
typedef struct { char *data; size_t length, capacity; bool failed; } TuiOut;
void tui_out_reserve(TuiOut *out, size_t extra);
void tui_out_put(TuiOut *out, const char *data, size_t length);
void tui_out_str(TuiOut *out, const char *text);
void tui_out_fmt(TuiOut *out, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void tui_out_free(TuiOut *out);
char *tui_base64(const unsigned char *data, size_t length, size_t *out_length);

/* Backend vtable. */
typedef struct TuiBackendOps {
    const char *name;
    int (*open)(TuiBackend *backend, const TuiOptions *options, char *err, size_t err_size);
    void (*close)(TuiBackend *backend);
    void (*size)(TuiBackend *backend, int *cols, int *rows);
    int (*present)(TuiBackend *backend, const TuiBuffer *front, const TuiBuffer *back,
                   const TuiSpan *spans, size_t count, const TuiCursor *cursor, bool full);
    int (*pump)(TuiBackend *backend, int timeout_ms, TuiEmitFn emit, void *ctx);
    void (*wake)(TuiBackend *backend);
    TuiImage *(*snapshot)(TuiBackend *backend);
    int (*image)(TuiBackend *backend, unsigned id, const TuiImage *image, TuiRect cells);
    void (*suspend)(TuiBackend *backend);
    void (*resume)(TuiBackend *backend);
    int (*clipboard)(TuiBackend *backend, const char *text);
    void (*title)(TuiBackend *backend, const char *title);
    int (*scale)(TuiBackend *backend, double scale);
} TuiBackendOps;

struct TuiBackend {
    const TuiBackendOps *ops;
    TuiCaps caps;
    TuiOptions options;
    char title[128];
    char font_family[128];
    uint64_t bytes;
    void *impl;
};

extern const TuiBackendOps TUI_TERM_OPS;
extern const TuiBackendOps TUI_SOFT_OPS;
#ifdef LIBTUI_WITH_GPU
extern const TuiBackendOps TUI_GPU_OPS;
#endif

/* Terminal detection (env + optional query replies). */
void tui_term_detect(TuiProbe *probe);

/* Glyph atlas shared by soft and gpu. A glyph is an alpha (or RGBA for color
 * emoji) bitmap covering `cells` cells; slots are allocated in an atlas
 * texture of fixed cell-sized tiles. */
typedef struct {
    int x, y;           /* atlas position (pixels) */
    int cells;          /* 1 or 2 (wide, ligature parts are split per cell) */
    bool color;         /* RGBA emoji */
} TuiGlyphSlot;

typedef struct TuiAtlas TuiAtlas;
struct TuiAtlas {
    int width, height;      /* pixels */
    uint8_t *pixels;        /* RGBA; alpha-only glyphs store coverage in all channels */
    int cell_w, cell_h;
    int next_x, next_y;
    bool dirty;
    int dirty_y0, dirty_y1; /* rows changed since the last upload */
    /* hash map (cp|style) -> slot */
    uint64_t *keys;
    TuiGlyphSlot *slots;
    size_t capacity, count;
};

TuiAtlas *tui_atlas_new(const TuiFont *font);
void tui_atlas_free(TuiAtlas *atlas);
/* Rasterizes on demand. Returns NULL for blank glyphs (space). */
const TuiGlyphSlot *tui_atlas_glyph(TuiAtlas *atlas, TuiFont *font, uint32_t cp, uint16_t attr);
/* Ligatures: shapes a run of cells and returns per-cell glyph overrides
 * (atlas slots of ligature slices); 0 cells changed when shaping is off. */
int tui_font_shape_row(TuiFont *font, TuiAtlas *atlas, const TuiCell *cells, int count,
                       const TuiGlyphSlot **out);

/* Software composition of one cell into an RGBA image (soft backend and
 * the reference for gpu golden tests). */
void tui_soft_draw_cell(TuiImage *image, const TuiAtlas *atlas, const TuiGlyphSlot *slot,
                        int px, int py, const TuiCell *cell, int cell_w, int cell_h);
TuiColor tui_cell_fg(const TuiCell *cell);
TuiColor tui_cell_bg(const TuiCell *cell);

/* Image placements kept by soft/gpu backends. */
typedef struct { unsigned id; TuiImage *image; TuiRect cells; } TuiPlacement;

#endif
