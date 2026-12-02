/* Fonts and the glyph atlas shared by the soft and gpu backends.
 *
 * Engines: the embedded bitmap font (DejaVu Sans Mono rasterized at 9x18,
 * deterministic, always available) and FreeType (+ fontconfig discovery and
 * fallback fonts, + HarfBuzz shaping for ligatures, color emoji via
 * FT_LOAD_COLOR). Box drawing and block elements are drawn procedurally so
 * they join across cells in every engine. */
#include "internal.h"
#include "ui_render_font.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifdef LIBTUI_WITH_FREETYPE
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_OUTLINE_H
#include FT_BITMAP_H
#endif
#ifdef LIBTUI_WITH_HARFBUZZ
#include <hb-ft.h>
#include <hb.h>
#endif
#ifdef LIBTUI_WITH_FONTCONFIG
#include <fontconfig/fontconfig.h>
#endif

#define MAX_FALLBACK 8

enum { STYLE_REGULAR = 0, STYLE_BOLD = 1, STYLE_ITALIC = 2 };

struct TuiFont {
    bool freetype;
    int cell_w, cell_h, ascent;
    int scale;                  /* embedded: integer upscale */
    uint8_t lut[256];           /* gamma */
    bool ligatures;
    char engine[24];
    pthread_mutex_t lock;
#ifdef LIBTUI_WITH_FREETYPE
    FT_Library library;
    FT_Face faces[4];           /* regular, bold, italic, bold italic (NULL = synthesized) */
    bool synth_bold[4], synth_italic[4];
    FT_Face fallback[MAX_FALLBACK];
    char fallback_path[MAX_FALLBACK][256];
    size_t fallback_count;
    double dpi;
    double size_pt;
#ifdef LIBTUI_WITH_HARFBUZZ
    hb_font_t *hb[4];
    hb_buffer_t *hb_buffer;
#endif
#endif
};

/* ---------------------------------------------------------------- embedded */

static const UiGlyph *embedded_glyph(uint32_t cp) {
    size_t lo = 0, hi = UI_FONT_GLYPH_COUNT;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (UI_FONT_GLYPHS[mid].codepoint == cp) return &UI_FONT_GLYPHS[mid];
        if (UI_FONT_GLYPHS[mid].codepoint < cp) lo = mid + 1;
        else hi = mid;
    }
    return NULL;
}

/* Procedural glyphs: coverage of pixel (px, py) in a w x h cell, or -1 if
 * `cp` is not drawn procedurally. */
static int procedural_coverage(uint32_t cp, int px, int py, int w, int h) {
    if (cp < 0x2500 || cp > 0x259F) return -1;
    int t = w >= 14 ? 2 : 1;                     /* line thickness */
    int mx = (w - t) / 2, my = (h - t) / 2;
    bool hline = py >= my && py < my + t, vline = px >= mx && px < mx + t;
    bool left = px < mx + t, right = px >= mx, up = py < my + t, down = py >= my;
    switch (cp) {
    case 0x2500: return hline ? 255 : 0;
    case 0x2502: return vline ? 255 : 0;
    case 0x250C: return (hline && right) || (vline && down) ? 255 : 0;
    case 0x2510: return (hline && left) || (vline && down) ? 255 : 0;
    case 0x2514: return (hline && right) || (vline && up) ? 255 : 0;
    case 0x2518: return (hline && left) || (vline && up) ? 255 : 0;
    case 0x251C: return vline || (hline && right) ? 255 : 0;
    case 0x2524: return vline || (hline && left) ? 255 : 0;
    case 0x252C: return hline || (vline && down) ? 255 : 0;
    case 0x2534: return hline || (vline && up) ? 255 : 0;
    case 0x253C: return hline || vline ? 255 : 0;
    case 0x2580: return py < h / 2 ? 255 : 0;
    case 0x2588: return 255;
    case 0x258C: return px < w / 2 ? 255 : 0;
    case 0x2590: return px >= w / 2 ? 255 : 0;
    case 0x2591: return 64;
    case 0x2592: return 128;
    case 0x2593: return 192;
    case 0x2594: return py < (h + 7) / 8 ? 255 : 0;
    case 0x2595: return px >= w - (w + 7) / 8 ? 255 : 0;
    default:
        if (cp >= 0x2581 && cp <= 0x2587) {          /* lower n/8 blocks */
            int n = (int)(cp - 0x2580);
            return py >= h - (h * n + 4) / 8 ? 255 : 0;
        }
        if (cp >= 0x2589 && cp <= 0x258F) {          /* left n/8 blocks */
            int n = 8 - (int)(cp - 0x2588);
            return px < (w * n + 4) / 8 ? 255 : 0;
        }
        return -1;
    }
}

