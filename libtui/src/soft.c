/* soft backend: offscreen software rasterizer of the cell grid. It is the
 * reference for the gpu backend (same atlas, same blending) and the
 * renderer for CI, golden tests and asgend-mcp-ui. */
#include "internal.h"

#include <stdlib.h>
#include <string.h>

TuiColor tui_cell_fg(const TuiCell *cell) {
    TuiColor fg = cell->fg == TUI_COLOR_DEFAULT ? tui_role(TUI_TEXT) : cell->fg;
    TuiColor bg = cell->bg == TUI_COLOR_DEFAULT ? tui_role(TUI_BASE) : cell->bg;
    if (cell->attr & TUI_ATTR_REVERSE) { TuiColor t = fg; fg = bg; bg = t; }
    if (cell->attr & TUI_ATTR_DIM) fg = tui_mix(fg, bg, 0.45);
    return fg & 0xffffff;
}

TuiColor tui_cell_bg(const TuiCell *cell) {
    TuiColor fg = cell->fg == TUI_COLOR_DEFAULT ? tui_role(TUI_TEXT) : cell->fg;
    TuiColor bg = cell->bg == TUI_COLOR_DEFAULT ? tui_role(TUI_BASE) : cell->bg;
    return ((cell->attr & TUI_ATTR_REVERSE) ? fg : bg) & 0xffffff;
}

static inline uint8_t blend(unsigned bg, unsigned fg, unsigned a) {
    return (uint8_t)((bg * (255 - a) + fg * a + 127) / 255);
}

/* Draws one cell (or a wide cell) at pixel (px, py). `slot` may be NULL. */
void tui_soft_draw_cell(TuiImage *image, const TuiAtlas *atlas, const TuiGlyphSlot *slot,
                        int px, int py, const TuiCell *cell, int cell_w, int cell_h) {
    TuiColor fg = tui_cell_fg(cell), bg = tui_cell_bg(cell);
    int cells = cell->width == 2 ? 2 : 1;
    int w = cells * cell_w;
    unsigned fr = (fg >> 16) & 0xff, fgc = (fg >> 8) & 0xff, fb = fg & 0xff;
    unsigned br = (bg >> 16) & 0xff, bgc = (bg >> 8) & 0xff, bb = bg & 0xff;
    int underline_y = cell_h - 1 - (cell_h >= 24 ? 2 : 1);
    int strike_y = cell_h / 2;
    for (int y = 0; y < cell_h; ++y) {
        int iy = py + y;
        if (iy < 0 || iy >= image->height) continue;
        uint8_t *dst = image->rgba + ((size_t)iy * (size_t)image->width + (size_t)px) * 4;
        const uint8_t *src = slot ? atlas->pixels + ((size_t)(slot->y + y) * (size_t)atlas->width + (size_t)slot->x) * 4
                                  : NULL;
        int slot_w = slot ? slot->cells * cell_w : 0;
        bool line = ((cell->attr & TUI_ATTR_UNDERLINE) && y == underline_y) ||
                    ((cell->attr & TUI_ATTR_STRIKE) && y == strike_y);
        for (int x = 0; x < w; ++x) {
            if (px + x < 0 || px + x >= image->width) continue;
            uint8_t *d = dst + (size_t)x * 4;
            unsigned r = br, g = bgc, b = bb;
            if (src && x < slot_w) {
                const uint8_t *s = src + (size_t)x * 4;
                if (slot->color) {
                    r = blend(br, s[0], s[3]); g = blend(bgc, s[1], s[3]); b = blend(bb, s[2], s[3]);
                } else if (s[3]) {
                    r = blend(br, fr, s[3]); g = blend(bgc, fgc, s[3]); b = blend(bb, fb, s[3]);
                }
            }
            if (line) { r = fr; g = fgc; b = fb; }
            d[0] = (uint8_t)r; d[1] = (uint8_t)g; d[2] = (uint8_t)b; d[3] = 255;
        }
    }
}

typedef struct {
    TuiFont *font;
    TuiAtlas *atlas;
    TuiImage *frame;
    int cols, rows, cell_w, cell_h;
    TuiPlacement placements[16];
    size_t placement_count;
    TuiCursor last_cursor;
    pthread_mutex_t lock;
    pthread_cond_t cond;
    int wake_pending;
    double scale;
    bool resized;
} SoftImpl;

