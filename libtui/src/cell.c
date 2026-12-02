/* Palette, cell buffers, drawing primitives, UTF-8, widths, wrapping, diff. */
#include "internal.h"

#include <stdlib.h>
#include <string.h>

/* Catppuccin Mocha (§14.1). */
static const struct { const char *name; TuiColor rgb; } PALETTE[TUI_ROLE_COUNT] = {
    {"base", 0x1e1e2e}, {"mantle", 0x181825}, {"crust", 0x11111b}, {"surface0", 0x313244},
    {"surface1", 0x45475a}, {"surface2", 0x585b70}, {"overlay0", 0x6c7086}, {"overlay1", 0x7f849c},
    {"overlay2", 0x9399b2}, {"subtext0", 0xa6adc8}, {"subtext1", 0xbac2de}, {"text", 0xcdd6f4},
    {"lavender", 0xb4befe}, {"blue", 0x89b4fa}, {"sapphire", 0x74c7ec}, {"sky", 0x89dceb},
    {"teal", 0x94e2d5}, {"green", 0xa6e3a1}, {"yellow", 0xf9e2af}, {"peach", 0xfab387},
    {"maroon", 0xeba0ac}, {"red", 0xf38ba8}, {"mauve", 0xcba6f7}, {"pink", 0xf5c2e7},
    {"flamingo", 0xf2cdcd}, {"rosewater", 0xf5e0dc},
};

TuiColor tui_role(TuiRole role) {
    return (unsigned)role < TUI_ROLE_COUNT ? PALETTE[role].rgb : 0xcdd6f4;
}

const char *tui_role_name(TuiRole role) {
    return (unsigned)role < TUI_ROLE_COUNT ? PALETTE[role].name : "?";
}

TuiColor tui_mix(TuiColor a, TuiColor b, double t) {
    if (t <= 0) return a;
    if (t >= 1) return b;
    unsigned out = 0;
    for (int shift = 0; shift <= 16; shift += 8) {
        double ca = (a >> shift) & 0xff, cb = (b >> shift) & 0xff;
        unsigned c = (unsigned)(ca + (cb - ca) * t + 0.5);
        out |= (c & 0xff) << shift;
    }
    return out;
}

/* ---------------------------------------------------------------- UTF-8 */

size_t tui_utf8_decode(const char *text, size_t length, uint32_t *cp) {
    if (!text || length == 0) { *cp = 0; return 0; }
    const unsigned char *s = (const unsigned char *)text;
    unsigned c = s[0];
    if (c < 0x80) { *cp = c; return 1; }
    size_t need;
    uint32_t value, min;
    if ((c & 0xE0) == 0xC0) { need = 2; value = c & 0x1F; min = 0x80; }
    else if ((c & 0xF0) == 0xE0) { need = 3; value = c & 0x0F; min = 0x800; }
    else if ((c & 0xF8) == 0xF0) { need = 4; value = c & 0x07; min = 0x10000; }
    else { *cp = 0xFFFD; return 1; }
    if (length < need) { *cp = 0xFFFD; return 1; }
    for (size_t i = 1; i < need; ++i) {
        if ((s[i] & 0xC0) != 0x80) { *cp = 0xFFFD; return 1; }
        value = (value << 6) | (s[i] & 0x3F);
    }
    if (value < min || value > 0x10FFFF || (value >= 0xD800 && value <= 0xDFFF)) { *cp = 0xFFFD; return 1; }
    *cp = value;
    return need;
}

size_t tui_utf8_encode(uint32_t cp, char out[4]) {
    if (cp < 0x80) { out[0] = (char)cp; return 1; }
    if (cp < 0x800) { out[0] = (char)(0xC0 | (cp >> 6)); out[1] = (char)(0x80 | (cp & 0x3F)); return 2; }
    if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) cp = 0xFFFD;
    if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12)); out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | (cp >> 18)); out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F)); out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

/* ---------------------------------------------------------------- widths */

typedef struct { uint32_t first, last; } Range;