static void embedded_render(const TuiFont *font, uint32_t cp, uint16_t attr, int cells, uint8_t *rgba, int stride) {
    int s = font->scale;
    int w = cells * font->cell_w, h = font->cell_h;
    if (procedural_coverage(cp, 0, 0, w, h) >= 0) {
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                uint8_t *p = rgba + (size_t)y * (size_t)stride + (size_t)x * 4;
                p[0] = p[1] = p[2] = 255;
                p[3] = (uint8_t)procedural_coverage(cp, x, y, w, h);
            }
        return;
    }
    const UiGlyph *g = embedded_glyph(cp);
    if (!g) g = embedded_glyph(0xFFFD);
    if (!g) return;
    const char *bits = (attr & TUI_ATTR_BOLD) ? g->bold : g->regular;
    int gw = UI_FONT_CELL_W, gh = UI_FONT_CELL_H;
    int offset = (cells - 1) * font->cell_w / 2;     /* center narrow glyphs in wide cells */
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            int sx = (x - offset) / s, sy = y / s;
            if (attr & TUI_ATTR_ITALIC) sx -= (sy < gh / 2) ? 1 : 0;
            int coverage = 0;
            if (x >= offset && sx >= 0 && sx < gw && sy < gh) {
                int idx = sy * gw + sx;
                unsigned char byte = (unsigned char)bits[idx / 2];
                coverage = (idx % 2 ? byte & 0x0F : byte >> 4) * 17;
            }
            uint8_t *p = rgba + (size_t)y * (size_t)stride + (size_t)x * 4;
            p[0] = p[1] = p[2] = 255;
            p[3] = (uint8_t)coverage;
        }
}

/* ---------------------------------------------------------------- FreeType */

#ifdef LIBTUI_WITH_FREETYPE
static bool find_font_file(const char *family, int style, char *path, size_t size, int *index) {
    *index = 0;
    if (family && family[0] == '/') {
        (void)snprintf(path, size, "%s", family);
        return style == STYLE_REGULAR;
    }
#ifdef LIBTUI_WITH_FONTCONFIG
    if (!FcInit()) return false;
    FcPattern *pattern = FcNameParse((const FcChar8 *)(family && *family ? family : "monospace"));
    if (!pattern) return false;
    if (style & STYLE_BOLD) FcPatternAddInteger(pattern, FC_WEIGHT, FC_WEIGHT_BOLD);
    if (style & STYLE_ITALIC) FcPatternAddInteger(pattern, FC_SLANT, FC_SLANT_ITALIC);
    FcPatternAddBool(pattern, FC_SCALABLE, FcTrue);
    FcConfigSubstitute(NULL, pattern, FcMatchPattern);
    FcDefaultSubstitute(pattern);
    FcResult result;
    FcPattern *match = FcFontMatch(NULL, pattern, &result);
    FcPatternDestroy(pattern);
    if (!match) return false;
    FcChar8 *file = NULL;
    bool ok = FcPatternGetString(match, FC_FILE, 0, &file) == FcResultMatch && file;
    if (ok) {
        (void)snprintf(path, size, "%s", (const char *)file);
        (void)FcPatternGetInteger(match, FC_INDEX, 0, index);
        int weight = 0, slant = 0;
        (void)FcPatternGetInteger(match, FC_WEIGHT, 0, &weight);
        (void)FcPatternGetInteger(match, FC_SLANT, 0, &slant);
        /* A match without the requested style is synthesized instead. */
        if ((style & STYLE_BOLD) && weight < FC_WEIGHT_DEMIBOLD) ok = false;
        if ((style & STYLE_ITALIC) && slant == FC_SLANT_ROMAN) ok = false;
    }
    FcPatternDestroy(match);
    return ok;
#else
    static const char *const candidates[] = {
        "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf", "/usr/share/fonts/TTF/DejaVuSansMono.ttf",
        "/usr/share/fonts/dejavu/DejaVuSansMono.ttf", "/usr/share/fonts/truetype/liberation/LiberationMono-Regular.ttf"};
    if (style != STYLE_REGULAR) return false;
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); ++i) {
        FILE *f = fopen(candidates[i], "rb");
        if (f) { fclose(f); (void)snprintf(path, size, "%s", candidates[i]); return true; }
    }
    return false;
#endif
}

