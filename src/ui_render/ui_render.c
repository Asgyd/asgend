/* Offscreen renderer. See ui_render.h. */
#include "ui_render.h"

#include "ui_render_font.h"

#include <ctype.h>
#include <openssl/evp.h>
#include <pthread.h>
#include <regex.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <zlib.h>

#define MAX_ROWS 400
#define MAX_COLS 400

/* ---------- palette (Catppuccin Mocha / Latte) ---------- */

static const uint8_t PALETTE[2][UI_C_COUNT][3] = {
    {{0x1e, 0x1e, 0x2e}, {0x18, 0x18, 0x25}, {0x11, 0x11, 0x1b}, {0x31, 0x32, 0x44}, {0x45, 0x47, 0x5a}, {0x6c, 0x70, 0x86},
     {0xcd, 0xd6, 0xf4}, {0xa6, 0xad, 0xc8}, {0x89, 0xb4, 0xfa}, {0xcb, 0xa6, 0xf7}, {0xf3, 0x8b, 0xa8}, {0xa6, 0xe3, 0xa1},
     {0xf9, 0xe2, 0xaf}, {0xfa, 0xb3, 0x87}, {0x94, 0xe2, 0xd5}, {0xb4, 0xbe, 0xfe}},
    {{0xef, 0xf1, 0xf5}, {0xe6, 0xe9, 0xef}, {0xdc, 0xe0, 0xe8}, {0xcc, 0xd0, 0xda}, {0xbc, 0xc0, 0xcc}, {0x9c, 0xa0, 0xb0},
     {0x4c, 0x4f, 0x69}, {0x6c, 0x6f, 0x85}, {0x1e, 0x66, 0xf5}, {0x88, 0x39, 0xef}, {0xd2, 0x0f, 0x39}, {0x40, 0xa0, 0x2b},
     {0xdf, 0x8e, 0x1d}, {0xfe, 0x64, 0x0b}, {0x17, 0x92, 0x99}, {0x72, 0x87, 0xfd}},
};

int ui_cell_width(void) { return UI_FONT_CELL_W; }
int ui_cell_height(void) { return UI_FONT_CELL_H; }

/* ---------- UTF-8 ---------- */

static uint32_t utf8_next(const char **p) {
    const unsigned char *s = (const unsigned char *)*p;
    uint32_t cp;
    int n;
    if (s[0] < 0x80) { cp = s[0]; n = 1; }
    else if ((s[0] & 0xE0) == 0xC0 && (s[1] & 0xC0) == 0x80) { cp = (uint32_t)(s[0] & 0x1F) << 6 | (s[1] & 0x3F); n = 2; }
    else if ((s[0] & 0xF0) == 0xE0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) {
        cp = (uint32_t)(s[0] & 0x0F) << 12 | (uint32_t)(s[1] & 0x3F) << 6 | (s[2] & 0x3F); n = 3;
    } else if ((s[0] & 0xF8) == 0xF0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80 && (s[3] & 0xC0) == 0x80) {
        cp = (uint32_t)(s[0] & 0x07) << 18 | (uint32_t)(s[1] & 0x3F) << 12 | (uint32_t)(s[2] & 0x3F) << 6 | (s[3] & 0x3F); n = 4;
    } else { cp = 0xFFFD; n = 1; }
    *p += n;
    return cp;
}