/* Zero width: combining marks, format controls, variation selectors. */
static const Range ZERO[] = {
    {0x0300, 0x036F}, {0x0483, 0x0489}, {0x0591, 0x05BD}, {0x05BF, 0x05BF}, {0x05C1, 0x05C2},
    {0x05C4, 0x05C5}, {0x05C7, 0x05C7}, {0x0610, 0x061A}, {0x064B, 0x065F}, {0x0670, 0x0670},
    {0x06D6, 0x06DC}, {0x06DF, 0x06E4}, {0x06E7, 0x06E8}, {0x06EA, 0x06ED}, {0x0711, 0x0711},
    {0x0730, 0x074A}, {0x07A6, 0x07B0}, {0x07EB, 0x07F3}, {0x0816, 0x0819}, {0x081B, 0x0823},
    {0x0825, 0x0827}, {0x0829, 0x082D}, {0x0859, 0x085B}, {0x08D3, 0x08E1}, {0x08E3, 0x0902},
    {0x093A, 0x093A}, {0x093C, 0x093C}, {0x0941, 0x0948}, {0x094D, 0x094D}, {0x0951, 0x0957},
    {0x0962, 0x0963}, {0x0981, 0x0981}, {0x09BC, 0x09BC}, {0x09C1, 0x09C4}, {0x09CD, 0x09CD},
    {0x09E2, 0x09E3}, {0x0A01, 0x0A02}, {0x0A3C, 0x0A3C}, {0x0A41, 0x0A51}, {0x0A70, 0x0A71},
    {0x0A75, 0x0A75}, {0x0A81, 0x0A82}, {0x0ABC, 0x0ABC}, {0x0AC1, 0x0AC8}, {0x0ACD, 0x0ACD},
    {0x0AE2, 0x0AE3}, {0x0B01, 0x0B01}, {0x0B3C, 0x0B3C}, {0x0B3F, 0x0B3F}, {0x0B41, 0x0B44},
    {0x0B4D, 0x0B4D}, {0x0B82, 0x0B82}, {0x0BC0, 0x0BC0}, {0x0BCD, 0x0BCD}, {0x0C00, 0x0C00},
    {0x0C3E, 0x0C40}, {0x0C46, 0x0C56}, {0x0CBC, 0x0CBC}, {0x0CCC, 0x0CCD}, {0x0D41, 0x0D44},
    {0x0D4D, 0x0D4D}, {0x0DCA, 0x0DCA}, {0x0DD2, 0x0DD6}, {0x0E31, 0x0E31}, {0x0E34, 0x0E3A},
    {0x0E47, 0x0E4E}, {0x0EB1, 0x0EB1}, {0x0EB4, 0x0EBC}, {0x0EC8, 0x0ECD}, {0x0F18, 0x0F19},
    {0x0F35, 0x0F39}, {0x0F71, 0x0F84}, {0x0F86, 0x0F87}, {0x0F8D, 0x0FBC}, {0x102D, 0x1030},
    {0x1032, 0x1037}, {0x1039, 0x103A}, {0x1160, 0x11FF}, {0x135D, 0x135F}, {0x1712, 0x1714},
    {0x17B4, 0x17B5}, {0x17B7, 0x17BD}, {0x17C6, 0x17C6}, {0x17C9, 0x17D3}, {0x180B, 0x180F},
    {0x1AB0, 0x1AFF}, {0x1DC0, 0x1DFF}, {0x200B, 0x200F}, {0x202A, 0x202E}, {0x2060, 0x2064},
    {0x20D0, 0x20F0}, {0x2CEF, 0x2CF1}, {0x2DE0, 0x2DFF}, {0x302A, 0x302D}, {0x3099, 0x309A},
    {0xA66F, 0xA672}, {0xA674, 0xA67D}, {0xA69E, 0xA69F}, {0xA6F0, 0xA6F1}, {0xA8E0, 0xA8F1},
    {0xFE00, 0xFE0F}, {0xFE20, 0xFE2F}, {0xFEFF, 0xFEFF}, {0x1F3FB, 0x1F3FF}, {0xE0001, 0xE007F},
    {0xE0100, 0xE01EF},
};