static int soft_alloc(TuiBackend *backend, SoftImpl *s, char *err, size_t err_size) {
    TuiFontOptions font_options = backend->options.font;
    font_options.family = backend->font_family[0] ? backend->font_family : NULL;
    font_options.scale = s->scale;
    char font_err[256] = "";
    TuiFont *font = tui_font_open(&font_options, font_err, sizeof(font_err));
    if (!font) { tui_errf(err, err_size, "font: %s", font_err); return -1; }
    TuiAtlas *atlas = tui_atlas_new(font);
    if (!atlas) { tui_font_close(font); tui_errf(err, err_size, "atlas allocation failed"); return -1; }
    tui_font_cell_size(font, &s->cell_w, &s->cell_h);
    TuiImage *frame = tui_image_new(s->cols * s->cell_w, s->rows * s->cell_h);
    if (!frame) { tui_atlas_free(atlas); tui_font_close(font); tui_errf(err, err_size, "frame allocation failed"); return -1; }
    tui_atlas_free(s->atlas);
    tui_font_close(s->font);
    tui_image_free(s->frame);
    s->font = font;
    s->atlas = atlas;
    s->frame = frame;
    backend->caps.cell_w = s->cell_w;
    backend->caps.cell_h = s->cell_h;
    backend->caps.scale = s->scale;
    (void)snprintf(backend->caps.font_engine, sizeof(backend->caps.font_engine), "%s", tui_font_engine(font));
    return 0;
}

static int soft_open(TuiBackend *backend, const TuiOptions *options, char *err, size_t err_size) {
    SoftImpl *s = calloc(1, sizeof(*s));
    if (!s) return -1;
    s->cols = options->cols > 0 ? options->cols : 80;
    s->rows = options->rows > 0 ? options->rows : 24;
    s->scale = options->font.scale > 0 ? options->font.scale : 1.0;
    pthread_mutex_init(&s->lock, NULL);
    pthread_cond_init(&s->cond, NULL);
    backend->impl = s;
    if (soft_alloc(backend, s, err, err_size) != 0) {
        pthread_mutex_destroy(&s->lock);
        pthread_cond_destroy(&s->cond);
        free(s);
        backend->impl = NULL;
        return -1;
    }
    backend->caps.color_depth = 24;
    backend->caps.headless = true;
    backend->caps.mouse = true;
    (void)snprintf(backend->caps.terminal, sizeof(backend->caps.terminal), "offscreen");
    return 0;
}

static void soft_close(TuiBackend *backend) {
    SoftImpl *s = backend->impl;
    if (!s) return;
    for (size_t i = 0; i < s->placement_count; ++i) tui_image_free(s->placements[i].image);
    tui_atlas_free(s->atlas);
    tui_font_close(s->font);
    tui_image_free(s->frame);
    pthread_mutex_destroy(&s->lock);
    pthread_cond_destroy(&s->cond);
    free(s);
    backend->impl = NULL;
}

static void soft_size(TuiBackend *backend, int *cols, int *rows) {
    SoftImpl *s = backend->impl;
    *cols = s->cols;
    *rows = s->rows;
}

static void draw_image_scaled(TuiImage *frame, const TuiImage *image, int x0, int y0, int w, int h) {
    if (w <= 0 || h <= 0) return;
    /* fit keeping the aspect ratio, nearest neighbour */
    double sx = (double)w / image->width, sy = (double)h / image->height;
    double s = sx < sy ? sx : sy;
    int dw = (int)(image->width * s), dh = (int)(image->height * s);
    int ox = x0 + (w - dw) / 2, oy = y0 + (h - dh) / 2;
    for (int y = 0; y < dh; ++y) {
        int sy0 = (int)(y / s);
        if (oy + y < 0 || oy + y >= frame->height || sy0 >= image->height) continue;
        for (int x = 0; x < dw; ++x) {
            int sx0 = (int)(x / s);
            if (ox + x < 0 || ox + x >= frame->width || sx0 >= image->width) continue;
            const uint8_t *src = image->rgba + ((size_t)sy0 * (size_t)image->width + (size_t)sx0) * 4;
            uint8_t *dst = frame->rgba + ((size_t)(oy + y) * (size_t)frame->width + (size_t)(ox + x)) * 4;
            for (int c = 0; c < 3; ++c) dst[c] = blend(dst[c], src[c], src[3]);
        }
    }
}