static void set_face_size(TuiFont *font, FT_Face face) {
    if (FT_IS_SCALABLE(face)) {
        (void)FT_Set_Char_Size(face, 0, (FT_F26Dot6)(font->size_pt * 64.0), (FT_UInt)font->dpi, (FT_UInt)font->dpi);
    } else if (face->num_fixed_sizes > 0) {
        /* Bitmap (color emoji) fonts: the size closest to the cell height. */
        int best = 0, best_delta = 1 << 30;
        for (int i = 0; i < face->num_fixed_sizes; ++i) {
            int delta = abs((int)(face->available_sizes[i].y_ppem / 64) - font->cell_h);
            if (delta < best_delta) { best_delta = delta; best = i; }
        }
        (void)FT_Select_Size(face, best);
    }
}

static FT_Face open_face(TuiFont *font, const char *path, int index) {
    FT_Face face = NULL;
    if (FT_New_Face(font->library, path, index, &face) != 0) return NULL;
    set_face_size(font, face);
    return face;
}

/* A face that has `cp`: the style face, the regular face, then fallbacks
 * found by fontconfig (cached). */
static FT_Face face_for(TuiFont *font, uint32_t cp, int style, bool *synth_bold, bool *synth_italic, int *face_index) {
    FT_Face face = font->faces[style] ? font->faces[style] : font->faces[0];
    *synth_bold = font->synth_bold[style];
    *synth_italic = font->synth_italic[style];
    *face_index = font->faces[style] ? style : 0;
    if (FT_Get_Char_Index(face, cp)) return face;
    if (face != font->faces[0] && FT_Get_Char_Index(font->faces[0], cp)) {
        *synth_bold = (style & STYLE_BOLD) != 0;
        *synth_italic = (style & STYLE_ITALIC) != 0;
        *face_index = 0;
        return font->faces[0];
    }
    *synth_bold = (style & STYLE_BOLD) != 0;
    *synth_italic = (style & STYLE_ITALIC) != 0;
    for (size_t i = 0; i < font->fallback_count; ++i)
        if (font->fallback[i] && FT_Get_Char_Index(font->fallback[i], cp)) { *face_index = 4 + (int)i; return font->fallback[i]; }
#ifdef LIBTUI_WITH_FONTCONFIG
    if (font->fallback_count < MAX_FALLBACK && FcInit()) {
        FcPattern *pattern = FcPatternCreate();
        FcCharSet *set = FcCharSetCreate();
        FcCharSetAddChar(set, cp);
        FcPatternAddCharSet(pattern, FC_CHARSET, set);
        if (tui_wcwidth(cp) == 2 && cp >= 0x1F000) FcPatternAddBool(pattern, FC_COLOR, FcTrue);
        FcConfigSubstitute(NULL, pattern, FcMatchPattern);
        FcDefaultSubstitute(pattern);
        FcResult result;
        FcFontSet *sorted = FcFontSort(NULL, pattern, FcFalse, NULL, &result);
        FT_Face found = NULL;
        for (int i = 0; sorted && i < sorted->nfont && !found; ++i) {
            FcCharSet *cs = NULL;
            FcChar8 *file = NULL;
            int index = 0;
            if (FcPatternGetCharSet(sorted->fonts[i], FC_CHARSET, 0, &cs) != FcResultMatch || !FcCharSetHasChar(cs, cp))
                continue;
            if (FcPatternGetString(sorted->fonts[i], FC_FILE, 0, &file) != FcResultMatch) continue;
            (void)FcPatternGetInteger(sorted->fonts[i], FC_INDEX, 0, &index);
            bool known = false;
            for (size_t k = 0; k < font->fallback_count; ++k)
                if (!strcmp(font->fallback_path[k], (const char *)file)) known = true;
            if (known) continue;
            found = open_face(font, (const char *)file, index);
            if (found) {
                (void)snprintf(font->fallback_path[font->fallback_count], sizeof(font->fallback_path[0]), "%s",
                               (const char *)file);
                font->fallback[font->fallback_count++] = found;
            }
        }
        if (sorted) FcFontSetDestroy(sorted);
        FcCharSetDestroy(set);
        FcPatternDestroy(pattern);
        if (found && FT_Get_Char_Index(found, cp)) { *face_index = 4 + (int)font->fallback_count - 1; return found; }
    }
#endif
    *face_index = 0;
    return font->faces[0];
}

static FT_Face face_by_index(TuiFont *font, int index) {
    if (index < 4) return font->faces[index] ? font->faces[index] : font->faces[0];
    return font->fallback[index - 4];
}

/* Renders glyph `gid` of `face` into a w x h RGBA area; origin = left edge
 * of the first cell, baseline at font->ascent. */