/* Wide: East Asian Wide/Fullwidth and emoji presentation. */
static const Range WIDE[] = {
    {0x1100, 0x115F}, {0x231A, 0x231B}, {0x2329, 0x232A}, {0x23E9, 0x23EC}, {0x23F0, 0x23F0},
    {0x23F3, 0x23F3}, {0x25FD, 0x25FE}, {0x2614, 0x2615}, {0x2648, 0x2653}, {0x267F, 0x267F},
    {0x2693, 0x2693}, {0x26A1, 0x26A1}, {0x26AA, 0x26AB}, {0x26BD, 0x26BE}, {0x26C4, 0x26C5},
    {0x26CE, 0x26CE}, {0x26D4, 0x26D4}, {0x26EA, 0x26EA}, {0x26F2, 0x26F3}, {0x26F5, 0x26F5},
    {0x26FA, 0x26FA}, {0x26FD, 0x26FD}, {0x2705, 0x2705}, {0x270A, 0x270B}, {0x2728, 0x2728},
    {0x274C, 0x274C}, {0x274E, 0x274E}, {0x2753, 0x2755}, {0x2757, 0x2757}, {0x2795, 0x2797},
    {0x27B0, 0x27B0}, {0x27BF, 0x27BF}, {0x2B1B, 0x2B1C}, {0x2B50, 0x2B50}, {0x2B55, 0x2B55},
    {0x2E80, 0x303E}, {0x3041, 0x33FF}, {0x3400, 0x4DBF}, {0x4E00, 0x9FFF}, {0xA000, 0xA4CF},
    {0xA960, 0xA97F}, {0xAC00, 0xD7A3}, {0xF900, 0xFAFF}, {0xFE10, 0xFE19}, {0xFE30, 0xFE6F},
    {0xFF00, 0xFF60}, {0xFFE0, 0xFFE6}, {0x16FE0, 0x16FE4}, {0x17000, 0x18CFF}, {0x1B000, 0x1B2FF},
    {0x1F004, 0x1F004}, {0x1F0CF, 0x1F0CF}, {0x1F18E, 0x1F18E}, {0x1F191, 0x1F19A},
    {0x1F200, 0x1F251}, {0x1F300, 0x1F320}, {0x1F32D, 0x1F335}, {0x1F337, 0x1F37C},
    {0x1F37E, 0x1F393}, {0x1F3A0, 0x1F3CA}, {0x1F3CF, 0x1F3D3}, {0x1F3E0, 0x1F3F0},
    {0x1F3F4, 0x1F3F4}, {0x1F3F8, 0x1F43E}, {0x1F440, 0x1F440}, {0x1F442, 0x1F4FC},
    {0x1F4FF, 0x1F53D}, {0x1F54B, 0x1F54E}, {0x1F550, 0x1F567}, {0x1F57A, 0x1F57A},
    {0x1F595, 0x1F596}, {0x1F5A4, 0x1F5A4}, {0x1F5FB, 0x1F64F}, {0x1F680, 0x1F6C5},
    {0x1F6CC, 0x1F6CC}, {0x1F6D0, 0x1F6D2}, {0x1F6D5, 0x1F6D7}, {0x1F6EB, 0x1F6EC},
    {0x1F6F4, 0x1F6FC}, {0x1F7E0, 0x1F7EB}, {0x1F90C, 0x1F93A}, {0x1F93C, 0x1F945},
    {0x1F947, 0x1F9FF}, {0x1FA70, 0x1FAFF}, {0x20000, 0x2FFFD}, {0x30000, 0x3FFFD},
};

static bool in_ranges(uint32_t cp, const Range *ranges, size_t count) {
    size_t lo = 0, hi = count;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (cp < ranges[mid].first) hi = mid;
        else if (cp > ranges[mid].last) lo = mid + 1;
        else return true;
    }
    return false;
}

int tui_wcwidth(uint32_t cp) {
    if (cp == 0) return 0;
    if (cp < 0x20 || (cp >= 0x7F && cp < 0xA0)) return 0;
    if (cp < 0x300) return 1;
    if (in_ranges(cp, ZERO, sizeof(ZERO) / sizeof(ZERO[0]))) return 0;
    if (in_ranges(cp, WIDE, sizeof(WIDE) / sizeof(WIDE[0]))) return 2;
    return 1;
}