static size_t utf8_put(char *out, uint32_t cp) {
    if (cp < 0x80) { out[0] = (char)cp; return 1; }
    if (cp < 0x800) { out[0] = (char)(0xC0 | cp >> 6); out[1] = (char)(0x80 | (cp & 0x3F)); return 2; }
    if (cp < 0x10000) { out[0] = (char)(0xE0 | cp >> 12); out[1] = (char)(0x80 | (cp >> 6 & 0x3F)); out[2] = (char)(0x80 | (cp & 0x3F)); return 3; }
    out[0] = (char)(0xF0 | cp >> 18); out[1] = (char)(0x80 | (cp >> 12 & 0x3F)); out[2] = (char)(0x80 | (cp >> 6 & 0x3F));
    out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

/* ---------- growable text ---------- */

typedef struct { char *data; size_t length, capacity; } Buf;

static void buf_add(Buf *b, const char *s, size_t n) {
    if (b->length + n + 1 > b->capacity) {
        size_t cap = (b->length + n + 1) * 2;
        char *grown = realloc(b->data, cap);
        if (!grown) return;
        b->data = grown;
        b->capacity = cap;
    }
    memcpy(b->data + b->length, s, n);
    b->length += n;
    b->data[b->length] = '\0';
}

/* ---------- secret masking ---------- */

static regex_t secret_res[3];
static bool secret_ready;
static pthread_once_t secret_once = PTHREAD_ONCE_INIT;

static void secret_init(void) {
    const char *patterns[3] = {
        "(sk|pk|rk|ghp|gho|ghs|xox[abpr]|AKIA)[-_]?[A-Za-z0-9_-]{12,}",
        "(api[_-]?key|access[_-]?token|token|password|passwd|secret|client[_-]?secret)[ \t]*[:=][ \t]*[^ \t\n,;\"'<]+",
        "[Bb]earer [A-Za-z0-9._~+/=-]{12,}",
    };
    secret_ready = true;
    for (int i = 0; i < 3; ++i)
        if (regcomp(&secret_res[i], patterns[i], REG_EXTENDED | REG_ICASE) != 0) secret_ready = false;
}

/* Byte mask of the parts of text that look like secrets. Caller frees. */
static unsigned char *secret_mask(const char *text, bool all) {
    size_t n = strlen(text);
    unsigned char *mask = calloc(n + 1, 1);
    if (!mask) return NULL;
    if (all) { memset(mask, 1, n); return mask; }
    pthread_once(&secret_once, secret_init);
    if (!secret_ready) return mask;
    for (int r = 0; r < 3; ++r) {
        size_t offset = 0;
        regmatch_t m;
        while (offset < n && regexec(&secret_res[r], text + offset, 1, &m, offset ? REG_NOTBOL : 0) == 0 && m.rm_eo > m.rm_so) {
            size_t start = offset + (size_t)m.rm_so, end = offset + (size_t)m.rm_eo;
            if (r == 1) {   /* keep the name, mask the value */
                const char *sep = memchr(text + start, ':', end - start);
                const char *eq = memchr(text + start, '=', end - start);
                const char *cut = sep && (!eq || sep < eq) ? sep : eq;
                if (cut) { start = (size_t)(cut - text) + 1; while (start < end && (text[start] == ' ' || text[start] == '\t')) ++start; }
            } else if (r == 2) start += 7;
            memset(mask + start, 1, end - start);
            offset = end;
        }
    }
    return mask;
}

/* ---------- screen ---------- */

static UiScreen *screen_new(int cols, int rows) {
    UiScreen *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->cols = cols;
    s->rows = rows;
    s->cells = calloc((size_t)cols * (size_t)(rows > 0 ? rows : 1), sizeof(UiCell));
    s->nodes = json_object_new_array();
    s->issues = json_object_new_array();
    for (int i = 0; i < cols * rows; ++i) s->cells[i] = (UiCell){' ', UI_C_TEXT, UI_C_BASE, 0};
    return s;
}

void ui_screen_free(UiScreen *s) {
    if (!s) return;
    free(s->cells);
    json_object_put(s->nodes);
    json_object_put(s->issues);
    free(s);
}

static bool ensure_rows(UiScreen *s, int rows) {
    if (rows <= s->rows) return true;
    if (rows > MAX_ROWS) return false;
    UiCell *grown = realloc(s->cells, (size_t)s->cols * (size_t)rows * sizeof(UiCell));
    if (!grown) return false;
    for (int i = s->cols * s->rows; i < s->cols * rows; ++i) grown[i] = (UiCell){' ', UI_C_TEXT, UI_C_BASE, 0};
    s->cells = grown;
    s->rows = rows;
    return true;
}

static void issue(UiScreen *s, const char *kind, const char *message) {
    json_object *o = json_object_new_object();
    json_object_object_add(o, "kind", json_object_new_string(kind));
    json_object_object_add(o, "message", json_object_new_string(message));
    json_object_array_add(s->issues, o);
}

/* ---------- writer: text into cells with wrapping ---------- */

typedef struct {
    UiScreen *s;
    bool fixed;              /* rows fixed: content beyond is clipped */
    bool clipped;
    int x, y, left, right;
    uint8_t fg, bg, attrs;
    bool pre;                /* keep whitespace and line breaks */
    bool masked;             /* inside a secret element */
    bool space_pending;
    int blank_before;        /* blank lines wanted before the next block */
    int last_heading;        /* level of the previous heading (order check) */
    Buf text;                /* plain text of the current node (for the tree) */
} Writer;

static void put_cell(Writer *w, uint32_t cp, bool masked) {
    if (w->x >= w->right || w->x < 0) return;
    if (w->y >= w->s->rows) {
        if (w->fixed || !ensure_rows(w->s, w->y + 1)) { w->clipped = true; return; }
    }
    UiCell *c = &w->s->cells[w->y * w->s->cols + w->x];
    *c = (UiCell){cp, w->fg, w->bg, (uint8_t)(w->attrs | (masked ? UI_ATTR_MASKED : 0))};
    if (masked) w->s->masked++;
    char tmp[4];
    size_t n = masked ? utf8_put(tmp, 0x2022) : utf8_put(tmp, cp);
    buf_add(&w->text, tmp, n);
    w->x++;
}

static void newline(Writer *w) {
    w->x = w->left;
    w->y++;
    w->space_pending = false;
}

static void block_start(Writer *w, int blank) {
    if (w->x > w->left) newline(w);
    if (blank > w->blank_before) w->blank_before = blank;
    if (w->y > 0) w->y += w->blank_before;
    w->blank_before = 0;
    w->x = w->left;
}

/* Emit UTF-8 text with word wrapping; mask: per-byte secret flags. */
static void write_text(Writer *w, const char *text, const unsigned char *mask) {
    const char *p = text;
    while (*p) {
        if (w->pre) {
            if (*p == '\n') { ++p; newline(w); continue; }
            const char *start = p;
            uint32_t cp = utf8_next(&p);
            if (cp == '\t') { do put_cell(w, ' ', false); while ((w->x - w->left) % 4); continue; }
            if (w->x >= w->right) newline(w);
            put_cell(w, cp, w->masked || (mask && mask[start - text]));
            continue;
        }
        if (isspace((unsigned char)*p)) { w->space_pending = w->x > w->left; ++p; continue; }
        /* a word: up to the next space */
        const char *end = p;
        int width = 0;
        while (*end && !isspace((unsigned char)*end)) { (void)utf8_next(&end); ++width; }
        int need = width + (w->space_pending ? 1 : 0);
        if (w->x + need > w->right && w->x > w->left) newline(w);
        if (w->space_pending && w->x > w->left) {
            UiCell keep = {' ', w->fg, w->bg, (uint8_t)(w->attrs & ~UI_ATTR_UNDERLINE)};
            if (w->y < w->s->rows || (!w->fixed && ensure_rows(w->s, w->y + 1))) {
                if (w->x < w->right && w->y < w->s->rows) w->s->cells[w->y * w->s->cols + w->x] = keep;
            }
            buf_add(&w->text, " ", 1);
            w->x++;
        }
        w->space_pending = false;
        while (p < end) {
            if (w->x >= w->right) newline(w);   /* a word longer than the line */
            const char *start = p;
            uint32_t cp = utf8_next(&p);
            put_cell(w, cp, w->masked || (mask && mask[start - text]));
        }
    }
}

static void write_plain(Writer *w, const char *text, bool all_masked) {
    unsigned char *mask = secret_mask(text, all_masked);
    write_text(w, text, mask);
    free(mask);
}

static json_object *node_add(Writer *w, const char *role, int x, int y, int width, int height, const char *text) {
    json_object *n = json_object_new_object();
    json_object_object_add(n, "role", json_object_new_string(role));
    if (text) {
        while (*text == ' ') ++text;
        size_t len = strlen(text);
        while (len && isspace((unsigned char)text[len - 1])) --len;
        size_t cut = len > 300 ? 300 : len;
        while (cut > 0 && cut < len && ((unsigned char)text[cut] & 0xC0) == 0x80) --cut;
        json_object_object_add(n, "text", json_object_new_string_len(text, (int)cut));
    }
    json_object_object_add(n, "x", json_object_new_int(x));
    json_object_object_add(n, "y", json_object_new_int(y));
    json_object_object_add(n, "w", json_object_new_int(width > 0 ? width : 1));
    json_object_object_add(n, "h", json_object_new_int(height > 0 ? height : 1));
    json_object_array_add(w->s->nodes, n);
    return n;
}

/* ---------- HTML subset ---------- */

typedef struct Node {
    char tag[12];            /* "" = text */
    char *text;
    json_object *attrs;
    struct Node **kids;
    size_t count, capacity;
} Node;

static void node_free(Node *n) {
    if (!n) return;
    for (size_t i = 0; i < n->count; ++i) node_free(n->kids[i]);
    free(n->kids);
    free(n->text);
    json_object_put(n->attrs);
    free(n);
}

static Node *node_new(const char *tag) {
    Node *n = calloc(1, sizeof(*n));
    if (n) (void)snprintf(n->tag, sizeof(n->tag), "%s", tag);
    return n;
}

static void node_append(Node *parent, Node *child) {
    if (parent->count == parent->capacity) {
        size_t cap = parent->capacity ? parent->capacity * 2 : 8;
        Node **grown = realloc(parent->kids, cap * sizeof(Node *));
        if (!grown) { node_free(child); return; }
        parent->kids = grown;
        parent->capacity = cap;
    }
    parent->kids[parent->count++] = child;
}

static const char *attr(const Node *n, const char *name) {
    json_object *v = n->attrs ? json_object_object_get(n->attrs, name) : NULL;
    return v ? json_object_get_string(v) : NULL;
}

static bool tag_is(const Node *n, const char *tag) { return !strcmp(n->tag, tag); }

static char *decode_entities(const char *s, size_t n) {
    Buf out = {0};
    buf_add(&out, "", 0);
    for (size_t i = 0; i < n;) {
        if (s[i] == '&') {
            const char *semi = memchr(s + i, ';', n - i < 12 ? n - i : 12);
            if (semi) {
                size_t len = (size_t)(semi - (s + i));
                char name[16];
                (void)snprintf(name, sizeof(name), "%.*s", (int)(len - 1), s + i + 1);
                uint32_t cp = 0;
                if (name[0] == '#') cp = (uint32_t)(name[1] == 'x' || name[1] == 'X' ? strtoul(name + 2, NULL, 16) : strtoul(name + 1, NULL, 10));
                else if (!strcmp(name, "lt")) cp = '<';
                else if (!strcmp(name, "gt")) cp = '>';
                else if (!strcmp(name, "amp")) cp = '&';
                else if (!strcmp(name, "quot")) cp = '"';
                else if (!strcmp(name, "apos")) cp = '\'';
                else if (!strcmp(name, "nbsp")) cp = 0xA0;
                else if (!strcmp(name, "mdash")) cp = 0x2014;
                else if (!strcmp(name, "ndash")) cp = 0x2013;
                else if (!strcmp(name, "hellip")) cp = 0x2026;
                else if (!strcmp(name, "laquo")) cp = 0xAB;
                else if (!strcmp(name, "raquo")) cp = 0xBB;
                if (cp && cp < 0x110000) {
                    char tmp[4];
                    buf_add(&out, tmp, utf8_put(tmp, cp == 0xA0 ? ' ' : cp));
                    i += len + 1;
                    continue;
                }
            }
        }
        buf_add(&out, s + i, 1);
        ++i;
    }
    return out.data;
}

static bool is_void(const char *tag) {
    static const char *const v[] = {"br", "hr", "img", "input", "meta", "link", "col", "source", "wbr", "area", "base"};
    for (size_t i = 0; i < sizeof(v) / sizeof(v[0]); ++i) if (!strcmp(tag, v[i])) return true;
    return false;
}

static bool is_dropped(const char *tag) {
    static const char *const d[] = {"script", "style", "iframe", "object", "embed", "noscript", "template", "svg", "canvas",
                                    "frame", "frameset", "applet", "head", "title"};
    for (size_t i = 0; i < sizeof(d) / sizeof(d[0]); ++i) if (!strcmp(tag, d[i])) return true;
    return false;
}

/* Tolerant parser: returns a root node; *removed counts dropped elements. */
static Node *parse_html(const char *html, int *removed) {
    Node *root = node_new("root");
    Node *stack[64];
    int depth = 0;
    stack[depth] = root;
    const char *p = html;
    while (root && *p) {
        if (*p == '<') {
            if (!strncmp(p, "<!--", 4)) { const char *e = strstr(p + 4, "-->"); p = e ? e + 3 : p + strlen(p); continue; }
            if (p[1] == '!' || p[1] == '?') { const char *e = strchr(p, '>'); p = e ? e + 1 : p + strlen(p); continue; }
            bool closing = p[1] == '/';
            const char *q = p + (closing ? 2 : 1);
            char tag[12] = "";
            size_t tn = 0;
            while (*q && (isalnum((unsigned char)*q)) && tn + 1 < sizeof(tag)) tag[tn++] = (char)tolower((unsigned char)*q++);
            tag[tn] = '\0';
            if (!tn) { /* a lone '<' is text */
                Node *t = node_new(""); t->text = decode_entities("<", 1); node_append(stack[depth], t); ++p; continue;
            }
            while (isalnum((unsigned char)*q)) ++q;
            json_object *attrs = json_object_new_object();
            while (*q && *q != '>') {
                while (isspace((unsigned char)*q) || *q == '/') ++q;
                if (*q == '>' || !*q) break;
                char name[32] = "";
                size_t nn = 0;
                while (*q && !isspace((unsigned char)*q) && *q != '=' && *q != '>' && *q != '/') {
                    if (nn + 1 < sizeof(name)) name[nn++] = (char)tolower((unsigned char)*q);
                    ++q;
                }
                name[nn] = '\0';
                const char *value = "", *vend = value;
                if (*q == '=') {
                    ++q;
                    char quote = (*q == '"' || *q == '\'') ? *q++ : 0;
                    value = q;
                    while (*q && (quote ? *q != quote : (!isspace((unsigned char)*q) && *q != '>'))) ++q;
                    vend = q;
                    if (quote && *q) ++q;
                }
                if (nn && strncmp(name, "on", 2) != 0) {   /* event handlers are never kept */
                    char *decoded = decode_entities(value, (size_t)(vend - value));
                    json_object_object_add(attrs, name, json_object_new_string(decoded ? decoded : ""));
                    free(decoded);
                }
            }
            bool self_closing = *q && q > p && q[-1] == '/';
            p = *q ? q + 1 : q;
            if (closing) {
                json_object_put(attrs);
                for (int d = depth; d > 0; --d)
                    if (tag_is(stack[d], tag)) { depth = d - 1; break; }
                continue;
            }
            if (is_dropped(tag)) {
                json_object_put(attrs);
                ++*removed;
                /* skip to the matching close tag */
                char close[20];
                (void)snprintf(close, sizeof(close), "</%s", tag);
                const char *e = strcasestr(p, close);
                if (e) { const char *gt = strchr(e, '>'); p = gt ? gt + 1 : e + strlen(e); }
                else if (!self_closing && !is_void(tag)) p += strlen(p);
                continue;
            }
            /* p/li/td/tr close their open siblings */
            const char *implicit[][2] = {{"p", "p"}, {"li", "li"}, {"td", "td"}, {"th", "td"}, {"td", "th"}, {"th", "th"}, {"tr", "tr"}};
            for (size_t k = 0; k < sizeof(implicit) / sizeof(implicit[0]); ++k)
                if (!strcmp(tag, implicit[k][0]) && tag_is(stack[depth], implicit[k][1]) && depth > 0) --depth;
            Node *n = node_new(tag);
            n->attrs = attrs;
            node_append(stack[depth], n);
            if (!self_closing && !is_void(tag) && depth + 1 < 64) stack[++depth] = n;
        } else {
            const char *e = strchr(p, '<');
            size_t len = e ? (size_t)(e - p) : strlen(p);
            Node *t = node_new("");
            t->text = decode_entities(p, len);
            node_append(stack[depth], t);
            p += len;
        }
    }
    return root;
}

static void collect_text(const Node *n, Buf *out) {
    if (!n->tag[0] && n->text) buf_add(out, n->text, strlen(n->text));
    for (size_t i = 0; i < n->count; ++i) collect_text(n->kids[i], out);
}

static void render_node(Writer *w, const Node *n);

static void render_children(Writer *w, const Node *n) {
    for (size_t i = 0; i < n->count; ++i) render_node(w, n->kids[i]);
}

/* A block element recorded in the tree with its text. */
static void render_block(Writer *w, const Node *n, const char *role, int blank, uint8_t fg, uint8_t attrs, json_object **out) {
    block_start(w, blank);
    int y0 = w->y;
    Writer saved = *w;
    w->fg = fg;
    w->attrs = attrs;
    Buf outer = w->text;
    w->text = (Buf){0};
    render_children(w, n);
    char *text = w->text.data;
    if (outer.data || text) buf_add(&outer, text ? text : "", text ? strlen(text) : 0);
    int y1 = w->x > w->left ? w->y + 1 : w->y;
    json_object *node = node_add(w, role, w->left, y0, w->right - w->left, y1 - y0, text ? text : "");
    if (out) *out = node;
    free(text);
    w->text = outer;
    w->fg = saved.fg;
    w->attrs = saved.attrs;
    if (w->x > w->left) newline(w);
    w->blank_before = 1;
}

static void render_inline(Writer *w, const Node *n, const char *role, uint8_t fg, uint8_t attrs, uint8_t bg, json_object **out) {
    uint8_t saved_fg = w->fg, saved_attrs = w->attrs, saved_bg = w->bg;
    if (w->space_pending && w->x > w->left && w->x < w->right) {
        /* the space before the element keeps the surrounding style */
        UiCell *cell = (w->y < w->s->rows) ? &w->s->cells[w->y * w->s->cols + w->x] : NULL;
        if (cell) { *cell = (UiCell){' ', w->fg, w->bg, 0}; buf_add(&w->text, " ", 1); w->x++; w->space_pending = false; }
    }
    int x0 = w->x + (w->space_pending ? 1 : 0), y0 = w->y;
    w->fg = fg;
    w->attrs |= attrs;
    w->bg = bg;
    Buf outer = w->text;
    w->text = (Buf){0};
    render_children(w, n);
    char *text = w->text.data;
    if (outer.data || text) buf_add(&outer, text ? text : "", text ? strlen(text) : 0);
    if (role) {
        bool one_row = w->y == y0;
        json_object *node = node_add(w, role, one_row ? x0 : w->left, y0, one_row ? w->x - x0 : w->right - w->left, w->y - y0 + 1,
                                     text ? text : "");
        if (out) *out = node;
    }
    free(text);
    w->text = outer;
    w->fg = saved_fg;
    w->attrs = saved_attrs;
    w->bg = saved_bg;
}

static void render_table(Writer *w, const Node *table) {
    /* rows: direct tr, or tr inside thead/tbody/tfoot */
    const Node *rows[64];
    size_t nrows = 0;
    for (size_t i = 0; i < table->count && nrows < 64; ++i) {
        const Node *k = table->kids[i];
        if (tag_is(k, "tr")) rows[nrows++] = k;
        else if (tag_is(k, "thead") || tag_is(k, "tbody") || tag_is(k, "tfoot"))
            for (size_t j = 0; j < k->count && nrows < 64; ++j) if (tag_is(k->kids[j], "tr")) rows[nrows++] = k->kids[j];
    }
    int widths[16] = {0}, ncols = 0;
    for (size_t r = 0; r < nrows; ++r) {
        int c = 0;
        for (size_t j = 0; j < rows[r]->count && c < 16; ++j) {
            const Node *cell = rows[r]->kids[j];
            if (!tag_is(cell, "td") && !tag_is(cell, "th")) continue;
            Buf t = {0};
            collect_text(cell, &t);
            int len = 0;
            for (const char *p = t.data ? t.data : ""; *p; ) { (void)utf8_next(&p); ++len; }
            free(t.data);
            if (len > widths[c]) widths[c] = len;
            ++c;
        }
        if (c > ncols) ncols = c;
    }
    if (!ncols) return;
    int avail = w->right - w->left - (ncols - 1) * 3, total = 0;
    for (int c = 0; c < ncols; ++c) { if (widths[c] < 1) widths[c] = 1; total += widths[c]; }
    while (total > avail && avail > ncols) {   /* shrink the widest column */
        int widest = 0;
        for (int c = 1; c < ncols; ++c) if (widths[c] > widths[widest]) widest = c;
        widths[widest]--;
        total--;
    }
    block_start(w, 1);
    int y0 = w->y;
    json_object *table_node = node_add(w, "table", w->left, y0, w->right - w->left, 1, NULL);
    int left = w->left;
    for (size_t r = 0; r < nrows; ++r) {
        int x = left, c = 0, row_y = w->y, row_h = 1;
        json_object *row_node = node_add(w, "row", left, row_y, w->right - left, 1, NULL);
        for (size_t j = 0; j < rows[r]->count && c < ncols; ++j) {
            const Node *cell = rows[r]->kids[j];
            if (!tag_is(cell, "td") && !tag_is(cell, "th")) continue;
            Writer cw = *w;
            cw.left = x;
            cw.right = x + widths[c];
            cw.x = x;
            cw.y = row_y;
            cw.text = (Buf){0};
            cw.space_pending = false;
            cw.blank_before = 0;
            if (tag_is(cell, "th")) { cw.attrs |= UI_ATTR_BOLD; cw.fg = UI_C_LAVENDER; }
            render_children(&cw, cell);
            int h = cw.y - row_y + (cw.x > cw.left ? 1 : 0);
            if (h < 1) h = 1;
            if (h > row_h) row_h = h;
            if (cw.y >= w->s->rows - 1 && !w->fixed) (void)ensure_rows(w->s, cw.y + 1);
            w->clipped = w->clipped || cw.clipped;
            node_add(w, tag_is(cell, "th") ? "columnheader" : "cell", x, row_y, widths[c], h, cw.text.data ? cw.text.data : "");
            free(cw.text.data);
            x += widths[c];
            if (c + 1 < ncols) {
                for (int yy = row_y; yy < row_y + row_h; ++yy) {
                    w->y = yy;
                    w->x = x + 1;
                    uint8_t fg = w->fg;
                    w->fg = UI_C_SURFACE1;
                    put_cell(w, 0x2502, false);
                    w->fg = fg;
                }
                x += 3;
            }
            ++c;
        }
        json_object_object_add(row_node, "h", json_object_new_int(row_h));
        w->y = row_y + row_h;
        w->x = left;
        if (r == 0 && nrows > 1 && rows[0]->count && tag_is(rows[0]->kids[0], "th")) {   /* header rule */
            uint8_t fg = w->fg;
            w->fg = UI_C_SURFACE1;
            for (int xx = left; xx < left + total + (ncols - 1) * 3 && xx < w->right; ++xx) { w->x = xx; put_cell(w, 0x2500, false); }
            w->fg = fg;
            w->y++;
            w->x = left;
        }
    }
    json_object_object_add(table_node, "h", json_object_new_int(w->y - y0));
    json_object_object_add(table_node, "rows", json_object_new_int((int)nrows));
    json_object_object_add(table_node, "columns", json_object_new_int(ncols));
    w->blank_before = 1;
}

static void render_node(Writer *w, const Node *n) {
    if (!n->tag[0]) {
        if (n->text) write_plain(w, n->text, w->masked);
        return;
    }
    bool secret = attr(n, "data-secret") != NULL;
    bool saved_masked = w->masked;
    if (secret) w->masked = true;
    json_object *node = NULL;
    if (n->tag[0] == 'h' && n->tag[1] >= '1' && n->tag[1] <= '6' && !n->tag[2]) {
        int level = n->tag[1] - '0';
        if (w->last_heading && level > w->last_heading + 1) {
            char m[80];
            (void)snprintf(m, sizeof(m), "heading level jumps from h%d to h%d", w->last_heading, level);
            issue(w->s, "heading_order", m);
        }
        w->last_heading = level;
        uint8_t colors[] = {UI_C_MAUVE, UI_C_BLUE, UI_C_TEAL, UI_C_LAVENDER, UI_C_TEXT, UI_C_TEXT};
        render_block(w, n, "heading", 1, colors[level - 1], UI_ATTR_BOLD | (level == 1 ? UI_ATTR_UNDERLINE : 0), &node);
        json_object_object_add(node, "level", json_object_new_int(level));
    } else if (tag_is(n, "p") || tag_is(n, "div") || tag_is(n, "section") || tag_is(n, "article") || tag_is(n, "main") ||
               tag_is(n, "header") || tag_is(n, "footer") || tag_is(n, "nav") || tag_is(n, "aside") || tag_is(n, "form") ||
               tag_is(n, "label") || tag_is(n, "figure") || tag_is(n, "figcaption") || tag_is(n, "dl") || tag_is(n, "dt") ||
               tag_is(n, "dd") || tag_is(n, "body") || tag_is(n, "html")) {
        bool container = !tag_is(n, "p") && !tag_is(n, "label") && !tag_is(n, "dt") && !tag_is(n, "dd") && !tag_is(n, "figcaption");
        if (container) { block_start(w, 0); render_children(w, n); if (w->x > w->left) newline(w); }
        else render_block(w, n, tag_is(n, "label") ? "label" : "paragraph", 1, w->fg, w->attrs, &node);
    } else if (tag_is(n, "pre")) {
        bool saved_pre = w->pre;
        uint8_t saved_bg = w->bg;
        w->pre = true;
        w->bg = UI_C_MANTLE;
        render_block(w, n, "code", 1, UI_C_TEXT, 0, &node);
        w->pre = saved_pre;
        w->bg = saved_bg;
    } else if (tag_is(n, "blockquote")) {
        int saved_left = w->left;
        w->left += 2;
        render_block(w, n, "blockquote", 1, UI_C_SUBTEXT, UI_ATTR_ITALIC, &node);
        w->left = saved_left;
    } else if (tag_is(n, "ul") || tag_is(n, "ol")) {
        block_start(w, 1);
        int y0 = w->y, index = 0;
        json_object *list = node_add(w, "list", w->left, y0, w->right - w->left, 1, NULL);
        int saved_left = w->left;
        for (size_t i = 0; i < n->count; ++i) {
            const Node *li = n->kids[i];
            if (!tag_is(li, "li")) { render_node(w, li); continue; }
            ++index;
            w->x = saved_left;
            char marker[16];
            if (tag_is(n, "ol")) (void)snprintf(marker, sizeof(marker), "%d. ", index);
            else (void)snprintf(marker, sizeof(marker), "%s", "\xe2\x80\xa2 ");
            uint8_t fg = w->fg;
            w->fg = UI_C_OVERLAY0;
            Buf keep = w->text;
            w->text = (Buf){0};
            for (const char *m = marker; *m;) put_cell(w, utf8_next(&m), false);   /* the space is part of the marker */
            free(w->text.data);
            w->text = keep;
            w->fg = fg;
            w->space_pending = false;
            w->left = w->x;
            int item_y = w->y;
            Buf outer = w->text;
            w->text = (Buf){0};
            render_children(w, li);
            node_add(w, "listitem", saved_left, item_y, w->right - saved_left, w->y - item_y + 1, w->text.data ? w->text.data : "");
            free(w->text.data);
            w->text = outer;
            w->left = saved_left;
            if (w->x > w->left || w->y == item_y) newline(w);
        }
        json_object_object_add(list, "h", json_object_new_int(w->y - y0));
        json_object_object_add(list, "items", json_object_new_int(index));
        w->blank_before = 1;
    } else if (tag_is(n, "table")) {
        render_table(w, n);
    } else if (tag_is(n, "br")) {
        newline(w);
    } else if (tag_is(n, "hr")) {
        block_start(w, 1);
        uint8_t fg = w->fg;
        w->fg = UI_C_SURFACE1;
        node_add(w, "separator", w->left, w->y, w->right - w->left, 1, NULL);
        for (int x = w->left; x < w->right; ++x) put_cell(w, 0x2500, false);
        w->fg = fg;
        newline(w);
        w->blank_before = 1;
    } else if (tag_is(n, "b") || tag_is(n, "strong")) {
        render_inline(w, n, NULL, w->fg, UI_ATTR_BOLD, w->bg, NULL);
    } else if (tag_is(n, "i") || tag_is(n, "em")) {
        render_inline(w, n, NULL, UI_C_SUBTEXT, UI_ATTR_ITALIC, w->bg, NULL);
    } else if (tag_is(n, "code") || tag_is(n, "kbd") || tag_is(n, "samp")) {
        render_inline(w, n, w->pre ? NULL : "code", UI_C_PEACH, 0, w->pre ? w->bg : UI_C_SURFACE0, NULL);
    } else if (tag_is(n, "a")) {
        render_inline(w, n, "link", UI_C_BLUE, UI_ATTR_UNDERLINE, w->bg, &node);
        const char *href = attr(n, "href");
        if (node && href) json_object_object_add(node, "href", json_object_new_string(href));
        const char *text = node ? json_object_get_string(json_object_object_get(node, "text")) : "";
        if (!text || !*text) issue(w->s, "link_without_text", href ? href : "(no href)");
    } else if (tag_is(n, "img")) {
        const char *alt = attr(n, "alt");
        char label[300];
        (void)snprintf(label, sizeof(label), "[image: %s]", alt && *alt ? alt : "?");
        int x0 = w->x, y0 = w->y;
        uint8_t fg = w->fg;
        w->fg = UI_C_OVERLAY0;
        write_plain(w, label, false);
        w->fg = fg;
        node = node_add(w, "image", x0, y0, w->x - x0, 1, alt ? alt : "");
        if (!alt || !*alt) issue(w->s, "image_without_alt", attr(n, "src") ? attr(n, "src") : "(no src)");
    } else if (tag_is(n, "input") || tag_is(n, "textarea") || tag_is(n, "select") || tag_is(n, "button")) {
        const char *type = attr(n, "type");
        bool password = type && !strcasecmp(type, "password");
        const char *value = attr(n, "value");
        Buf content = {0};
        if (!value) { collect_text(n, &content); value = content.data ? content.data : ""; }
        const char *label = attr(n, "aria-label") ? attr(n, "aria-label") : attr(n, "placeholder") ? attr(n, "placeholder") : attr(n, "name");
        bool button = tag_is(n, "button") || (type && (!strcasecmp(type, "submit") || !strcasecmp(type, "button")));
        int x0 = w->x + (w->space_pending ? 1 : 0), y0 = w->y;
        uint8_t fg = w->fg, bg = w->bg;
        w->bg = UI_C_SURFACE0;
        w->fg = button ? UI_C_BLUE : UI_C_TEXT;
        Buf keep = w->text;
        w->text = (Buf){0};
        write_text(w, button ? "[ " : "[", NULL);
        bool saved = w->masked;
        w->masked = w->masked || password;
        write_plain(w, *value ? value : (label && !button ? label : " "), w->masked);
        w->masked = saved;
        write_text(w, button ? " ]" : "]", NULL);
        char *shown = w->text.data;
        w->text = keep;
        if (shown) buf_add(&w->text, shown, strlen(shown));
        w->fg = fg;
        w->bg = bg;
        node = node_add(w, button ? "button" : "input", x0, y0, w->x - x0, 1, shown ? shown : "");
        free(shown);
        free(content.data);
        if (password) json_object_object_add(node, "masked", json_object_new_boolean(true));
        if (!button && !label) issue(w->s, "input_without_label", type ? type : "text");
    } else {
        render_children(w, n);   /* span, small, sup, ... */
    }
    if (secret && node) json_object_object_add(node, "masked", json_object_new_boolean(true));
    w->masked = saved_masked;
}

/* ---------- surfaces ---------- */

static void write_at(UiScreen *s, int x, int y, const char *text, uint8_t fg, uint8_t bg, uint8_t attrs, int limit) {
    for (const char *p = text; *p && x < limit && x < s->cols && y < s->rows;) {
        uint32_t cp = utf8_next(&p);
        s->cells[y * s->cols + x] = (UiCell){cp, fg, bg, attrs};
        ++x;
    }
}

UiScreen *ui_render_panel(const UiPanel *panel, int cols, int rows) {
    if (cols < 20) cols = 20;
    if (cols > MAX_COLS) cols = MAX_COLS;
    if (rows < 0) rows = 0;
    if (rows > MAX_ROWS) rows = MAX_ROWS;
    UiScreen *s = screen_new(cols, rows ? rows : 3);
    if (!s) return NULL;
    Writer w = {.s = s, .fixed = rows > 0, .left = 1, .right = cols - 1, .fg = UI_C_TEXT, .bg = UI_C_BASE};
    /* tab bar */
    for (int x = 0; x < cols; ++x) s->cells[x] = (UiCell){' ', UI_C_SUBTEXT, UI_C_MANTLE, 0};
    char tab[200];
    (void)snprintf(tab, sizeof(tab), " %s%s%s ", panel->title ? panel->title : "", panel->badge && *panel->badge ? " \xe2\x97\x8f " : "",
                   panel->badge && *panel->badge ? panel->badge : "");
    int tab_len = 0;
    for (const char *p = tab; *p; ) { (void)utf8_next(&p); ++tab_len; }
    if (tab_len > cols - 2) tab_len = cols - 2;
    write_at(s, 1, 0, tab, panel->focused ? UI_C_TEXT : UI_C_SUBTEXT, panel->focused ? UI_C_BASE : UI_C_MANTLE,
             panel->focused ? UI_ATTR_BOLD : 0, cols - 1);
    if (panel->focused) for (int x = 1; x < 1 + tab_len && x < cols; ++x) s->cells[cols + x] = (UiCell){0x2594, UI_C_LAVENDER, UI_C_BASE, 0};
    if (panel->owner) {
        int len = 0;
        for (const char *p = panel->owner; *p; ) { (void)utf8_next(&p); ++len; }
        int x = cols - 1 - len;
        if (x > tab_len + 3) write_at(s, x, 0, panel->owner, UI_C_OVERLAY0, UI_C_MANTLE, 0, cols - 1);
    }
    json_object *tab_node = node_add(&w, "tab", 2, 0, tab_len > 2 ? tab_len - 2 : 1, 1, panel->title ? panel->title : "");
    if (panel->focused) json_object_object_add(tab_node, "selected", json_object_new_boolean(true));
    if (panel->badge && *panel->badge) json_object_object_add(tab_node, "badge", json_object_new_string(panel->badge));
    if (panel->owner) json_object_object_add(tab_node, "owner", json_object_new_string(panel->owner));
    w.y = 2;
    w.x = w.left;
    const char *kind = panel->kind ? panel->kind : "text";
    if (!strcmp(kind, "html")) {
        int removed = 0;
        Node *root = parse_html(panel->content ? panel->content : "", &removed);
        s->removed = removed;
        if (removed) {
            char m[96];
            (void)snprintf(m, sizeof(m), "%d unsafe element(s) (script, style, frame...) were removed", removed);
            issue(s, "removed_elements", m);
        }
        if (root) render_children(&w, root);
        node_free(root);
    } else if (!strcmp(kind, "url")) {
        w.fg = UI_C_BLUE;
        w.attrs = UI_ATTR_UNDERLINE;
        int y0 = w.y;
        write_plain(&w, "\xe2\x86\x97 ", false);
        write_plain(&w, panel->url ? panel->url : "", false);
        node_add(&w, "link", w.left, y0, w.x - w.left, 1, panel->url ? panel->url : "");
        w.attrs = 0;
        w.fg = UI_C_SUBTEXT;
        block_start(&w, 1);
        if (panel->content && *panel->content) { w.fg = UI_C_TEXT; w.pre = true; write_plain(&w, panel->content, false); }
        else write_plain(&w, "External page: the client embeds it. Offscreen, the Connector can supply ui.surface.capture.", false);
    } else {
        w.pre = true;
        int y0 = w.y;
        Buf outer = w.text;
        w.text = (Buf){0};
        write_plain(&w, panel->content ? panel->content : "", false);
        node_add(&w, "text", w.left, y0, w.right - w.left, w.y - y0 + 1, w.text.data ? w.text.data : "");
        free(w.text.data);
        w.text = outer;
    }
    free(w.text.data);
    if (!rows) {
        int used = w.x > w.left ? w.y + 2 : w.y + 1;
        if (used < 4) used = 4;
        if (used > s->rows) (void)ensure_rows(s, used);
        else s->rows = used;
    }
    if (w.clipped) issue(s, "clipped", "the content is taller than the viewport; part of it is not visible");
    return s;
}

UiScreen *ui_render_status(json_object *items, int cols) {
    if (cols < 20) cols = 20;
    if (cols > MAX_COLS) cols = MAX_COLS;
    UiScreen *s = screen_new(cols, 1);
    if (!s) return NULL;
    Writer w = {.s = s, .fixed = true, .left = 1, .right = cols - 1, .fg = UI_C_SUBTEXT, .bg = UI_C_CRUST, .x = 1};
    for (int x = 0; x < cols; ++x) s->cells[x] = (UiCell){' ', UI_C_SUBTEXT, UI_C_CRUST, 0};
    size_t n = json_object_is_type(items, json_type_array) ? json_object_array_length(items) : 0;
    for (size_t i = 0; i < n; ++i) {
        json_object *item = json_object_array_get_idx(items, i);
        const char *text = json_object_get_string(json_object_object_get(item, "text"));
        const char *tone = json_object_get_string(json_object_object_get(item, "tone"));
        uint8_t color = !tone ? UI_C_OVERLAY0 : !strcmp(tone, "success") ? UI_C_GREEN : !strcmp(tone, "warning") ? UI_C_YELLOW :
                        !strcmp(tone, "error") ? UI_C_RED : !strcmp(tone, "info") ? UI_C_BLUE : UI_C_OVERLAY0;
        if (i) { w.fg = UI_C_SURFACE1; write_text(&w, " \xe2\x94\x82 ", NULL); }
        int x0 = w.x;
        w.fg = color;
        write_text(&w, "\xe2\x97\x8f ", NULL);
        w.fg = UI_C_TEXT;
        Buf keep = w.text;
        w.text = (Buf){0};
        write_plain(&w, text ? text : "", false);
        json_object *node = node_add(&w, "status_item", x0, 0, w.x - x0, 1, w.text.data ? w.text.data : "");
        json_object_object_add(node, "item_id", json_object_new_string(json_object_get_string(json_object_object_get(item, "item_id"))));
        if (tone) json_object_object_add(node, "tone", json_object_new_string(tone));
        free(w.text.data);
        w.text = keep;
    }
    free(w.text.data);
    if (w.clipped) issue(s, "clipped", "the status items do not fit in the line");
    return s;
}

/* ---------- text and tree ---------- */

char *ui_screen_text(const UiScreen *s) {
    Buf out = {0};
    buf_add(&out, "", 0);
    for (int y = 0; y < s->rows; ++y) {
        size_t line_start = out.length;
        for (int x = 0; x < s->cols; ++x) {
            const UiCell *c = &s->cells[y * s->cols + x];
            char tmp[4];
            uint32_t cp = c->attrs & UI_ATTR_MASKED ? 0x2022 : c->cp;
            buf_add(&out, tmp, utf8_put(tmp, cp));
        }
        while (out.length > line_start && out.data[out.length - 1] == ' ') out.data[--out.length] = '\0';
        buf_add(&out, "\n", 1);
    }
    return out.data;
}

json_object *ui_screen_tree(const UiScreen *s, double scale) {
    json_object *tree = json_object_new_object(), *nodes = json_object_new_array();
    int cw = UI_FONT_CELL_W, ch = UI_FONT_CELL_H;
    json_object_object_add(tree, "cols", json_object_new_int(s->cols));
    json_object_object_add(tree, "rows", json_object_new_int(s->rows));
    json_object *cell = json_object_new_object();
    json_object_object_add(cell, "w", json_object_new_double(cw * scale));
    json_object_object_add(cell, "h", json_object_new_double(ch * scale));
    json_object_object_add(tree, "cell", cell);
    for (size_t i = 0; i < json_object_array_length(s->nodes); ++i) {
        json_object *src = json_object_array_get_idx(s->nodes, i), *copy = NULL;
        if (json_object_deep_copy(src, &copy, NULL) != 0) continue;
        int x = json_object_get_int(json_object_object_get(src, "x")), y = json_object_get_int(json_object_object_get(src, "y"));
        int w = json_object_get_int(json_object_object_get(src, "w")), h = json_object_get_int(json_object_object_get(src, "h"));
        json_object *px = json_object_new_object();
        json_object_object_add(px, "x", json_object_new_int((int)(x * cw * scale)));
        json_object_object_add(px, "y", json_object_new_int((int)(y * ch * scale)));
        json_object_object_add(px, "w", json_object_new_int((int)(w * cw * scale)));
        json_object_object_add(px, "h", json_object_new_int((int)(h * ch * scale)));
        json_object_object_add(copy, "px", px);
        json_object_array_add(nodes, copy);
    }
    json_object_object_add(tree, "nodes", nodes);
    json_object_object_add(tree, "issues", json_object_get(s->issues));
    json_object_object_add(tree, "masked_cells", json_object_new_int(s->masked));
    json_object_object_add(tree, "removed_elements", json_object_new_int(s->removed));
    return tree;
}

int ui_screen_diff_cells(const UiScreen *a, const UiScreen *b) {
    int changed = 0, cols = a->cols > b->cols ? a->cols : b->cols, rows = a->rows > b->rows ? a->rows : b->rows;
    for (int y = 0; y < rows; ++y)
        for (int x = 0; x < cols; ++x) {
            bool in_a = x < a->cols && y < a->rows, in_b = x < b->cols && y < b->rows;
            if (!in_a || !in_b) { ++changed; continue; }
            const UiCell *ca = &a->cells[y * a->cols + x], *cb = &b->cells[y * b->cols + x];
            if (ca->cp != cb->cp || ca->fg != cb->fg || ca->bg != cb->bg || ca->attrs != cb->attrs) ++changed;
        }
    return changed;
}

/* ---------- raster ---------- */

static const UiGlyph *glyph_for(uint32_t cp) {
    size_t lo = 0, hi = UI_FONT_GLYPH_COUNT;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (UI_FONT_GLYPHS[mid].codepoint == cp) return &UI_FONT_GLYPHS[mid];
        if (UI_FONT_GLYPHS[mid].codepoint < cp) lo = mid + 1; else hi = mid;
    }
    return NULL;
}