static void draw_row(SoftImpl *s, const TuiBuffer *back, int row, int x0, int x1) {
    const TuiCell *cells = &back->cells[(size_t)row * (size_t)back->cols];
    const TuiGlyphSlot *shaped[4096];
    int n = back->cols < 4096 ? back->cols : 4096;
    bool any = tui_font_shape_row(s->font, s->atlas, cells, n, shaped) > 0;
    if (any) { x0 = 0; x1 = back->cols; }   /* ligatures depend on neighbors */
    for (int x = x0; x < x1 && x < back->cols; ++x) {
        const TuiCell *c = &cells[x];
        if (c->width == 0) continue;
        const TuiGlyphSlot *slot = (any && x < n && shaped[x]) ? shaped[x] : tui_atlas_glyph(s->atlas, s->font, c->cp, c->attr);
        tui_soft_draw_cell(s->frame, s->atlas, slot, x * s->cell_w, row * s->cell_h, c, s->cell_w, s->cell_h);
    }
}

static void draw_cursor(SoftImpl *s, const TuiBuffer *back, const TuiCursor *cursor) {
    if (!cursor || !cursor->visible || cursor->x < 0 || cursor->y < 0 || cursor->x >= back->cols ||
        cursor->y >= back->rows)
        return;
    TuiCell cell = back->cells[(size_t)cursor->y * (size_t)back->cols + (size_t)cursor->x];
    if (cell.width == 0) return;
    if (cursor->block) {
        cell.attr ^= TUI_ATTR_REVERSE;
        const TuiGlyphSlot *slot = tui_atlas_glyph(s->atlas, s->font, cell.cp, cell.attr);
        tui_soft_draw_cell(s->frame, s->atlas, slot, cursor->x * s->cell_w, cursor->y * s->cell_h, &cell, s->cell_w,
                           s->cell_h);
    } else {
        TuiColor fg = tui_cell_fg(&cell);
        int bar = s->cell_w >= 14 ? 2 : 1;
        for (int y = 0; y < s->cell_h; ++y)
            for (int x = 0; x < bar; ++x) {
                uint8_t *d = s->frame->rgba +
                             ((size_t)(cursor->y * s->cell_h + y) * (size_t)s->frame->width + (size_t)(cursor->x * s->cell_w + x)) * 4;
                d[0] = (uint8_t)(fg >> 16); d[1] = (uint8_t)(fg >> 8); d[2] = (uint8_t)fg;
            }
    }
}

static int soft_present(TuiBackend *backend, const TuiBuffer *front, const TuiBuffer *back,
                        const TuiSpan *spans, size_t count, const TuiCursor *cursor, bool full) {
    (void)front;
    SoftImpl *s = backend->impl;
    pthread_mutex_lock(&s->lock);
    if (back->cols != s->cols || back->rows != s->rows) {
        TuiImage *frame = tui_image_new(back->cols * s->cell_w, back->rows * s->cell_h);
        if (!frame) { pthread_mutex_unlock(&s->lock); return -1; }
        tui_image_free(s->frame);
        s->frame = frame;
        s->cols = back->cols;
        s->rows = back->rows;
        full = true;
    }
    /* The previous cursor cell is restored by redrawing it. */
    TuiCursor old = s->last_cursor;
    if (full) {
        for (int y = 0; y < back->rows; ++y) draw_row(s, back, y, 0, back->cols);
    } else {
        for (size_t i = 0; i < count; ++i) draw_row(s, back, spans[i].row, spans[i].x0, spans[i].x1);
        if (old.visible && old.y >= 0 && old.y < back->rows) draw_row(s, back, old.y, old.x > 0 ? old.x - 1 : 0, old.x + 2);
    }
    for (size_t i = 0; i < s->placement_count; ++i) {
        TuiPlacement *p = &s->placements[i];
        draw_image_scaled(s->frame, p->image, p->cells.x * s->cell_w, p->cells.y * s->cell_h, p->cells.w * s->cell_w,
                          p->cells.h * s->cell_h);
    }
    draw_cursor(s, back, cursor);
    s->last_cursor = cursor ? *cursor : (TuiCursor){0, 0, false, false};
    pthread_mutex_unlock(&s->lock);
    return 0;
}