int tui_text_width_n(const char *text, size_t bytes) {
    int width = 0;
    size_t i = 0;
    while (text && i < bytes) {
        uint32_t cp;
        size_t n = tui_utf8_decode(text + i, bytes - i, &cp);
        if (!n) break;
        width += tui_wcwidth(cp);
        i += n;
    }
    return width;
}

int tui_text_width(const char *text) { return text ? tui_text_width_n(text, strlen(text)) : 0; }

/* ---------------------------------------------------------------- wrap */

size_t tui_wrap(const char *text, size_t length, int width, TuiLine *lines, size_t cap) {
    if (!text) return 0;
    if (width < 1) width = 1;
    size_t count = 0;
    size_t i = 0;
    while (i <= length) {
        /* One paragraph: [i, end). */
        size_t end = i;
        while (end < length && text[end] != '\n') ++end;
        size_t start = i;
        if (start == end) {
            if (count < cap) lines[count] = (TuiLine){start, 0, 0};
            ++count;
        }
        while (start < end) {
            size_t pos = start, last_break = 0, break_resume = 0;
            int cols = 0, cols_at_break = 0;
            bool have_break = false;
            while (pos < end) {
                uint32_t cp;
                size_t n = tui_utf8_decode(text + pos, end - pos, &cp);
                int w = cp == '\t' ? 1 : tui_wcwidth(cp);
                if (cols + w > width && pos > start) break;
                if (cp == ' ' || cp == '\t') {
                    have_break = true; last_break = pos; break_resume = pos + n; cols_at_break = cols;
                }
                cols += w;
                pos += n;
            }
            size_t line_end = pos, resume = pos;
            int line_cols = cols;
            if (pos < end && have_break && last_break > start) {
                line_end = last_break; resume = break_resume; line_cols = cols_at_break;
            }
            if (count < cap) lines[count] = (TuiLine){start, line_end - start, line_cols};
            ++count;
            start = resume;
            /* Spaces that caused a soft break are not carried to the next line. */
            while (start < end && text[start] == ' ' && resume != pos) ++start;
        }
        if (end >= length) break;
        i = end + 1;
        if (i == length) {   /* trailing newline: an empty last line */
            if (count < cap) lines[count] = (TuiLine){i, 0, 0};
            ++count;
            break;
        }
    }
    return count;
}

/* ---------------------------------------------------------------- buffers */

int tui_buffer_init(TuiBuffer *buffer, int cols, int rows) {
    memset(buffer, 0, sizeof(*buffer));
    return tui_buffer_resize(buffer, cols, rows, tui_role(TUI_BASE));
}

void tui_buffer_free(TuiBuffer *buffer) {
    if (!buffer) return;
    free(buffer->cells);
    memset(buffer, 0, sizeof(*buffer));
}

int tui_buffer_resize(TuiBuffer *buffer, int cols, int rows, TuiColor bg) {
    if (cols < 1) cols = 1;
    if (rows < 1) rows = 1;
    if (cols > 4096) cols = 4096;
    if (rows > 4096) rows = 4096;
    if (cols != buffer->cols || rows != buffer->rows || !buffer->cells) {
        TuiCell *cells = calloc((size_t)cols * (size_t)rows, sizeof(*cells));
        if (!cells) return -1;
        free(buffer->cells);
        buffer->cells = cells;
        buffer->cols = cols;
        buffer->rows = rows;
    }
    tui_buffer_clear(buffer, tui_role(TUI_TEXT), bg);
    return 0;
}

void tui_buffer_clear(TuiBuffer *buffer, TuiColor fg, TuiColor bg) {
    size_t n = (size_t)buffer->cols * (size_t)buffer->rows;
    for (size_t i = 0; i < n; ++i) buffer->cells[i] = (TuiCell){' ', fg, bg, 0, 1, 0};
}

void tui_buffer_copy(TuiBuffer *dst, const TuiBuffer *src) {
    if (dst->cols != src->cols || dst->rows != src->rows) {
        if (tui_buffer_resize(dst, src->cols, src->rows, 0) != 0) return;
    }
    memcpy(dst->cells, src->cells, (size_t)src->cols * (size_t)src->rows * sizeof(TuiCell));
}

TuiCell *tui_cell(TuiBuffer *buffer, int x, int y) {
    if (!buffer || x < 0 || y < 0 || x >= buffer->cols || y >= buffer->rows) return NULL;
    return &buffer->cells[(size_t)y * (size_t)buffer->cols + (size_t)x];
}