/* Box drawing and block elements are drawn, not taken from the font: lines
   must join across cells. Returns coverage 0..255, or -1 for font glyphs. */
static int box_coverage(uint32_t cp, int px, int py, int cw, int ch) {
    int mx = cw / 2, my = ch / 2;
    bool h = py == my, v = px == mx;
    bool left = px <= mx, right = px >= mx, up = py <= my, down = py >= my;
    switch (cp) {
        case 0x2500: return h ? 255 : 0;                                   /* ─ */
        case 0x2502: return v ? 255 : 0;                                   /* │ */
        case 0x250C: return (h && right) || (v && down) ? 255 : 0;         /* ┌ */
        case 0x2510: return (h && left) || (v && down) ? 255 : 0;          /* ┐ */
        case 0x2514: return (h && right) || (v && up) ? 255 : 0;           /* └ */
        case 0x2518: return (h && left) || (v && up) ? 255 : 0;            /* ┘ */
        case 0x251C: return v || (h && right) ? 255 : 0;                   /* ├ */
        case 0x2524: return v || (h && left) ? 255 : 0;                    /* ┤ */
        case 0x252C: return h || (v && down) ? 255 : 0;                    /* ┬ */
        case 0x2534: return h || (v && up) ? 255 : 0;                      /* ┴ */
        case 0x253C: return h || v ? 255 : 0;                              /* ┼ */
        case 0x2580: return py < my ? 255 : 0;                             /* ▀ */
        case 0x2584: return py >= my ? 255 : 0;                            /* ▄ */
        case 0x2588: return 255;                                           /* █ */
        case 0x2581: return py >= ch - 2 ? 255 : 0;                        /* ▁ */
        case 0x2594: return py < 2 ? 255 : 0;                              /* ▔ */
        default: return -1;
    }
}