static bool ft_render(TuiFont *font, FT_Face face, FT_UInt gid, bool bold, bool italic, int w, int h,
                      int x_shift, uint8_t *rgba, int stride) {
    bool color = FT_HAS_COLOR(face);
    if (italic && FT_IS_SCALABLE(face)) {
        FT_Matrix shear = {0x10000, 0x0366A, 0, 0x10000};   /* ~12 degrees */
        FT_Set_Transform(face, &shear, NULL);
    }
    FT_Int32 flags = color ? FT_LOAD_COLOR : FT_LOAD_TARGET_LIGHT;
    if (bold && !color) flags |= FT_LOAD_NO_BITMAP;
    FT_Error error = FT_Load_Glyph(face, gid, flags);
    if (italic && FT_IS_SCALABLE(face)) FT_Set_Transform(face, NULL, NULL);
    if (error) return false;
    FT_GlyphSlot slot = face->glyph;
    if (bold && slot->format == FT_GLYPH_FORMAT_OUTLINE) {
        FT_Pos strength = FT_MulFix(face->units_per_EM, face->size->metrics.y_scale) / 28;
        FT_Outline_EmboldenXY(&slot->outline, strength, 0);
    }
    if (slot->format != FT_GLYPH_FORMAT_BITMAP &&
        FT_Render_Glyph(slot, color ? FT_RENDER_MODE_NORMAL : FT_RENDER_MODE_LIGHT) != 0)
        return false;
    FT_Bitmap *bm = &slot->bitmap;
    if (bm->pixel_mode == FT_PIXEL_MODE_BGRA) {
        /* Color emoji: scale the bitmap to fit the cells, keep aspect, center. */
        double sx = (double)w / bm->width, sy = (double)h / bm->rows;
        double s = sx < sy ? sx : sy;
        int dw = (int)(bm->width * s), dh = (int)(bm->rows * s);
        int ox = (w - dw) / 2, oy = (h - dh) / 2;
        for (int y = 0; y < dh; ++y)
            for (int x = 0; x < dw; ++x) {
                /* box filter over the source footprint */
                int x0 = (int)(x / s), x1 = (int)((x + 1) / s), y0 = (int)(y / s), y1 = (int)((y + 1) / s);
                if (x1 <= x0) x1 = x0 + 1;
                if (y1 <= y0) y1 = y0 + 1;
                unsigned sum[4] = {0, 0, 0, 0}, n = 0;
                for (int yy = y0; yy < y1 && yy < (int)bm->rows; ++yy)
                    for (int xx = x0; xx < x1 && xx < (int)bm->width; ++xx) {
                        const unsigned char *p = bm->buffer + yy * bm->pitch + xx * 4;
                        sum[0] += p[2]; sum[1] += p[1]; sum[2] += p[0]; sum[3] += p[3];
                        ++n;
                    }
                if (!n) continue;
                uint8_t *d = rgba + (size_t)(oy + y) * (size_t)stride + (size_t)(ox + x) * 4;
                unsigned a = sum[3] / n;
                /* FreeType BGRA is premultiplied: unpremultiply for straight alpha. */
                for (int c = 0; c < 3; ++c) {
                    unsigned v = sum[c] / n;
                    d[c] = (uint8_t)(a ? (v * 255 + a / 2) / a > 255 ? 255 : (v * 255 + a / 2) / a : 0);
                }
                d[3] = (uint8_t)a;
            }
        return true;
    }
    FT_Bitmap converted;
    FT_Bitmap *src = bm;
    FT_Bitmap_Init(&converted);
    if (bm->pixel_mode != FT_PIXEL_MODE_GRAY) {
        if (FT_Bitmap_Convert(font->library, bm, &converted, 1) != 0) return false;
        if (bm->pixel_mode == FT_PIXEL_MODE_MONO)
            for (unsigned i = 0; i < converted.rows * (unsigned)abs(converted.pitch); ++i)
                converted.buffer[i] = converted.buffer[i] ? 255 : 0;
        src = &converted;
    }
    int left = slot->bitmap_left + x_shift, top = font->ascent - slot->bitmap_top;
    for (int y = 0; y < (int)src->rows; ++y) {
        int dy = top + y;
        if (dy < 0 || dy >= h) continue;
        for (int x = 0; x < (int)src->width; ++x) {
            int dx = left + x;
            if (dx < 0 || dx >= w) continue;
            uint8_t cov = font->lut[src->buffer[y * src->pitch + x]];
            uint8_t *d = rgba + (size_t)dy * (size_t)stride + (size_t)dx * 4;
            d[0] = d[1] = d[2] = 255;
            if (cov > d[3]) d[3] = cov;
        }
    }
    FT_Bitmap_Done(font->library, &converted);
    (void)color;
    return true;
}