TuiRect tui_rect_intersect(TuiRect a, TuiRect b) {
    int x0 = a.x > b.x ? a.x : b.x, y0 = a.y > b.y ? a.y : b.y;
    int x1 = a.x + a.w < b.x + b.w ? a.x + a.w : b.x + b.w;
    int y1 = a.y + a.h < b.y + b.h ? a.y + a.h : b.y + b.h;
    if (x1 <= x0 || y1 <= y0) return (TuiRect){x0, y0, 0, 0};
    return (TuiRect){x0, y0, x1 - x0, y1 - y0};
}

bool tui_rect_contains(TuiRect r, int x, int y) {
    return x >= r.x && y >= r.y && x < r.x + r.w && y < r.y + r.h;
}

static TuiRect clip_to_buffer(const TuiBuffer *buffer, TuiRect clip) {
    return tui_rect_intersect(clip, (TuiRect){0, 0, buffer->cols, buffer->rows});
}

void tui_fill(TuiBuffer *buffer, TuiRect rect, TuiStyle style) {
    TuiRect r = clip_to_buffer(buffer, rect);
    for (int y = r.y; y < r.y + r.h; ++y) {
        TuiCell *row = &buffer->cells[(size_t)y * (size_t)buffer->cols];
        for (int x = r.x; x < r.x + r.w; ++x) {
            TuiCell *c = &row[x];
            c->cp = ' ';
            c->width = 1;
            c->image = 0;
            if (style.fg != TUI_COLOR_KEEP) c->fg = style.fg;
            if (style.bg != TUI_COLOR_KEEP) c->bg = style.bg;
            c->attr = style.attr;
        }
        /* A wide character cut on the left edge loses its leading half. */
        if (r.x > 0 && r.w > 0 && row[r.x - 1].width == 2) { row[r.x - 1].cp = ' '; row[r.x - 1].width = 1; }
        if (r.x + r.w < buffer->cols && row[r.x + r.w].width == 0) { row[r.x + r.w].cp = ' '; row[r.x + r.w].width = 1; }
    }
}

static void set_cell(TuiBuffer *buffer, int x, int y, uint32_t cp, int width, TuiStyle style) {
    TuiCell *row = &buffer->cells[(size_t)y * (size_t)buffer->cols];
    /* Overwriting half of a wide character blanks the other half. */
    if (row[x].width == 0 && x > 0 && row[x - 1].width == 2) { row[x - 1].cp = ' '; row[x - 1].width = 1; }
    if (row[x].width == 2 && x + 1 < buffer->cols && width != 2) { row[x + 1].cp = ' '; row[x + 1].width = 1; }
    TuiCell *c = &row[x];
    c->cp = cp;
    c->width = (uint8_t)width;
    c->image = 0;
    if (style.fg != TUI_COLOR_KEEP) c->fg = style.fg;
    if (style.bg != TUI_COLOR_KEEP) c->bg = style.bg;
    c->attr = style.attr;
    if (width == 2) {
        TuiCell *n = &row[x + 1];
        if (n->width == 2 && x + 2 < buffer->cols) { row[x + 2].cp = ' '; row[x + 2].width = 1; }
        n->cp = 0;
        n->width = 0;
        n->image = 0;
        n->fg = c->fg;
        n->bg = c->bg;
        n->attr = c->attr;
    }
}

void tui_put(TuiBuffer *buffer, TuiRect clip, int x, int y, uint32_t cp, TuiStyle style) {
    TuiRect r = clip_to_buffer(buffer, clip);
    if (!tui_rect_contains(r, x, y)) return;
    int w = tui_wcwidth(cp);
    if (w == 0) return;
    if (w == 2 && x + 1 >= r.x + r.w) { cp = ' '; w = 1; }
    set_cell(buffer, x, y, cp, w, style);
}