UiImage *ui_rasterize(const UiScreen *s, UiTheme theme) {
    int cw = UI_FONT_CELL_W, ch = UI_FONT_CELL_H;
    UiImage *img = calloc(1, sizeof(*img));
    if (!img) return NULL;
    img->width = s->cols * cw;
    img->height = s->rows * ch;
    img->rgb = malloc((size_t)img->width * (size_t)img->height * 3);
    if (!img->rgb) { free(img); return NULL; }
    const uint8_t (*pal)[3] = PALETTE[theme == UI_THEME_LIGHT ? 1 : 0];
    const UiGlyph *missing = glyph_for(0xFFFD);
    for (int cy = 0; cy < s->rows; ++cy)
        for (int cx = 0; cx < s->cols; ++cx) {
            const UiCell *c = &s->cells[cy * s->cols + cx];
            const uint8_t *fg = pal[c->fg < UI_C_COUNT ? c->fg : UI_C_TEXT], *bg = pal[c->bg < UI_C_COUNT ? c->bg : UI_C_BASE];
            uint32_t cp = c->attrs & UI_ATTR_MASKED ? 0x2022 : c->cp;
            const UiGlyph *g = cp == ' ' ? NULL : glyph_for(cp);
            if (!g && cp != ' ') g = missing;
            bool drawn = box_coverage(cp, 0, 0, cw, ch) >= 0;
            if (drawn) g = NULL;
            const char *bits = g ? (c->attrs & UI_ATTR_BOLD ? g->bold : g->regular) : NULL;
            for (int py = 0; py < ch; ++py) {
                uint8_t *row = img->rgb + ((size_t)(cy * ch + py) * (size_t)img->width + (size_t)cx * cw) * 3;
                for (int px = 0; px < cw; ++px) {
                    int coverage = 0;
                    if (bits) {
                        int idx = py * cw + px;
                        unsigned char byte = (unsigned char)bits[idx / 2];
                        coverage = (idx % 2 ? byte & 0x0F : byte >> 4) * 17;   /* 0..255 */
                    }
                    if (c->attrs & UI_ATTR_ITALIC && bits) {
                        /* slant: shift upper rows right by one pixel */
                        int sx = px - (py < ch / 2 ? 1 : 0);
                        coverage = 0;
                        if (sx >= 0) {
                            int idx = py * cw + sx;
                            unsigned char byte = (unsigned char)bits[idx / 2];
                            coverage = (idx % 2 ? byte & 0x0F : byte >> 4) * 17;
                        }
                    }
                    if (drawn) coverage = box_coverage(cp, px, py, cw, ch);
                    if ((c->attrs & UI_ATTR_UNDERLINE) && py == ch - 2) coverage = 255;
                    for (int k = 0; k < 3; ++k) row[px * 3 + k] = (uint8_t)((fg[k] * coverage + bg[k] * (255 - coverage)) / 255);
                }
            }
        }
    return img;
}