static int ft_open(TuiFont *font, const TuiFontOptions *options, char *err, size_t err_size) {
    if (FT_Init_FreeType(&font->library) != 0) { tui_errf(err, err_size, "FreeType init failed"); return -1; }
    font->size_pt = options->size_pt > 0 ? options->size_pt : 11.0;
    double scale = options->scale > 0 ? options->scale : 1.0;
    font->dpi = 96.0 * scale;
    char path[512];
    int index = 0;
    for (int style = 0; style < 4; ++style) {
        if (find_font_file(options->family, style, path, sizeof(path), &index)) {
            font->faces[style] = open_face(font, path, index);
        }
        if (style > 0 && !font->faces[style]) {
            font->synth_bold[style] = (style & STYLE_BOLD) != 0;
            font->synth_italic[style] = (style & STYLE_ITALIC) != 0;
        }
        if (style == 0 && !font->faces[0]) {
            tui_errf(err, err_size, "no font found for \"%s\"", options->family ? options->family : "monospace");
            return -1;
        }
    }
    FT_Face face = font->faces[0];
    if (!FT_IS_SCALABLE(face)) { tui_errf(err, err_size, "font is not scalable"); return -1; }
    FT_Size_Metrics *m = &face->size->metrics;
    font->ascent = (int)((m->ascender + 63) >> 6);
    int descent = (int)((-m->descender + 63) >> 6);
    font->cell_h = font->ascent + descent;
    if (FT_Load_Char(face, 'M', FT_LOAD_DEFAULT) == 0) font->cell_w = (int)((face->glyph->advance.x + 63) >> 6);
    if (font->cell_w <= 0) font->cell_w = (int)(font->cell_h * 0.5);
    if (font->cell_w < 1 || font->cell_h < 2) { tui_errf(err, err_size, "font metrics are invalid"); return -1; }
    double gamma = options->gamma > 0 ? options->gamma : 1.2;
    for (int i = 0; i < 256; ++i) font->lut[i] = (uint8_t)(255.0 * pow(i / 255.0, 1.0 / gamma) + 0.5);
    font->freetype = true;
    (void)snprintf(font->engine, sizeof(font->engine), "freetype");
#ifdef LIBTUI_WITH_HARFBUZZ
    if (!options->no_ligatures) {
        for (int style = 0; style < 4; ++style)
            if (font->faces[style]) font->hb[style] = hb_ft_font_create_referenced(font->faces[style]);
        font->hb_buffer = hb_buffer_create();
        font->ligatures = font->hb[0] && hb_buffer_allocation_successful(font->hb_buffer);
        if (font->ligatures) (void)snprintf(font->engine, sizeof(font->engine), "freetype+harfbuzz");
    }
#endif
    return 0;
}

static void ft_close(TuiFont *font) {
#ifdef LIBTUI_WITH_HARFBUZZ
    for (int i = 0; i < 4; ++i)
        if (font->hb[i]) hb_font_destroy(font->hb[i]);
    if (font->hb_buffer) hb_buffer_destroy(font->hb_buffer);
#endif
    for (int i = 0; i < 4; ++i)
        if (font->faces[i]) FT_Done_Face(font->faces[i]);
    for (size_t i = 0; i < font->fallback_count; ++i)
        if (font->fallback[i]) FT_Done_Face(font->fallback[i]);
    if (font->library) FT_Done_FreeType(font->library);
}
#endif

/* ---------------------------------------------------------------- font */

TuiFont *tui_font_open(const TuiFontOptions *options, char *err, size_t err_size) {
    TuiFontOptions defaults;
    memset(&defaults, 0, sizeof(defaults));
    if (!options) options = &defaults;
    TuiFont *font = calloc(1, sizeof(*font));
    if (!font) return NULL;
    pthread_mutex_init(&font->lock, NULL);
    for (int i = 0; i < 256; ++i) font->lut[i] = (uint8_t)i;
    bool use_embedded = options->embedded;
#ifdef LIBTUI_WITH_FREETYPE
    if (!use_embedded) {
        char ft_err[160] = "";
        if (ft_open(font, options, ft_err, sizeof(ft_err)) == 0) return font;
        ft_close(font);
        TuiFont *reset = font;
        pthread_mutex_destroy(&reset->lock);
        memset(reset, 0, sizeof(*reset));
        pthread_mutex_init(&reset->lock, NULL);
        for (int i = 0; i < 256; ++i) reset->lut[i] = (uint8_t)i;
        tui_errf(err, err_size, "%s; using the embedded font", ft_err);
    }
#else
    if (!use_embedded) tui_errf(err, err_size, "built without FreeType; using the embedded font");
#endif
    double scale = options->scale > 0 ? options->scale : 1.0;
    font->scale = (int)(scale + 0.5);
    if (font->scale < 1) font->scale = 1;
    if (font->scale > 8) font->scale = 8;
    font->cell_w = UI_FONT_CELL_W * font->scale;
    font->cell_h = UI_FONT_CELL_H * font->scale;
    font->ascent = 14 * font->scale;
    (void)snprintf(font->engine, sizeof(font->engine), "embedded");
    return font;
}