int tui_printn(TuiBuffer *buffer, TuiRect clip, int x, int y, const char *text, size_t bytes, TuiStyle style) {
    if (!text) return x;
    TuiRect r = clip_to_buffer(buffer, clip);
    bool row_visible = y >= r.y && y < r.y + r.h;
    size_t i = 0;
    while (i < bytes) {
        uint32_t cp;
        size_t n = tui_utf8_decode(text + i, bytes - i, &cp);
        if (!n) break;
        i += n;
        if (cp == '\t') cp = ' ';
        int w = tui_wcwidth(cp);
        if (w == 0) continue;
        if (x >= r.x + r.w) { x += w; continue; }
        if (row_visible && x >= r.x) {
            if (w == 2 && x + 1 >= r.x + r.w) set_cell(buffer, x, y, ' ', 1, style);
            else set_cell(buffer, x, y, cp, w, style);
        } else if (row_visible && w == 2 && x + 1 == r.x) {
            set_cell(buffer, r.x, y, ' ', 1, style);
        }
        x += w;
    }
    return x;
}

int tui_print(TuiBuffer *buffer, TuiRect clip, int x, int y, const char *text, TuiStyle style) {
    return text ? tui_printn(buffer, clip, x, y, text, strlen(text), style) : x;
}

int tui_print_ellipsis(TuiBuffer *buffer, TuiRect clip, int x, int y, const char *text, int max_cols, TuiStyle style) {
    if (!text || max_cols <= 0) return x;
    int width = tui_text_width(text);
    if (width <= max_cols) return tui_print(buffer, clip, x, y, text, style);
    /* Keep as many leading characters as fit before "…". */
    size_t i = 0, len = strlen(text);
    int cols = 0;
    while (i < len) {
        uint32_t cp;
        size_t n = tui_utf8_decode(text + i, len - i, &cp);
        int w = tui_wcwidth(cp);
        if (cols + w > max_cols - 1) break;
        cols += w;
        i += n;
    }
    int end = tui_printn(buffer, clip, x, y, text, i, style);
    return tui_print(buffer, clip, end, y, "…", style);
}

/* ---------------------------------------------------------------- diff */

static bool cell_equal(const TuiCell *a, const TuiCell *b) {
    return a->cp == b->cp && a->fg == b->fg && a->bg == b->bg && a->attr == b->attr &&
           a->width == b->width && a->image == b->image;
}

size_t tui_buffer_diff(const TuiBuffer *front, const TuiBuffer *back, int merge_gap,
                       TuiSpan *spans, size_t cap) {
    if (!front || !back || front->cols != back->cols || front->rows != back->rows) return 0;
    size_t count = 0;
    int cols = back->cols;
    for (int y = 0; y < back->rows; ++y) {
        const TuiCell *a = &front->cells[(size_t)y * (size_t)cols];
        const TuiCell *b = &back->cells[(size_t)y * (size_t)cols];
        if (memcmp(a, b, (size_t)cols * sizeof(TuiCell)) == 0) continue;
        int x = 0;
        int open_x0 = -1, open_x1 = -1;
        while (x < cols) {
            if (cell_equal(&a[x], &b[x])) { ++x; continue; }
            int x0 = x;
            while (x < cols && !cell_equal(&a[x], &b[x])) ++x;
            /* A span starts on the leading half of a wide cell and ends after
             * its continuation, so a backend never writes half a character. */
            if (x0 > 0 && b[x0].width == 0) --x0;
            if (x < cols && b[x].width == 0) ++x;
            if (open_x0 >= 0 && x0 - open_x1 <= merge_gap) {
                open_x1 = x;
            } else {
                if (open_x0 >= 0) {
                    if (count < cap) spans[count] = (TuiSpan){y, open_x0, open_x1};
                    ++count;
                }
                open_x0 = x0;
                open_x1 = x;
            }
        }
        if (open_x0 >= 0) {
            if (count < cap) spans[count] = (TuiSpan){y, open_x0, open_x1};
            ++count;
        }
    }
    return count;
}

size_t tui_buffer_changed_cells(const TuiBuffer *front, const TuiBuffer *back) {
    if (!front || !back || front->cols != back->cols || front->rows != back->rows)
        return back ? (size_t)back->cols * (size_t)back->rows : 0;
    size_t n = (size_t)back->cols * (size_t)back->rows, changed = 0;
    for (size_t i = 0; i < n; ++i) changed += !cell_equal(&front->cells[i], &back->cells[i]);
    return changed;
}