void ui_image_free(UiImage *image) {
    if (!image) return;
    free(image->rgb);
    free(image);
}

UiImage *ui_image_crop(const UiImage *src, int x, int y, int w, int h) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > src->width) w = src->width - x;
    if (y + h > src->height) h = src->height - y;
    if (w <= 0 || h <= 0) return NULL;
    UiImage *out = calloc(1, sizeof(*out));
    if (!out) return NULL;
    out->width = w;
    out->height = h;
    out->rgb = malloc((size_t)w * (size_t)h * 3);
    if (!out->rgb) { free(out); return NULL; }
    for (int r = 0; r < h; ++r) memcpy(out->rgb + (size_t)r * w * 3, src->rgb + ((size_t)(y + r) * src->width + x) * 3, (size_t)w * 3);
    return out;
}

UiImage *ui_image_scale(const UiImage *src, double f) {
    if (f <= 0 || f > 4) return NULL;
    int w = (int)(src->width * f + 0.5), h = (int)(src->height * f + 0.5);
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    UiImage *out = calloc(1, sizeof(*out));
    if (!out) return NULL;
    out->width = w;
    out->height = h;
    out->rgb = malloc((size_t)w * (size_t)h * 3);
    if (!out->rgb) { free(out); return NULL; }
    for (int y = 0; y < h; ++y) {
        int y0 = (int)(y / f), y1 = (int)((y + 1) / f);
        if (y1 <= y0) y1 = y0 + 1;
        if (y1 > src->height) y1 = src->height;
        for (int x = 0; x < w; ++x) {
            int x0 = (int)(x / f), x1 = (int)((x + 1) / f);
            if (x1 <= x0) x1 = x0 + 1;
            if (x1 > src->width) x1 = src->width;
            unsigned long sum[3] = {0, 0, 0}, n = 0;
            for (int yy = y0; yy < y1; ++yy)
                for (int xx = x0; xx < x1; ++xx) {
                    const uint8_t *p = src->rgb + ((size_t)yy * src->width + xx) * 3;
                    sum[0] += p[0]; sum[1] += p[1]; sum[2] += p[2]; ++n;
                }
            uint8_t *o = out->rgb + ((size_t)y * w + x) * 3;
            for (int k = 0; k < 3; ++k) o[k] = (uint8_t)(n ? sum[k] / n : 0);
        }
    }
    return out;
}