void tui_font_close(TuiFont *font) {
    if (!font) return;
#ifdef LIBTUI_WITH_FREETYPE
    if (font->freetype) ft_close(font);
#endif
    pthread_mutex_destroy(&font->lock);
    free(font);
}

void tui_font_cell_size(const TuiFont *font, int *cell_w, int *cell_h) {
    if (cell_w) *cell_w = font ? font->cell_w : 0;
    if (cell_h) *cell_h = font ? font->cell_h : 0;
}

const char *tui_font_engine(const TuiFont *font) { return font ? font->engine : "none"; }

/* ---------------------------------------------------------------- atlas */

#define ATLAS_MAX 4096
#define KEY_LIGATURE (1ull << 63)

TuiAtlas *tui_atlas_new(const TuiFont *font) {
    TuiAtlas *atlas = calloc(1, sizeof(*atlas));
    if (!atlas) return NULL;
    atlas->cell_w = font->cell_w;
    atlas->cell_h = font->cell_h;
    atlas->width = 1024;
    while (atlas->width < atlas->cell_w * 32 && atlas->width < ATLAS_MAX) atlas->width *= 2;
    atlas->height = atlas->cell_h * 8;
    atlas->pixels = calloc((size_t)atlas->width * (size_t)atlas->height, 4);
    atlas->capacity = 1024;
    atlas->keys = calloc(atlas->capacity, sizeof(*atlas->keys));
    atlas->slots = calloc(atlas->capacity, sizeof(*atlas->slots));
    if (!atlas->pixels || !atlas->keys || !atlas->slots) { tui_atlas_free(atlas); return NULL; }
    /* Slot (0, 0): a blank 2-cell area used for missing glyphs on overflow. */
    atlas->next_x = atlas->cell_w * 2;
    atlas->dirty = true;
    atlas->dirty_y0 = 0;
    atlas->dirty_y1 = atlas->height;
    return atlas;
}

void tui_atlas_free(TuiAtlas *atlas) {
    if (!atlas) return;
    free(atlas->pixels);
    free(atlas->keys);
    free(atlas->slots);
    free(atlas);
}

static uint64_t hash64(uint64_t x) {
    x ^= x >> 33; x *= 0xff51afd7ed558ccdull; x ^= x >> 33; x *= 0xc4ceb9fe1a85ec53ull; x ^= x >> 33;
    return x;
}

static TuiGlyphSlot *atlas_lookup(TuiAtlas *atlas, uint64_t key, bool *found) {
    uint64_t stored = key + 1;
    size_t mask = atlas->capacity - 1;
    size_t i = (size_t)hash64(key) & mask;
    while (atlas->keys[i]) {
        if (atlas->keys[i] == stored) { *found = true; return &atlas->slots[i]; }
        i = (i + 1) & mask;
    }
    *found = false;
    return NULL;
}

static TuiGlyphSlot *atlas_insert(TuiAtlas *atlas, uint64_t key) {
    if ((atlas->count + 1) * 4 > atlas->capacity * 3) {
        size_t cap = atlas->capacity * 2;
        uint64_t *keys = calloc(cap, sizeof(*keys));
        TuiGlyphSlot *slots = calloc(cap, sizeof(*slots));
        if (!keys || !slots) { free(keys); free(slots); return NULL; }
        for (size_t i = 0; i < atlas->capacity; ++i) {
            if (!atlas->keys[i]) continue;
            size_t j = (size_t)hash64(atlas->keys[i] - 1) & (cap - 1);
            while (keys[j]) j = (j + 1) & (cap - 1);
            keys[j] = atlas->keys[i];
            slots[j] = atlas->slots[i];
        }
        free(atlas->keys);
        free(atlas->slots);
        atlas->keys = keys;
        atlas->slots = slots;
        atlas->capacity = cap;
    }
    size_t mask = atlas->capacity - 1;
    size_t i = (size_t)hash64(key) & mask;
    while (atlas->keys[i]) i = (i + 1) & mask;
    atlas->keys[i] = key + 1;
    ++atlas->count;
    return &atlas->slots[i];
}