static int soft_pump(TuiBackend *backend, int timeout_ms, TuiEmitFn emit, void *ctx) {
    SoftImpl *s = backend->impl;
    pthread_mutex_lock(&s->lock);
    if (!s->wake_pending && timeout_ms != 0) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        int ms = timeout_ms < 0 ? 1000 : timeout_ms;
        ts.tv_sec += ms / 1000;
        ts.tv_nsec += (long)(ms % 1000) * 1000000L;
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec += 1; ts.tv_nsec -= 1000000000L; }
        (void)pthread_cond_timedwait(&s->cond, &s->lock, &ts);
    }
    s->wake_pending = 0;
    bool resized = s->resized;
    s->resized = false;
    int cols = s->cols, rows = s->rows;
    pthread_mutex_unlock(&s->lock);
    if (resized) {
        TuiEvent ev = {.type = TUI_EV_RESIZE, .cols = cols, .rows = rows, .time_ns = tui_now_ns()};
        emit(ctx, &ev);
    }
    return 0;
}

static void soft_wake(TuiBackend *backend) {
    SoftImpl *s = backend->impl;
    pthread_mutex_lock(&s->lock);
    s->wake_pending = 1;
    pthread_cond_broadcast(&s->cond);
    pthread_mutex_unlock(&s->lock);
}

static TuiImage *soft_snapshot(TuiBackend *backend) {
    SoftImpl *s = backend->impl;
    pthread_mutex_lock(&s->lock);
    TuiImage *copy = tui_image_new(s->frame->width, s->frame->height);
    if (copy) memcpy(copy->rgba, s->frame->rgba, (size_t)s->frame->width * (size_t)s->frame->height * 4);
    pthread_mutex_unlock(&s->lock);
    return copy;
}

static int soft_image(TuiBackend *backend, unsigned id, const TuiImage *image, TuiRect cells) {
    SoftImpl *s = backend->impl;
    pthread_mutex_lock(&s->lock);
    size_t slot = s->placement_count;
    for (size_t i = 0; i < s->placement_count; ++i)
        if (s->placements[i].id == id) slot = i;
    int rc = 0;
    if (!image) {
        if (slot < s->placement_count) {
            tui_image_free(s->placements[slot].image);
            s->placements[slot] = s->placements[--s->placement_count];
        }
    } else if (slot == s->placement_count && s->placement_count >= 16) {
        rc = -1;
    } else {
        TuiImage *copy = tui_image_new(image->width, image->height);
        if (!copy) rc = -1;
        else {
            memcpy(copy->rgba, image->rgba, (size_t)image->width * (size_t)image->height * 4);
            if (slot == s->placement_count) { ++s->placement_count; s->placements[slot].image = NULL; }
            tui_image_free(s->placements[slot].image);
            s->placements[slot] = (TuiPlacement){id, copy, cells};
        }
    }
    pthread_mutex_unlock(&s->lock);
    return rc;
}

static int soft_scale(TuiBackend *backend, double scale) {
    SoftImpl *s = backend->impl;
    pthread_mutex_lock(&s->lock);
    double old = s->scale;
    s->scale = scale;
    char err[160];
    int rc = soft_alloc(backend, s, err, sizeof(err));
    if (rc != 0) s->scale = old;
    else s->resized = true;
    pthread_mutex_unlock(&s->lock);
    soft_wake(backend);
    return rc;
}

const TuiBackendOps TUI_SOFT_OPS = {
    .name = "soft", .open = soft_open, .close = soft_close, .size = soft_size, .present = soft_present,
    .pump = soft_pump, .wake = soft_wake, .snapshot = soft_snapshot, .image = soft_image, .scale = soft_scale,
};