UiImage *ui_image_diff(const UiImage *a, const UiImage *b, UiDiff *out) {
    UiImage *d = calloc(1, sizeof(*d));
    if (!d) return NULL;
    d->width = b->width;
    d->height = b->height;
    d->rgb = malloc((size_t)b->width * (size_t)b->height * 3);
    if (!d->rgb) { free(d); return NULL; }
    long changed = 0;
    int minx = b->width, miny = b->height, maxx = -1, maxy = -1;
    for (int y = 0; y < b->height; ++y)
        for (int x = 0; x < b->width; ++x) {
            const uint8_t *pb = b->rgb + ((size_t)y * b->width + x) * 3;
            bool differs = x >= a->width || y >= a->height;
            if (!differs) {
                const uint8_t *pa = a->rgb + ((size_t)y * a->width + x) * 3;
                differs = pa[0] != pb[0] || pa[1] != pb[1] || pa[2] != pb[2];
            }
            uint8_t *o = d->rgb + ((size_t)y * b->width + x) * 3;
            if (differs) {
                ++changed;
                o[0] = 0xf3; o[1] = 0x8b; o[2] = 0xa8;   /* Catppuccin red */
                if (x < minx) minx = x;
                if (y < miny) miny = y;
                if (x > maxx) maxx = x;
                if (y > maxy) maxy = y;
            } else {
                for (int k = 0; k < 3; ++k) o[k] = (uint8_t)(pb[k] / 3);   /* unchanged: dimmed */
            }
        }
    /* rows that only exist in a */
    if (a->height > b->height || a->width > b->width)
        changed += (long)a->width * a->height - (long)(a->width < b->width ? a->width : b->width) * (a->height < b->height ? a->height : b->height);
    if (out) {
        *out = (UiDiff){.changed_pixels = changed, .changed_cells = -1};
        if (maxx >= 0) { out->x = minx; out->y = miny; out->w = maxx - minx + 1; out->h = maxy - miny + 1; }
    }
    return d;
}