/* Allocates a cells-wide slot; returns false when the atlas is full. */
static bool atlas_alloc(TuiAtlas *atlas, int cells, int *x, int *y) {
    int w = cells * atlas->cell_w;
    if (atlas->next_x + w > atlas->width) {
        atlas->next_x = 0;
        atlas->next_y += atlas->cell_h;
    }
    if (atlas->next_y + atlas->cell_h > atlas->height) {
        int height = atlas->height * 2;
        if (height > ATLAS_MAX) height = ATLAS_MAX;
        if (atlas->next_y + atlas->cell_h > height) return false;
        uint8_t *pixels = realloc(atlas->pixels, (size_t)atlas->width * (size_t)height * 4);
        if (!pixels) return false;
        memset(pixels + (size_t)atlas->width * (size_t)atlas->height * 4, 0,
               (size_t)atlas->width * (size_t)(height - atlas->height) * 4);
        atlas->pixels = pixels;
        atlas->height = height;
        atlas->dirty = true;
        atlas->dirty_y0 = 0;
        atlas->dirty_y1 = height;
    }
    *x = atlas->next_x;
    *y = atlas->next_y;
    atlas->next_x += w;
    return true;
}

static void mark_dirty(TuiAtlas *atlas, int y) {
    if (!atlas->dirty) { atlas->dirty_y0 = y; atlas->dirty_y1 = y + atlas->cell_h; }
    else {
        if (y < atlas->dirty_y0) atlas->dirty_y0 = y;
        if (y + atlas->cell_h > atlas->dirty_y1) atlas->dirty_y1 = y + atlas->cell_h;
    }
    atlas->dirty = true;
}

static const TuiGlyphSlot BLANK = {0, 0, 2, false};

const TuiGlyphSlot *tui_atlas_glyph(TuiAtlas *atlas, TuiFont *font, uint32_t cp, uint16_t attr) {
    if (cp == ' ' || cp == 0 || cp == 0xA0) return NULL;
    int style = ((attr & TUI_ATTR_BOLD) ? STYLE_BOLD : 0) | ((attr & TUI_ATTR_ITALIC) ? STYLE_ITALIC : 0);
    uint64_t key = ((uint64_t)style << 32) | cp;
    bool found = false;
    TuiGlyphSlot *slot = atlas_lookup(atlas, key, &found);
    if (found) return slot;
    int cells = tui_wcwidth(cp) == 2 ? 2 : 1;
    int x = 0, y = 0;
    if (!atlas_alloc(atlas, cells, &x, &y)) return &BLANK;
    slot = atlas_insert(atlas, key);
    if (!slot) return &BLANK;
    *slot = (TuiGlyphSlot){x, y, cells, false};
    uint8_t *origin = atlas->pixels + ((size_t)y * (size_t)atlas->width + (size_t)x) * 4;
    int stride = atlas->width * 4;
    pthread_mutex_lock(&font->lock);
#ifdef LIBTUI_WITH_FREETYPE
    if (font->freetype) {
        int w = cells * atlas->cell_w;
        if (procedural_coverage(cp, 0, 0, w, atlas->cell_h) >= 0) {
            for (int py = 0; py < atlas->cell_h; ++py)
                for (int px = 0; px < w; ++px) {
                    uint8_t *p = origin + (size_t)py * (size_t)stride + (size_t)px * 4;
                    p[0] = p[1] = p[2] = 255;
                    p[3] = (uint8_t)procedural_coverage(cp, px, py, w, atlas->cell_h);
                }
        } else {
            bool synth_bold = false, synth_italic = false;
            int face_index = 0;
            FT_Face face = face_for(font, cp, style, &synth_bold, &synth_italic, &face_index);
            FT_UInt gid = FT_Get_Char_Index(face, cp);
            if (!gid) { face = font->faces[0]; gid = FT_Get_Char_Index(face, 0xFFFD); }
            int shift = 0;
            if (cells == 2 && !FT_HAS_COLOR(face) && FT_Load_Glyph(face, gid, FT_LOAD_DEFAULT) == 0) {
                int advance = (int)((face->glyph->advance.x + 63) >> 6);
                shift = (w - advance) / 2;   /* center a narrow-font glyph in two cells */
            }
            (void)ft_render(font, face, gid, synth_bold, synth_italic, w, atlas->cell_h, shift, origin, stride);
            slot->color = FT_HAS_COLOR(face) != 0;
        }
    } else
#endif
    {
        embedded_render(font, cp, attr, cells, origin, stride);
    }
    pthread_mutex_unlock(&font->lock);
    mark_dirty(atlas, y);
    return slot;
}

int tui_font_shape_row(TuiFont *font, TuiAtlas *atlas, const TuiCell *cells, int count, const TuiGlyphSlot **out) {
    for (int i = 0; i < count; ++i) out[i] = NULL;
#if defined(LIBTUI_WITH_FREETYPE) && defined(LIBTUI_WITH_HARFBUZZ)
    if (!font->freetype || !font->ligatures) return 0;
    int changed = 0;
    int i = 0;
    while (i < count) {
        /* A run: printable narrow cells (not spaces) with the same style. */
        const TuiCell *c = &cells[i];
        if (c->width != 1 || c->cp <= ' ' || c->cp >= 0x2500 || c->image) { ++i; continue; }
        int style = ((c->attr & TUI_ATTR_BOLD) ? STYLE_BOLD : 0) | ((c->attr & TUI_ATTR_ITALIC) ? STYLE_ITALIC : 0);
        int start = i;
        while (i < count && cells[i].width == 1 && cells[i].cp > ' ' && cells[i].cp < 0x2500 && !cells[i].image &&
               (((cells[i].attr & TUI_ATTR_BOLD) ? STYLE_BOLD : 0) | ((cells[i].attr & TUI_ATTR_ITALIC) ? STYLE_ITALIC : 0)) == style)
            ++i;
        int length = i - start;
        if (length < 2) continue;
        hb_font_t *hb = font->hb[style] ? font->hb[style] : font->hb[0];
        int face_index = font->hb[style] ? style : 0;
        hb_buffer_t *buf = font->hb_buffer;
        hb_buffer_clear_contents(buf);
        for (int k = 0; k < length; ++k) hb_buffer_add(buf, cells[start + k].cp, (unsigned)k);
        hb_buffer_set_content_type(buf, HB_BUFFER_CONTENT_TYPE_UNICODE);
        hb_buffer_set_direction(buf, HB_DIRECTION_LTR);
        hb_buffer_guess_segment_properties(buf);
        pthread_mutex_lock(&font->lock);
        hb_shape(hb, buf, NULL, 0);
        unsigned glyph_count = 0;
        hb_glyph_info_t *info = hb_buffer_get_glyph_infos(buf, &glyph_count);
        for (unsigned g = 0; g < glyph_count; ++g) {
            unsigned cluster = info[g].cluster;
            unsigned next = g + 1 < glyph_count ? info[g + 1].cluster : (unsigned)length;
            if (next <= cluster) continue;
            unsigned span = next - cluster;
            if (span < 2 || span > 8) continue;
            /* A ligature glyph covering `span` cells: render once, slice per cell. */
            FT_Face face = face_by_index(font, face_index);
            for (unsigned s = 0; s < span; ++s) {
                uint64_t key = KEY_LIGATURE | ((uint64_t)face_index << 56) | ((uint64_t)info[g].codepoint << 16) |
                               ((uint64_t)span << 8) | ((uint64_t)s << 4) | (uint64_t)style;
                bool found = false;
                TuiGlyphSlot *slot = atlas_lookup(atlas, key, &found);
                if (!found) {
                    if (s == 0) {
                        /* render the whole ligature into consecutive slots of one row */
                        int x = 0, y = 0;
                        int cells_w = (int)span;
                        if (atlas->next_x + cells_w * atlas->cell_w > atlas->width) {
                            atlas->next_x = atlas->width;   /* force a new row */
                        }
                        if (!atlas_alloc(atlas, cells_w, &x, &y)) break;
                        uint8_t *origin = atlas->pixels + ((size_t)y * (size_t)atlas->width + (size_t)x) * 4;
                        (void)ft_render(font, face, info[g].codepoint, false, false, cells_w * atlas->cell_w,
                                        atlas->cell_h, 0, origin, atlas->width * 4);
                        mark_dirty(atlas, y);
                        for (unsigned k = 0; k < span; ++k) {
                            uint64_t kk = (key & ~(0xFull << 4)) | ((uint64_t)k << 4);
                            TuiGlyphSlot *ns = atlas_insert(atlas, kk);
                            if (ns) *ns = (TuiGlyphSlot){x + (int)k * atlas->cell_w, y, 1, false};
                        }
                        slot = atlas_lookup(atlas, key, &found);
                    } else {
                        break;
                    }
                }
                if (slot) { out[start + (int)cluster + (int)s] = slot; ++changed; }
            }
        }
        pthread_mutex_unlock(&font->lock);
    }
    return changed;
#else
    (void)font;
    (void)atlas;
    (void)cells;
    (void)count;
    return 0;
#endif
}