/* ---------- PNG ---------- */

static void put32(unsigned char *p, uint32_t v) { p[0] = (unsigned char)(v >> 24); p[1] = (unsigned char)(v >> 16); p[2] = (unsigned char)(v >> 8); p[3] = (unsigned char)v; }

static void chunk(Buf *out, const char *type, const unsigned char *data, size_t n) {
    unsigned char head[8];
    put32(head, (uint32_t)n);
    memcpy(head + 4, type, 4);
    buf_add(out, (const char *)head, 8);
    if (n) buf_add(out, (const char *)data, n);
    uLong crc = crc32(0L, (const Bytef *)type, 4);
    if (n) crc = crc32(crc, data, (uInt)n);
    unsigned char tail[4];
    put32(tail, (uint32_t)crc);
    buf_add(out, (const char *)tail, 4);
}

unsigned char *ui_png_encode(const UiImage *img, size_t *length) {
    size_t stride = (size_t)img->width * 3, raw_len = (stride + 1) * (size_t)img->height;
    unsigned char *raw = malloc(raw_len);
    if (!raw) return NULL;
    for (int y = 0; y < img->height; ++y) {
        unsigned char *row = raw + (stride + 1) * (size_t)y;
        const unsigned char *src = img->rgb + stride * (size_t)y;
        row[0] = 1;   /* Sub filter: flat UI compresses well */
        for (size_t i = 0; i < stride; ++i) row[1 + i] = (unsigned char)(src[i] - (i >= 3 ? src[i - 3] : 0));
    }
    uLongf zlen = compressBound((uLong)raw_len);
    unsigned char *z = malloc(zlen);
    if (!z || compress2(z, &zlen, raw, (uLong)raw_len, 9) != Z_OK) { free(raw); free(z); return NULL; }
    free(raw);
    Buf out = {0};
    buf_add(&out, "\x89PNG\r\n\x1a\n", 8);
    unsigned char ihdr[13];
    put32(ihdr, (uint32_t)img->width);
    put32(ihdr + 4, (uint32_t)img->height);
    ihdr[8] = 8; ihdr[9] = 2; ihdr[10] = 0; ihdr[11] = 0; ihdr[12] = 0;
    chunk(&out, "IHDR", ihdr, 13);
    chunk(&out, "IDAT", z, zlen);
    chunk(&out, "IEND", NULL, 0);
    free(z);
    if (length) *length = out.length;
    return (unsigned char *)out.data;
}

void ui_image_hash(const UiImage *img, char out[65]) {
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int n = 0;
    unsigned char dims[8];
    put32(dims, (uint32_t)img->width);
    put32(dims + 4, (uint32_t)img->height);
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    EVP_DigestInit_ex(ctx, EVP_sha256(), NULL);
    EVP_DigestUpdate(ctx, dims, 8);
    EVP_DigestUpdate(ctx, img->rgb, (size_t)img->width * img->height * 3);
    EVP_DigestFinal_ex(ctx, digest, &n);
    EVP_MD_CTX_free(ctx);
    for (unsigned i = 0; i < 32; ++i) (void)snprintf(out + i * 2, 3, "%02x", digest[i]);
    out[64] = '\0';
}

/* ---------- PNG decoding ---------- */

static uint32_t get32(const unsigned char *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

static int paeth(int a, int b, int c) {
    int p = a + b - c, pa = abs(p - a), pb = abs(p - b), pc = abs(p - c);
    return pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
}

static void set_err(char *err, size_t size, const char *message) { if (err && size) (void)snprintf(err, size, "%s", message); }

UiImage *ui_png_decode(const unsigned char *data, size_t length, char *err, size_t err_size) {
    if (length < 33 || memcmp(data, "\x89PNG\r\n\x1a\n", 8) != 0) { set_err(err, err_size, "not a PNG image"); return NULL; }
    uint32_t width = 0, height = 0;
    int depth = 0, color = -1, interlace = 0;
    Buf z = {0};
    for (size_t pos = 8; pos + 12 <= length;) {
        uint32_t len = get32(data + pos);
        if (len > length - pos - 12) { free(z.data); set_err(err, err_size, "truncated PNG"); return NULL; }
        const unsigned char *type = data + pos + 4, *body = data + pos + 8;
        if (!memcmp(type, "IHDR", 4) && len >= 13) {
            width = get32(body); height = get32(body + 4); depth = body[8]; color = body[9]; interlace = body[12];
        } else if (!memcmp(type, "IDAT", 4)) buf_add(&z, (const char *)body, len);
        else if (!memcmp(type, "IEND", 4)) break;
        pos += 12 + len;
    }
    int channels = color == 0 ? 1 : color == 2 ? 3 : color == 4 ? 2 : color == 6 ? 4 : 0;
    if (!width || !height || depth != 8 || !channels || interlace || (uint64_t)width * height > 64ull * 1024 * 1024 || !z.data) {
        free(z.data);
        set_err(err, err_size, "unsupported PNG (8-bit gray/RGB/RGBA, not interlaced, at most 64 megapixels)");
        return NULL;
    }
    size_t stride = (size_t)width * channels;
    uLongf raw_len = (uLongf)((stride + 1) * height);
    unsigned char *raw = malloc(raw_len);
    if (!raw || uncompress(raw, &raw_len, (const Bytef *)z.data, (uLong)z.length) != Z_OK || raw_len != (stride + 1) * height) {
        free(raw); free(z.data);
        set_err(err, err_size, "corrupt PNG data");
        return NULL;
    }
    free(z.data);
    UiImage *img = calloc(1, sizeof(*img));
    if (!img || !(img->rgb = malloc((size_t)width * height * 3))) { free(img); free(raw); set_err(err, err_size, "out of memory"); return NULL; }
    img->width = (int)width;
    img->height = (int)height;
    unsigned char *prev = NULL;
    for (uint32_t y = 0; y < height; ++y) {
        unsigned char *row = raw + (stride + 1) * y, filter = row[0], *cur = row + 1;
        for (size_t i = 0; i < stride; ++i) {
            int a = i >= (size_t)channels ? cur[i - channels] : 0, b = prev ? prev[i] : 0, c = prev && i >= (size_t)channels ? prev[i - channels] : 0;
            int add = filter == 1 ? a : filter == 2 ? b : filter == 3 ? (a + b) / 2 : filter == 4 ? paeth(a, b, c) : 0;
            cur[i] = (unsigned char)(cur[i] + add);
        }
        for (uint32_t x = 0; x < width; ++x) {
            const unsigned char *px = cur + (size_t)x * channels;
            uint8_t *o = img->rgb + ((size_t)y * width + x) * 3;
            if (channels <= 2) { o[0] = o[1] = o[2] = channels == 2 ? (uint8_t)(px[0] * px[1] / 255) : px[0]; }
            else if (channels == 3) { o[0] = px[0]; o[1] = px[1]; o[2] = px[2]; }
            else { for (int k = 0; k < 3; ++k) o[k] = (uint8_t)(px[k] * px[3] / 255); }
        }
        prev = cur;
    }
    free(raw);
    return img;
}

void ui_image_fill(UiImage *img, int x, int y, int w, int h, uint8_t r, uint8_t g, uint8_t b) {
    for (int yy = y < 0 ? 0 : y; yy < y + h && yy < img->height; ++yy)
        for (int xx = x < 0 ? 0 : x; xx < x + w && xx < img->width; ++xx) {
            uint8_t *p = img->rgb + ((size_t)yy * img->width + xx) * 3;
            p[0] = r; p[1] = g; p[2] = b;
        }
}
