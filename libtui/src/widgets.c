/* The widget graph: containers with responsive hiding, labels, lists, trees,
 * text views, the rectangular input, the tile timeline, tabs and modals.
 * Widgets never draw borders: areas are distinguished by background accents. */
#include "internal.h"

#include <stdlib.h>
#include <string.h>

#define AUTO_SIZE (-1)

/* ---------------------------------------------------------------- base */

TuiWidget *tui_widget_new(const TuiWidgetClass *cls, const char *id, size_t data_size) {
    TuiWidget *w = calloc(1, sizeof(*w) + data_size);
    if (!w) return NULL;
    w->cls = cls;
    w->data = data_size ? (void *)(w + 1) : NULL;
    w->flex = 1;
    w->style = (TuiStyle){TUI_COLOR_KEEP, TUI_COLOR_KEEP, 0};
    if (id) (void)snprintf(w->id, sizeof(w->id), "%s", id);
    return w;
}

void tui_widget_free(TuiWidget *w) {
    if (!w) return;
    for (size_t i = 0; i < w->child_count; ++i) tui_widget_free(w->children[i]);
    free(w->children);
    if (w->cls && w->cls->destroy) w->cls->destroy(w);
    free(w);
}

int tui_widget_add(TuiWidget *parent, TuiWidget *child) {
    if (!parent || !child) return -1;
    if (parent->child_count == parent->child_capacity) {
        size_t cap = parent->child_capacity ? parent->child_capacity * 2 : 4;
        TuiWidget **next = realloc(parent->children, cap * sizeof(*next));
        if (!next) return -1;
        parent->children = next;
        parent->child_capacity = cap;
    }
    parent->children[parent->child_count++] = child;
    child->parent = parent;
    return 0;
}

TuiWidget *tui_widget_find(TuiWidget *root, const char *id) {
    if (!root || !id) return NULL;
    if (!strcmp(root->id, id)) return root;
    for (size_t i = 0; i < root->child_count; ++i) {
        TuiWidget *found = tui_widget_find(root->children[i], id);
        if (found) return found;
    }
    return NULL;
}

bool tui_widget_visible(const TuiWidget *w) {
    for (; w; w = w->parent)
        if (w->hidden || w->squeezed) return false;
    return true;
}

static void layout_tree(TuiWidget *w) {
    if (w->cls && w->cls->layout) w->cls->layout(w);
    for (size_t i = 0; i < w->child_count; ++i) {
        TuiWidget *c = w->children[i];
        if (!w->cls || !w->cls->layout) c->rect = w->rect;   /* default: fill */
        if (!c->hidden && !c->squeezed) layout_tree(c);
    }
}

static void draw_tree(TuiWidget *w, TuiBuffer *buffer, TuiCursor *cursor) {
    if (w->hidden || w->squeezed || w->rect.w <= 0 || w->rect.h <= 0) return;
    if (w->style.bg != TUI_COLOR_KEEP) tui_fill(buffer, w->rect, w->style);
    if (w->cls && w->cls->draw) w->cls->draw(w, buffer, cursor);
    for (size_t i = 0; i < w->child_count; ++i) draw_tree(w->children[i], buffer, cursor);
}

void tui_widget_render(TuiWidget *root, TuiBuffer *buffer, TuiCursor *cursor) {
    if (!root) return;
    root->rect = (TuiRect){0, 0, buffer->cols, buffer->rows};
    layout_tree(root);
    draw_tree(root, buffer, cursor);
}

TuiWidget *tui_widget_at(TuiWidget *root, int x, int y) {
    if (!root || root->hidden || root->squeezed || !tui_rect_contains(root->rect, x, y)) return NULL;
    for (size_t i = root->child_count; i-- > 0;) {   /* topmost (last drawn) first */
        TuiWidget *hit = tui_widget_at(root->children[i], x, y);
        if (hit) return hit;
    }
    return root;
}

static void clear_focus(TuiWidget *w) {
    w->focused = false;
    for (size_t i = 0; i < w->child_count; ++i) clear_focus(w->children[i]);
}

void tui_widget_focus(TuiWidget *root, TuiWidget *widget) {
    clear_focus(root);
    if (widget) widget->focused = true;
}

TuiWidget *tui_widget_focused(TuiWidget *root) {
    if (!root) return NULL;
    if (root->focused) return root;
    for (size_t i = 0; i < root->child_count; ++i) {
        TuiWidget *f = tui_widget_focused(root->children[i]);
        if (f) return f;
    }
    return NULL;
}

static void collect_focusable(TuiWidget *w, TuiWidget **out, size_t *count, size_t cap) {
    if (w->hidden || w->squeezed) return;
    if (w->focusable && *count < cap) out[(*count)++] = w;
    for (size_t i = 0; i < w->child_count; ++i) collect_focusable(w->children[i], out, count, cap);
}

void tui_widget_focus_next(TuiWidget *root, int direction) {
    TuiWidget *list[64];
    size_t count = 0;
    collect_focusable(root, list, &count, 64);
    if (!count) return;
    TuiWidget *current = tui_widget_focused(root);
    size_t index = 0;
    for (size_t i = 0; i < count; ++i)
        if (list[i] == current) index = i;
    if (current) index = (index + count + (size_t)(direction < 0 ? -1 : 1)) % count;
    tui_widget_focus(root, list[index]);
}

bool tui_widget_dispatch(TuiWidget *root, const TuiEvent *event) {
    TuiWidget *target = NULL;
    if (event->type == TUI_EV_MOUSE) target = tui_widget_at(root, event->x, event->y);
    else target = tui_widget_focused(root);
    for (TuiWidget *w = target; w; w = w->parent) {
        if (!tui_widget_visible(w)) continue;
        if (event->type == TUI_EV_MOUSE && event->action == TUI_MOUSE_PRESS && w->focusable && !w->focused)
            tui_widget_focus(root, w);
        if (w->cls && w->cls->event && w->cls->event(w, event)) return true;
    }
    return false;
}

uint64_t tui_widget_animate(TuiWidget *root, uint64_t now_ns) {
    if (!root || root->hidden || root->squeezed) return 0;
    uint64_t next = root->cls && root->cls->animate ? root->cls->animate(root, now_ns) : 0;
    for (size_t i = 0; i < root->child_count; ++i) {
        uint64_t n = tui_widget_animate(root->children[i], now_ns);
        if (n && (!next || n < next)) next = n;
    }
    return next;
}

const char *tui_spinner_frame(uint64_t now_ns) {
    static const char *const frames[] = {"⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"};
    return frames[(now_ns / 80000000ull) % 10];
}

static TuiStyle style_of(TuiColor fg, TuiColor bg, uint16_t attr) { return (TuiStyle){fg, bg, attr}; }

/* ---------------------------------------------------------------- boxes */

typedef struct { int axis; int gap; int pad[4]; } BoxData;   /* axis 0 = horizontal */

static int child_measure(TuiWidget *c, int axis, int cross, int avail) {
    if (!c->cls || !c->cls->measure) return 0;
    int w = 0, h = 0;
    if (axis == 0) c->cls->measure(c, avail, cross, &w, &h);
    else c->cls->measure(c, cross, avail, &w, &h);
    return axis == 0 ? w : h;
}

static void box_layout(TuiWidget *box) {
    BoxData *d = box->data;
    TuiRect inner = {box->rect.x + d->pad[3], box->rect.y + d->pad[0], box->rect.w - d->pad[1] - d->pad[3],
                     box->rect.h - d->pad[0] - d->pad[2]};
    if (inner.w < 0) inner.w = 0;
    if (inner.h < 0) inner.h = 0;
    int total = d->axis == 0 ? inner.w : inner.h;
    int cross = d->axis == 0 ? inner.h : inner.w;
    size_t n = box->child_count;
    if (n == 0) return;
    int *size = calloc(n, sizeof(int));
    if (!size) return;
    for (size_t i = 0; i < n; ++i) box->children[i]->squeezed = false;
    /* Responsive: squeeze out children (highest hide_order first) while the
     * minimum sizes don't fit. */
    for (;;) {
        int need = 0, visible = 0;
        for (size_t i = 0; i < n; ++i) {
            TuiWidget *c = box->children[i];
            if (c->hidden || c->squeezed) continue;
            ++visible;
            int s = c->fixed == AUTO_SIZE ? child_measure(c, d->axis, cross, total) : c->fixed;
            if (c->percent > 0) {
                int share = total * c->percent / 100;
                s = share > c->min_size ? share : c->min_size;
            }
            if (s <= 0) s = c->min_size;
            if (c->fixed == 0 && c->percent == 0) s = c->min_size;
            need += s;
        }
        if (visible > 1) need += d->gap * (visible - 1);
        if (need <= total) break;
        TuiWidget *victim = NULL;
        for (size_t i = 0; i < n; ++i) {
            TuiWidget *c = box->children[i];
            if (c->hidden || c->squeezed || c->hide_order <= 0) continue;
            if (!victim || c->hide_order > victim->hide_order) victim = c;
        }
        if (!victim) break;
        victim->squeezed = true;
    }
    int used = 0, flex_total = 0, visible = 0;
    for (size_t i = 0; i < n; ++i) {
        TuiWidget *c = box->children[i];
        if (c->hidden || c->squeezed) continue;
        ++visible;
        if (c->fixed > 0) size[i] = c->fixed;
        else if (c->fixed == AUTO_SIZE) size[i] = child_measure(c, d->axis, cross, total);
        else if (c->percent > 0) size[i] = total * c->percent / 100;
        if (size[i] && size[i] < c->min_size) size[i] = c->min_size;
        if (c->fixed == 0 && c->percent == 0) flex_total += c->flex > 0 ? c->flex : 1;
        used += size[i];
    }
    if (visible > 1) used += d->gap * (visible - 1);
    int remaining = total - used;
    if (flex_total > 0) {
        int left = remaining > 0 ? remaining : 0;
        int given = 0, flex_seen = 0;
        for (size_t i = 0; i < n; ++i) {
            TuiWidget *c = box->children[i];
            if (c->hidden || c->squeezed || c->fixed != 0 || c->percent != 0) continue;
            int weight = c->flex > 0 ? c->flex : 1;
            flex_seen += weight;
            int share = left * flex_seen / flex_total - given;
            given += share;
            size[i] = share > c->min_size ? share : c->min_size;
        }
    }
    /* Overflow: shrink from the end. */
    int sum = visible > 1 ? d->gap * (visible - 1) : 0;
    for (size_t i = 0; i < n; ++i) sum += size[i];
    for (size_t i = n; i-- > 0 && sum > total;) {
        int cut = sum - total;
        if (cut > size[i]) cut = size[i];
        size[i] -= cut;
        sum -= cut;
    }
    int pos = d->axis == 0 ? inner.x : inner.y;
    bool first = true;
    for (size_t i = 0; i < n; ++i) {
        TuiWidget *c = box->children[i];
        if (c->hidden || c->squeezed) continue;
        if (!first) pos += d->gap;
        first = false;
        c->rect = d->axis == 0 ? (TuiRect){pos, inner.y, size[i], inner.h} : (TuiRect){inner.x, pos, inner.w, size[i]};
        pos += size[i];
    }
    free(size);
}

static void box_measure(TuiWidget *box, int avail_w, int avail_h, int *w, int *h) {
    BoxData *d = box->data;
    int along = 0, across = 0;
    for (size_t i = 0; i < box->child_count; ++i) {
        TuiWidget *c = box->children[i];
        if (c->hidden) continue;
        int cw = 0, ch = 0;
        if (c->cls && c->cls->measure) c->cls->measure(c, avail_w, avail_h, &cw, &ch);
        if (c->fixed > 0) { if (d->axis == 0) cw = c->fixed; else ch = c->fixed; }
        if (d->axis == 0) { along += cw; if (ch > across) across = ch; }
        else { along += ch; if (cw > across) across = cw; }
    }
    *w = (d->axis == 0 ? along : across) + d->pad[1] + d->pad[3];
    *h = (d->axis == 0 ? across : along) + d->pad[0] + d->pad[2];
}

static const TuiWidgetClass HBOX_CLASS = {.name = "hbox", .layout = box_layout, .measure = box_measure};
static const TuiWidgetClass VBOX_CLASS = {.name = "vbox", .layout = box_layout, .measure = box_measure};
static const TuiWidgetClass STACK_CLASS = {.name = "stack"};

TuiWidget *tui_hbox(const char *id) {
    TuiWidget *w = tui_widget_new(&HBOX_CLASS, id, sizeof(BoxData));
    if (w) ((BoxData *)w->data)->axis = 0;
    return w;
}

TuiWidget *tui_vbox(const char *id) {
    TuiWidget *w = tui_widget_new(&VBOX_CLASS, id, sizeof(BoxData));
    if (w) ((BoxData *)w->data)->axis = 1;
    return w;
}

TuiWidget *tui_stack(const char *id) { return tui_widget_new(&STACK_CLASS, id, 0); }

void tui_box_set_gap(TuiWidget *box, int gap) {
    if (box && (box->cls == &HBOX_CLASS || box->cls == &VBOX_CLASS)) ((BoxData *)box->data)->gap = gap;
}

void tui_box_set_padding(TuiWidget *box, int top, int right, int bottom, int left) {
    if (!box || (box->cls != &HBOX_CLASS && box->cls != &VBOX_CLASS)) return;
    BoxData *d = box->data;
    d->pad[0] = top; d->pad[1] = right; d->pad[2] = bottom; d->pad[3] = left;
}

/* ---------------------------------------------------------------- label */

typedef struct { char *text; TuiStyle style; int align; } LabelData;

static void label_measure(TuiWidget *w, int avail_w, int avail_h, int *mw, int *mh) {
    (void)avail_h;
    LabelData *d = w->data;
    size_t lines = d->text ? tui_wrap(d->text, strlen(d->text), avail_w > 0 ? avail_w : 1, NULL, 0) : 0;
    *mw = d->text ? tui_text_width(d->text) : 0;
    *mh = (int)lines;
}

static void label_draw(TuiWidget *w, TuiBuffer *b, TuiCursor *cursor) {
    (void)cursor;
    LabelData *d = w->data;
    if (!d->text) return;
    size_t len = strlen(d->text);
    TuiLine lines[256];
    size_t n = tui_wrap(d->text, len, w->rect.w, lines, 256);
    if (n > 256) n = 256;
    for (size_t i = 0; i < n && (int)i < w->rect.h; ++i) {
        int x = w->rect.x;
        if (d->align == TUI_ALIGN_CENTER) x += (w->rect.w - lines[i].width) / 2;
        else if (d->align == TUI_ALIGN_RIGHT) x += w->rect.w - lines[i].width;
        tui_printn(b, w->rect, x, w->rect.y + (int)i, d->text + lines[i].start, lines[i].length, d->style);
    }
}

static void label_destroy(TuiWidget *w) { free(((LabelData *)w->data)->text); }

static const TuiWidgetClass LABEL_CLASS = {.name = "label", .measure = label_measure, .draw = label_draw,
                                           .destroy = label_destroy};

TuiWidget *tui_label(const char *id, const char *text, TuiStyle style) {
    TuiWidget *w = tui_widget_new(&LABEL_CLASS, id, sizeof(LabelData));
    if (!w) return NULL;
    LabelData *d = w->data;
    d->style = style;
    d->text = strdup(text ? text : "");
    return w;
}

void tui_label_set(TuiWidget *w, const char *text) {
    if (!w || w->cls != &LABEL_CLASS) return;
    LabelData *d = w->data;
    if (d->text && text && !strcmp(d->text, text)) return;
    free(d->text);
    d->text = strdup(text ? text : "");
}

void tui_label_set_style(TuiWidget *w, TuiStyle style) {
    if (w && w->cls == &LABEL_CLASS) ((LabelData *)w->data)->style = style;
}

void tui_label_set_align(TuiWidget *w, int align) {
    if (w && w->cls == &LABEL_CLASS) ((LabelData *)w->data)->align = align;
}

/* ---------------------------------------------------------------- list / tree */

typedef struct {
    TuiListSource list;
    TuiTreeSource tree;
    bool is_tree, two_line;
    size_t selected, scroll;
    char placeholder[160];
} ListData;

static size_t list_count(ListData *d) {
    return d->is_tree ? (d->tree.count ? d->tree.count(d->tree.ctx) : 0) : (d->list.count ? d->list.count(d->list.ctx) : 0);
}

static void list_row(ListData *d, size_t i, TuiListRow *row, bool *expandable, bool *expanded) {
    memset(row, 0, sizeof(*row));
    row->style = style_of(TUI_COLOR_KEEP, TUI_COLOR_KEEP, 0);
    row->icon_color = TUI_COLOR_KEEP;
    *expandable = *expanded = false;
    if (d->is_tree) d->tree.node(d->tree.ctx, i, row, expandable, expanded);
    else d->list.row(d->list.ctx, i, row);
}

static int list_row_height(const ListData *d) { return d->two_line ? 2 : 1; }

static void list_clamp(TuiWidget *w) {
    ListData *d = w->data;
    size_t count = list_count(d);
    if (count == 0) { d->selected = d->scroll = 0; return; }
    if (d->selected >= count) d->selected = count - 1;
    size_t visible = (size_t)(w->rect.h / list_row_height(d));
    if (visible == 0) visible = 1;
    if (d->selected < d->scroll) d->scroll = d->selected;
    if (d->selected >= d->scroll + visible) d->scroll = d->selected - visible + 1;
    if (count > visible && d->scroll > count - visible) d->scroll = count - visible;
    if (count <= visible) d->scroll = 0;
}

static void list_draw(TuiWidget *w, TuiBuffer *b, TuiCursor *cursor) {
    (void)cursor;
    ListData *d = w->data;
    size_t count = list_count(d);
    TuiColor bg = w->style.bg != TUI_COLOR_KEEP ? w->style.bg : tui_role(TUI_MANTLE);
    if (count == 0) {
        if (d->placeholder[0])
            tui_print_ellipsis(b, w->rect, w->rect.x + 1, w->rect.y, d->placeholder, w->rect.w - 2,
                               style_of(tui_role(TUI_OVERLAY1), TUI_COLOR_KEEP, TUI_ATTR_ITALIC));
        return;
    }
    list_clamp(w);
    int rh = list_row_height(d);
    for (size_t i = d->scroll; i < count; ++i) {
        int y = w->rect.y + (int)(i - d->scroll) * rh;
        if (y >= w->rect.y + w->rect.h) break;
        TuiListRow row;
        bool expandable, expanded;
        list_row(d, i, &row, &expandable, &expanded);
        bool selected = i == d->selected;
        TuiColor row_bg = selected ? (w->focused ? tui_role(TUI_SURFACE1) : tui_role(TUI_SURFACE0)) : bg;
        if (row.style.bg != TUI_COLOR_KEEP && !selected) row_bg = row.style.bg;
        TuiRect r = {w->rect.x, y, w->rect.w, rh};
        r = tui_rect_intersect(r, w->rect);
        tui_fill(b, r, style_of(tui_role(TUI_TEXT), row_bg, 0));
        if (selected && w->focused) tui_put(b, r, r.x, y, 0x258E, style_of(tui_role(TUI_MAUVE), row_bg, 0)); /* ▎ accent */
        int x = w->rect.x + 1 + row.indent * 2;
        if (d->is_tree) {
            const char *arrow = expandable ? (expanded ? "▾ " : "▸ ") : "  ";
            x = tui_print(b, r, x, y, arrow, style_of(tui_role(TUI_OVERLAY2), TUI_COLOR_KEEP, 0));
        }
        if (row.icon) {
            TuiColor ic = row.icon_color != TUI_COLOR_KEEP ? row.icon_color : tui_role(TUI_BLUE);
            x = tui_print(b, r, x, y, row.icon, style_of(ic, TUI_COLOR_KEEP, 0));
            x = tui_print(b, r, x, y, " ", style_of(TUI_COLOR_KEEP, TUI_COLOR_KEEP, 0));
        }
        int right_w = row.right ? tui_text_width(row.right) + 1 : 0;
        TuiColor fg = row.disabled ? tui_role(TUI_OVERLAY0) : (row.style.fg != TUI_COLOR_KEEP ? row.style.fg : tui_role(TUI_TEXT));
        uint16_t attr = row.style.attr | (selected && w->focused ? TUI_ATTR_BOLD : 0);
        tui_print_ellipsis(b, r, x, y, row.text ? row.text : "", w->rect.x + w->rect.w - right_w - x - 1,
                           style_of(fg, TUI_COLOR_KEEP, attr));
        if (row.right)
            tui_print(b, r, w->rect.x + w->rect.w - right_w, y, row.right, style_of(tui_role(TUI_OVERLAY1), TUI_COLOR_KEEP, 0));
        if (d->two_line && row.meta && rh > 1)
            tui_print_ellipsis(b, r, w->rect.x + 3 + row.indent * 2, y + 1, row.meta, w->rect.w - 4 - row.indent * 2,
                               style_of(tui_role(TUI_SUBTEXT0), TUI_COLOR_KEEP, 0));
    }
}

static void list_activate(ListData *d, size_t i) {
    if (d->is_tree) { if (d->tree.activate) d->tree.activate(d->tree.ctx, i); }
    else if (d->list.activate) d->list.activate(d->list.ctx, i);
}

/* Ctrl+PgUp/PgDn belongs to the enclosing tab bar, not to the content. */
static bool tab_switch_key(const TuiEvent *e) {
    return e->type == TUI_EV_KEY && (e->mods & TUI_MOD_CTRL) && (e->key == TUI_KEY_PAGE_UP || e->key == TUI_KEY_PAGE_DOWN);
}

static bool list_event(TuiWidget *w, const TuiEvent *e) {
    if (tab_switch_key(e)) return false;
    ListData *d = w->data;
    size_t count = list_count(d);
    size_t page = (size_t)(w->rect.h / list_row_height(d));
    if (page == 0) page = 1;
    if (e->type == TUI_EV_KEY) {
        if (count == 0) return false;
        switch (e->key) {
        case TUI_KEY_UP: if (d->selected > 0) --d->selected; break;
        case TUI_KEY_DOWN: if (d->selected + 1 < count) ++d->selected; break;
        case TUI_KEY_PAGE_UP: d->selected = d->selected > page ? d->selected - page : 0; break;
        case TUI_KEY_PAGE_DOWN: d->selected = d->selected + page < count ? d->selected + page : count - 1; break;
        case TUI_KEY_HOME: d->selected = 0; break;
        case TUI_KEY_END: d->selected = count - 1; break;
        case TUI_KEY_ENTER: list_activate(d, d->selected); return true;
        case TUI_KEY_RIGHT: case TUI_KEY_LEFT:
            if (!d->is_tree || !d->tree.toggle) return false;
            {
                TuiListRow row;
                bool expandable, expanded;
                list_row(d, d->selected, &row, &expandable, &expanded);
                if (expandable && ((e->key == TUI_KEY_RIGHT) != expanded)) d->tree.toggle(d->tree.ctx, d->selected);
            }
            return true;
        default: return false;
        }
        list_clamp(w);
        return true;
    }
    if (e->type == TUI_EV_MOUSE) {
        if (e->action == TUI_MOUSE_WHEEL_UP || e->action == TUI_MOUSE_WHEEL_DOWN) {
            if (count == 0) return true;
            if (e->action == TUI_MOUSE_WHEEL_UP) d->selected = d->selected > 3 ? d->selected - 3 : 0;
            else d->selected = d->selected + 3 < count ? d->selected + 3 : count - 1;
            list_clamp(w);
            return true;
        }
        if (e->action == TUI_MOUSE_PRESS && e->button == 0) {
            size_t index = d->scroll + (size_t)((e->y - w->rect.y) / list_row_height(d));
            if (index >= count) return true;
            bool again = index == d->selected;
            d->selected = index;
            if (d->is_tree && d->tree.toggle) {
                TuiListRow row;
                bool expandable, expanded;
                list_row(d, index, &row, &expandable, &expanded);
                int arrow_x = w->rect.x + 1 + row.indent * 2;
                if (expandable && e->x >= arrow_x && e->x < arrow_x + 2) { d->tree.toggle(d->tree.ctx, index); return true; }
            }
            if (again) list_activate(d, index);
            return true;
        }
    }
    return false;
}

static void list_measure(TuiWidget *w, int avail_w, int avail_h, int *mw, int *mh) {
    (void)avail_h;
    ListData *d = w->data;
    *mw = avail_w;
    *mh = (int)list_count(d) * list_row_height(d);
}

static const TuiWidgetClass LIST_CLASS = {.name = "list", .measure = list_measure, .draw = list_draw, .event = list_event};

TuiWidget *tui_list(const char *id, TuiListSource source, bool two_line) {
    TuiWidget *w = tui_widget_new(&LIST_CLASS, id, sizeof(ListData));
    if (!w) return NULL;
    ListData *d = w->data;
    d->list = source;
    d->two_line = two_line;
    w->focusable = true;
    return w;
}

TuiWidget *tui_tree(const char *id, TuiTreeSource source) {
    TuiWidget *w = tui_widget_new(&LIST_CLASS, id, sizeof(ListData));
    if (!w) return NULL;
    ListData *d = w->data;
    d->tree = source;
    d->is_tree = true;
    w->focusable = true;
    return w;
}

size_t tui_list_selected(const TuiWidget *w) { return w && w->cls == &LIST_CLASS ? ((ListData *)w->data)->selected : 0; }
size_t tui_list_scroll(const TuiWidget *w) { return w && w->cls == &LIST_CLASS ? ((ListData *)w->data)->scroll : 0; }

void tui_list_select(TuiWidget *w, size_t index) {
    if (!w || w->cls != &LIST_CLASS) return;
    ((ListData *)w->data)->selected = index;
    if (w->rect.h > 0) list_clamp(w);
}

void tui_list_set_placeholder(TuiWidget *w, const char *text) {
    if (w && w->cls == &LIST_CLASS)
        (void)snprintf(((ListData *)w->data)->placeholder, sizeof(((ListData *)w->data)->placeholder), "%s", text ? text : "");
}

/* ---------------------------------------------------------------- text view */

typedef struct {
    TuiTextSource source;
    size_t scroll;
    bool wrap;
    int hscroll;
} TextData;

static size_t text_visual_lines(TextData *d, size_t index, int width) {
    if (!d->wrap) return 1;
    size_t length = 0;
    TuiStyle style;
    char gutter[8] = "";
    const char *line = d->source.line(d->source.ctx, index, &length, &style, gutter);
    size_t n = line ? tui_wrap(line, length, width > 1 ? width : 1, NULL, 0) : 1;
    return n ? n : 1;
}

static void text_draw(TuiWidget *w, TuiBuffer *b, TuiCursor *cursor) {
    (void)cursor;
    TextData *d = w->data;
    size_t count = d->source.count ? d->source.count(d->source.ctx) : 0;
    if (count && d->scroll >= count) d->scroll = count - 1;
    int gutter_w = 2;
    int width = w->rect.w - gutter_w;
    if (width < 1) return;
    int y = w->rect.y;
    for (size_t i = d->scroll; i < count && y < w->rect.y + w->rect.h; ++i) {
        size_t length = 0;
        TuiStyle style = style_of(tui_role(TUI_TEXT), TUI_COLOR_KEEP, 0);
        char gutter[8] = "";
        const char *line = d->source.line(d->source.ctx, i, &length, &style, gutter);
        if (!line) line = "";
        TuiColor gfg = gutter[0] == '+' ? tui_role(TUI_GREEN) : gutter[0] == '-' ? tui_role(TUI_RED) : tui_role(TUI_OVERLAY0);
        if (d->wrap) {
            TuiLine lines[512];
            size_t n = tui_wrap(line, length, width, lines, 512);
            if (n > 512) n = 512;
            if (n == 0) { lines[0] = (TuiLine){0, 0, 0}; n = 1; }
            for (size_t k = 0; k < n && y < w->rect.y + w->rect.h; ++k, ++y) {
                TuiRect row = {w->rect.x, y, w->rect.w, 1};
                if (style.bg != TUI_COLOR_KEEP) tui_fill(b, row, style_of(TUI_COLOR_KEEP, style.bg, 0));
                if (k == 0 && gutter[0]) tui_print(b, row, w->rect.x, y, gutter, style_of(gfg, TUI_COLOR_KEEP, TUI_ATTR_BOLD));
                tui_printn(b, row, w->rect.x + gutter_w, y, line + lines[k].start, lines[k].length, style);
            }
        } else {
            TuiRect row = {w->rect.x, y, w->rect.w, 1};
            if (style.bg != TUI_COLOR_KEEP) tui_fill(b, row, style_of(TUI_COLOR_KEEP, style.bg, 0));
            if (gutter[0]) tui_print(b, row, w->rect.x, y, gutter, style_of(gfg, TUI_COLOR_KEEP, TUI_ATTR_BOLD));
            TuiRect clip = {w->rect.x + gutter_w, y, width, 1};
            tui_printn(b, clip, w->rect.x + gutter_w - d->hscroll, y, line, length, style);
            ++y;
        }
    }
}

static bool text_event(TuiWidget *w, const TuiEvent *e) {
    if (tab_switch_key(e)) return false;
    TextData *d = w->data;
    size_t count = d->source.count ? d->source.count(d->source.ctx) : 0;
    size_t page = w->rect.h > 2 ? (size_t)w->rect.h - 2 : 1;
    int delta = 0;
    if (e->type == TUI_EV_KEY) {
        switch (e->key) {
        case TUI_KEY_UP: delta = -1; break;
        case TUI_KEY_DOWN: delta = 1; break;
        case TUI_KEY_PAGE_UP: delta = -(int)page; break;
        case TUI_KEY_PAGE_DOWN: delta = (int)page; break;
        case TUI_KEY_HOME: d->scroll = 0; return true;
        case TUI_KEY_END: d->scroll = count > page ? count - page : 0; return true;
        case TUI_KEY_LEFT: if (d->wrap) return false; d->hscroll = d->hscroll > 4 ? d->hscroll - 4 : 0; return true;
        case TUI_KEY_RIGHT: if (d->wrap) return false; d->hscroll += 4; return true;
        default: return false;
        }
    } else if (e->type == TUI_EV_MOUSE) {
        if (e->action == TUI_MOUSE_WHEEL_UP) delta = -3;
        else if (e->action == TUI_MOUSE_WHEEL_DOWN) delta = 3;
        else if (e->action == TUI_MOUSE_WHEEL_LEFT) { d->hscroll = d->hscroll > 4 ? d->hscroll - 4 : 0; return true; }
        else if (e->action == TUI_MOUSE_WHEEL_RIGHT) { d->wrap = false; d->hscroll += 4; return true; }
        else return e->action == TUI_MOUSE_PRESS;
    } else {
        return false;
    }
    if (delta < 0) d->scroll = d->scroll > (size_t)-delta ? d->scroll - (size_t)-delta : 0;
    else d->scroll += (size_t)delta;
    if (count && d->scroll >= count) d->scroll = count - 1;
    (void)text_visual_lines;
    return true;
}

static const TuiWidgetClass TEXT_CLASS = {.name = "textview", .draw = text_draw, .event = text_event};

TuiWidget *tui_textview(const char *id, TuiTextSource source) {
    TuiWidget *w = tui_widget_new(&TEXT_CLASS, id, sizeof(TextData));
    if (!w) return NULL;
    TextData *d = w->data;
    d->source = source;
    d->wrap = true;
    w->focusable = true;
    return w;
}

void tui_textview_scroll_to(TuiWidget *w, size_t line) { if (w && w->cls == &TEXT_CLASS) ((TextData *)w->data)->scroll = line; }
size_t tui_textview_scroll(const TuiWidget *w) { return w && w->cls == &TEXT_CLASS ? ((TextData *)w->data)->scroll : 0; }
void tui_textview_set_wrap(TuiWidget *w, bool wrap) { if (w && w->cls == &TEXT_CLASS) ((TextData *)w->data)->wrap = wrap; }
void tui_textview_set_hscroll(TuiWidget *w, int columns) {
    if (w && w->cls == &TEXT_CLASS) ((TextData *)w->data)->hscroll = columns < 0 ? 0 : columns;
}

/* ---------------------------------------------------------------- input */

#define INPUT_MAX (64 * 1024)

typedef struct {
    char *text;
    size_t length, capacity, cursor;
    char placeholder[256];
    bool secret;
    TuiSubmitFn submit;
    void *submit_ctx;
} InputData;

static size_t utf8_prev(const char *s, size_t i) {
    if (i == 0) return 0;
    --i;
    while (i > 0 && ((unsigned char)s[i] & 0xC0) == 0x80) --i;
    return i;
}

static size_t utf8_next(const char *s, size_t len, size_t i) {
    if (i >= len) return len;
    ++i;
    while (i < len && ((unsigned char)s[i] & 0xC0) == 0x80) ++i;
    return i;
}

bool tui_input_insert(TuiWidget *w, const char *text) {
    if (!w || !text) return false;
    InputData *d = w->data;
    size_t n = strlen(text);
    if (d->length + n > INPUT_MAX) return false;
    if (d->length + n + 1 > d->capacity) {
        size_t cap = d->capacity ? d->capacity : 64;
        while (cap < d->length + n + 1) cap *= 2;
        char *next = realloc(d->text, cap);
        if (!next) return false;
        d->text = next;
        d->capacity = cap;
    }
    memmove(d->text + d->cursor + n, d->text + d->cursor, d->length - d->cursor);
    memcpy(d->text + d->cursor, text, n);
    d->length += n;
    d->cursor += n;
    d->text[d->length] = '\0';
    return true;
}

void tui_input_backspace(TuiWidget *w) {
    InputData *d = w->data;
    if (!d->cursor) return;
    size_t start = utf8_prev(d->text, d->cursor);
    memmove(d->text + start, d->text + d->cursor, d->length - d->cursor);
    d->length -= d->cursor - start;
    d->cursor = start;
    d->text[d->length] = '\0';
}

static void input_delete(InputData *d) {
    if (d->cursor >= d->length) return;
    size_t end = utf8_next(d->text, d->length, d->cursor);
    memmove(d->text + d->cursor, d->text + end, d->length - end);
    d->length -= end - d->cursor;
    d->text[d->length] = '\0';
}

void tui_input_clear(TuiWidget *w) {
    InputData *d = w->data;
    d->length = d->cursor = 0;
    if (d->text) d->text[0] = '\0';
}

void tui_input_set_text(TuiWidget *w, const char *text) {
    tui_input_clear(w);
    if (text) (void)tui_input_insert(w, text);
}

const char *tui_input_text(const TuiWidget *w) {
    const InputData *d = w->data;
    return d->text ? d->text : "";
}

size_t tui_input_cursor(const TuiWidget *w) { return ((const InputData *)w->data)->cursor; }

void tui_input_set_placeholder(TuiWidget *w, const char *text) {
    InputData *d = w->data;
    (void)snprintf(d->placeholder, sizeof(d->placeholder), "%s", text ? text : "");
}

void tui_input_on_submit(TuiWidget *w, TuiSubmitFn fn, void *ctx) {
    InputData *d = w->data;
    d->submit = fn;
    d->submit_ctx = ctx;
}

void tui_input_set_secret(TuiWidget *w, bool secret) { ((InputData *)w->data)->secret = secret; }

/* Display text: masked when secret, newlines shown as ⏎. */
static char *input_display(const InputData *d, size_t *cursor_display) {
    TuiOut out = {0};
    size_t i = 0;
    *cursor_display = 0;
    while (d->text && i < d->length) {
        if (i == d->cursor) *cursor_display = out.length;
        uint32_t cp;
        size_t n = tui_utf8_decode(d->text + i, d->length - i, &cp);
        if (d->secret) tui_out_str(&out, "•");
        else if (cp == '\n') tui_out_str(&out, "⏎ ");
        else tui_out_put(&out, d->text + i, n);
        i += n;
    }
    if (d->cursor >= d->length) *cursor_display = out.length;
    if (!out.data) return calloc(1, 1);
    return out.data;
}

static void input_measure(TuiWidget *w, int avail_w, int avail_h, int *mw, int *mh) {
    (void)avail_h;
    InputData *d = w->data;
    size_t cursor = 0;
    char *shown = input_display(d, &cursor);
    int width = avail_w - 4;
    if (width < 1) width = 1;
    size_t lines = shown && *shown ? tui_wrap(shown, strlen(shown), width, NULL, 0) : 1;
    free(shown);
    if (lines > 6) lines = 6;
    *mw = avail_w;
    *mh = (int)lines + 2;
}

static void input_draw(TuiWidget *w, TuiBuffer *b, TuiCursor *cursor) {
    InputData *d = w->data;
    TuiColor bg = w->style.bg != TUI_COLOR_KEEP ? w->style.bg : tui_role(TUI_SURFACE0);
    tui_fill(b, w->rect, style_of(tui_role(TUI_TEXT), bg, 0));
    /* accent strip on the left edge marks focus */
    for (int y = w->rect.y; y < w->rect.y + w->rect.h; ++y)
        tui_put(b, w->rect, w->rect.x, y, 0x258C, style_of(w->focused ? tui_role(TUI_MAUVE) : tui_role(TUI_SURFACE1), bg, 0));
    int text_x = w->rect.x + 2, width = w->rect.w - 4;
    int top = w->rect.y + (w->rect.h >= 3 ? 1 : 0);
    int rows = w->rect.h >= 3 ? w->rect.h - 2 : w->rect.h;
    if (width < 1 || rows < 1) return;
    if (d->length == 0) {
        tui_print_ellipsis(b, w->rect, text_x, top, d->placeholder, width, style_of(tui_role(TUI_OVERLAY1), bg, 0));
        if (w->focused) *cursor = (TuiCursor){text_x, top, true, true};
        return;
    }
    size_t cursor_byte = 0;
    char *shown = input_display(d, &cursor_byte);
    if (!shown) return;
    size_t len = strlen(shown);
    TuiLine lines[128];
    size_t n = tui_wrap(shown, len, width, lines, 128);
    if (n > 128) n = 128;
    /* the line holding the cursor */
    size_t cursor_line = 0;
    for (size_t i = 0; i < n; ++i)
        if (cursor_byte >= lines[i].start) cursor_line = i;
    size_t first = cursor_line + 1 > (size_t)rows ? cursor_line + 1 - (size_t)rows : 0;
    for (size_t i = first; i < n && (int)(i - first) < rows; ++i)
        tui_printn(b, w->rect, text_x, top + (int)(i - first), shown + lines[i].start, lines[i].length,
                   style_of(tui_role(TUI_TEXT), bg, 0));
    if (w->focused) {
        size_t start = lines[cursor_line].start;
        size_t upto = cursor_byte > start ? cursor_byte - start : 0;
        if (upto > lines[cursor_line].length) upto = lines[cursor_line].length;
        int cx = text_x + tui_text_width_n(shown + start, upto);
        if (cx >= text_x + width) cx = text_x + width - 1;
        *cursor = (TuiCursor){cx, top + (int)(cursor_line - first), true, true};
    }
    free(shown);
}

static bool input_event(TuiWidget *w, const TuiEvent *e) {
    InputData *d = w->data;
    if (e->type == TUI_EV_PASTE && e->text) {
        (void)tui_input_insert(w, e->text);
        return true;
    }
    if (e->type == TUI_EV_MOUSE) return e->action == TUI_MOUSE_PRESS;
    if (e->type != TUI_EV_KEY) return false;
    uint32_t k = e->key;
    if (k == TUI_KEY_ENTER && (e->mods & (TUI_MOD_ALT | TUI_MOD_SHIFT))) { (void)tui_input_insert(w, "\n"); return true; }
    if (k == TUI_KEY_ENTER) {
        if (d->submit) {
            char *copy = strdup(d->text ? d->text : "");
            if (copy) { d->submit(d->submit_ctx, copy); free(copy); }
            return true;
        }
        return false;
    }
    if (k == TUI_KEY_BACKSPACE) {
        if (e->mods & (TUI_MOD_CTRL | TUI_MOD_ALT)) goto delete_word;
        tui_input_backspace(w);
        return true;
    }
    if (k == TUI_KEY_DELETE) { input_delete(d); return true; }
    if (k == TUI_KEY_LEFT) { d->cursor = utf8_prev(d->text, d->cursor); return true; }
    if (k == TUI_KEY_RIGHT) { d->cursor = utf8_next(d->text, d->length, d->cursor); return true; }
    if (k == TUI_KEY_HOME || ((e->mods & TUI_MOD_CTRL) && k == 'a')) { d->cursor = 0; return true; }
    if (k == TUI_KEY_END || ((e->mods & TUI_MOD_CTRL) && k == 'e')) { d->cursor = d->length; return true; }
    if ((e->mods & TUI_MOD_CTRL) && k == 'u') {
        memmove(d->text, d->text + d->cursor, d->length - d->cursor);
        d->length -= d->cursor;
        d->cursor = 0;
        if (d->text) d->text[d->length] = '\0';
        return true;
    }
    if ((e->mods & TUI_MOD_CTRL) && k == 'k') { d->length = d->cursor; if (d->text) d->text[d->length] = '\0'; return true; }
    if ((e->mods & TUI_MOD_CTRL) && k == 'w') goto delete_word;
    if (k >= 0x20 && k < 0x110000 && !(e->mods & (TUI_MOD_CTRL | TUI_MOD_ALT))) {
        char utf8[5] = {0};
        (void)tui_utf8_encode(k, utf8);
        (void)tui_input_insert(w, utf8);
        return true;
    }
    return false;
delete_word:
    while (d->cursor > 0 && d->text[d->cursor - 1] == ' ') tui_input_backspace(w);
    while (d->cursor > 0 && d->text[d->cursor - 1] != ' ') tui_input_backspace(w);
    return true;
}

static void input_destroy(TuiWidget *w) { free(((InputData *)w->data)->text); }

static const TuiWidgetClass INPUT_CLASS = {.name = "input", .measure = input_measure, .draw = input_draw,
                                           .event = input_event, .destroy = input_destroy};

TuiWidget *tui_input(const char *id, const char *placeholder) {
    TuiWidget *w = tui_widget_new(&INPUT_CLASS, id, sizeof(InputData));
    if (!w) return NULL;
    tui_input_set_placeholder(w, placeholder);
    w->focusable = true;
    w->fixed = AUTO_SIZE;
    return w;
}

/* ---------------------------------------------------------------- tiles */

#define ANIM_NS 140000000ull

typedef struct {
    uint64_t key;
    size_t body_length;
    int width;
    int lines;          /* wrapped body lines (cache) */
    bool expanded;      /* last target */
    uint64_t anim_start;
    int anim_from;
} TileState;

typedef struct {
    TuiTileSource source;
    size_t scroll;          /* first visual line */
    bool follow;
    bool animate;
    char placeholder[200];
    TileState *states;
    size_t state_count, state_capacity;
    uint64_t now;
    size_t total_lines;
    size_t *offsets;        /* visual line where each tile starts */
    size_t offsets_capacity;
} TilesData;

static TileState *tile_state(TilesData *d, size_t index, uint64_t key) {
    if (index < d->state_count && d->states[index].key == key) return &d->states[index];
    /* tiles are appended in order: rebuild the slot at `index` */
    if (index >= d->state_capacity) {
        size_t cap = d->state_capacity ? d->state_capacity * 2 : 64;
        while (cap <= index) cap *= 2;
        TileState *next = realloc(d->states, cap * sizeof(*next));
        if (!next) return NULL;
        d->states = next;
        d->state_capacity = cap;
    }
    /* a tile may have moved (eviction): search nearby */
    for (size_t i = 0; i < d->state_count; ++i) {
        if (d->states[i].key == key) {
            TileState found = d->states[i];
            if (index >= d->state_count) d->state_count = index + 1;
            d->states[index] = found;
            return &d->states[index];
        }
    }
    if (index >= d->state_count) d->state_count = index + 1;
    d->states[index] = (TileState){.key = key, .lines = -1, .width = -1};
    return &d->states[index];
}

/* Visible rows of a tile body (animated); also the header row and spacing. */
static int tile_rows(TilesData *d, size_t index, const TuiTileView *v, int width, int *body_rows) {
    TileState *s = tile_state(d, index, v->key);
    int body_width = width - 4 - v->depth * 2;
    if (body_width < 4) body_width = 4;
    if (s && s->width < 0) s->expanded = v->expanded;   /* a new tile appears as it is, not animated */
    if (s && (s->lines < 0 || s->width != body_width || s->body_length != v->body_length)) {
        s->lines = v->body && v->body_length ? (int)tui_wrap(v->body, v->body_length, body_width, NULL, 0) : 0;
        s->width = body_width;
        s->body_length = v->body_length;
    }
    int full = s ? s->lines : 0;
    int target = v->expanded ? full : 0;
    int shown = target;
    if (s) {
        if (s->expanded != v->expanded) {
            /* start an animation from what is currently shown */
            int current = s->expanded ? full : 0;
            if (s->anim_start && d->now - s->anim_start < ANIM_NS) {
                double t = (double)(d->now - s->anim_start) / ANIM_NS;
                int from = s->anim_from, to = s->expanded ? full : 0;
                current = from + (int)((to - from) * t);
            }
            s->anim_from = current;
            s->anim_start = d->animate ? d->now : 0;
            s->expanded = v->expanded;
        }
        if (s->anim_start && d->now - s->anim_start < ANIM_NS) {
            double t = (double)(d->now - s->anim_start) / ANIM_NS;
            t = 1 - (1 - t) * (1 - t);   /* ease-out */
            shown = s->anim_from + (int)((target - s->anim_from) * t);
        } else {
            s->anim_start = 0;
        }
    }
    if (shown > 0 && shown > 4000) shown = 4000;
    *body_rows = shown;
    /* header + body; an expanded tile is followed by a spacing row; a user
     * message is a padded rectangle (pad, header, body, pad) plus spacing */
    if (v->user) return 1 + shown + 3;
    return 1 + shown + (shown > 0 ? 1 : 0);
}

static void tiles_compute(TuiWidget *w) {
    TilesData *d = w->data;
    size_t count = d->source.count ? d->source.count(d->source.ctx) : 0;
    if (count + 1 > d->offsets_capacity) {
        size_t cap = count + 64;
        size_t *next = realloc(d->offsets, cap * sizeof(*next));
        if (!next) return;
        d->offsets = next;
        d->offsets_capacity = cap;
    }
    size_t line = 0;
    for (size_t i = 0; i < count; ++i) {
        TuiTileView v;
        memset(&v, 0, sizeof(v));
        d->source.tile(d->source.ctx, i, &v);
        if (v.user) v.expanded = true;   /* a user message is always shown */
        int body_rows = 0;
        d->offsets[i] = line;
        line += (size_t)tile_rows(d, i, &v, w->rect.w, &body_rows);
    }
    d->offsets[count] = line;
    d->total_lines = line;
    if (d->state_count > count) d->state_count = count;
    size_t visible = (size_t)(w->rect.h > 0 ? w->rect.h : 1);
    size_t max_scroll = line > visible ? line - visible : 0;
    if (d->follow || d->scroll > max_scroll) d->scroll = max_scroll;
}

static void tiles_draw(TuiWidget *w, TuiBuffer *b, TuiCursor *cursor) {
    (void)cursor;
    TilesData *d = w->data;
    d->now = tui_now_ns();
    tiles_compute(w);
    size_t count = d->source.count ? d->source.count(d->source.ctx) : 0;
    TuiColor base = w->style.bg != TUI_COLOR_KEEP ? w->style.bg : tui_role(TUI_BASE);
    if (count == 0) {
        if (d->placeholder[0]) {
            TuiLine lines[8];
            size_t n = tui_wrap(d->placeholder, strlen(d->placeholder), w->rect.w - 4, lines, 8);
            for (size_t i = 0; i < n && i < 8; ++i)
                tui_printn(b, w->rect, w->rect.x + 2, w->rect.y + 1 + (int)i, d->placeholder + lines[i].start,
                           lines[i].length, style_of(tui_role(TUI_OVERLAY1), base, 0));
        }
        return;
    }
    /* first tile intersecting the viewport (binary search) */
    size_t lo = 0, hi = count;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (d->offsets[mid + 1] <= d->scroll) lo = mid + 1;
        else hi = mid;
    }
    int bottom = w->rect.y + w->rect.h;
    for (size_t i = lo; i < count; ++i) {
        long top_line = (long)d->offsets[i] - (long)d->scroll;
        int y = w->rect.y + (int)top_line;
        if (y >= bottom) break;
        TuiTileView v;
        memset(&v, 0, sizeof(v));
        d->source.tile(d->source.ctx, i, &v);
        if (v.user) v.expanded = true;   /* a user message is always shown */
        int body_rows = 0;
        int rows = tile_rows(d, i, &v, w->rect.w, &body_rows);
        int indent = v.depth * 2;
        TuiColor tile_bg = v.user ? tui_role(TUI_SURFACE0) : (v.header.bg != TUI_COLOR_KEEP ? v.header.bg : base);
        TuiColor body_bg = v.user ? tile_bg : (v.body_style.bg != TUI_COLOR_KEEP ? v.body_style.bg : tui_role(TUI_MANTLE));
        int block_x = w->rect.x + 1 + indent;
        int block_w = w->rect.w - 2 - indent;
        if (block_w < 4) block_w = w->rect.w;
        /* user message: a separate rectangle (background accent, no outline) */
        int header_y = y + (v.user ? 1 : 0);
        if (v.user) {
            int block_h = rows - 1;
            TuiRect block = {block_x, y, block_w, block_h};
            tui_fill(b, tui_rect_intersect(block, w->rect), style_of(tui_role(TUI_TEXT), tile_bg, 0));
            for (int k = 0; k < block_h; ++k)
                tui_put(b, w->rect, block_x, y + k, 0x258C, style_of(tui_role(TUI_LAVENDER), tile_bg, 0));
        } else {
            TuiColor hbg = v.selected ? tui_role(TUI_SURFACE0) : tile_bg;
            tui_fill(b, tui_rect_intersect((TuiRect){block_x, header_y, block_w, 1}, w->rect), style_of(TUI_COLOR_KEEP, hbg, 0));
            if (v.selected)
                tui_put(b, w->rect, block_x, header_y, 0x258E, style_of(tui_role(TUI_MAUVE), hbg, 0));
        }
        /* header */
        int x = block_x + 2;
        TuiColor header_bg = v.user ? tile_bg : (v.selected ? tui_role(TUI_SURFACE0) : tile_bg);
        TuiStyle hs = v.header;
        if (hs.fg == TUI_COLOR_KEEP) hs.fg = tui_role(TUI_TEXT);
        hs.bg = header_bg;
        if (v.streaming) {
            x = tui_print(b, w->rect, x, header_y, tui_spinner_frame(d->now), style_of(tui_role(TUI_MAUVE), header_bg, 0));
            x = tui_print(b, w->rect, x, header_y, " ", hs);
        }
        if (v.icon && *v.icon) {
            TuiColor ic = v.icon_color && v.icon_color != TUI_COLOR_KEEP ? v.icon_color : hs.fg;
            x = tui_print(b, w->rect, x, header_y, v.icon, style_of(ic, header_bg, 0));
            x = tui_print(b, w->rect, x, header_y, " ", hs);
        }
        int right = block_x + block_w - 1;
        if (v.meta && *v.meta) {
            int mw = tui_text_width(v.meta);
            if (right - mw - 2 > x + 8) {
                right -= mw + 1;
                tui_print(b, w->rect, right + 1, header_y, v.meta, style_of(tui_role(TUI_OVERLAY1), header_bg, 0));
                --right;
            }
        }
        tui_print_ellipsis(b, w->rect, x, header_y, v.title ? v.title : "", right - x, hs);
        /* body */
        if (body_rows > 0 && v.body) {
            int body_x = block_x + 2;
            int body_w = block_w - 4;
            if (body_w < 1) body_w = 1;
            if (!v.user)
                tui_fill(b, tui_rect_intersect((TuiRect){block_x, header_y + 1, block_w, body_rows}, w->rect),
                         style_of(TUI_COLOR_KEEP, body_bg, 0));
            /* wrap only what is visible */
            int first_visible = w->rect.y - (header_y + 1);
            if (first_visible < 0) first_visible = 0;
            size_t need = (size_t)body_rows;
            TuiLine stack_lines[256];
            TuiLine *lines = need <= 256 ? stack_lines : malloc(need * sizeof(*lines));
            if (lines) {
                size_t n = tui_wrap(v.body, v.body_length, body_w, lines, need);
                if (n > need) n = need;
                TuiStyle bs = v.body_style;
                if (bs.fg == TUI_COLOR_KEEP) bs.fg = tui_role(TUI_SUBTEXT1);
                bs.bg = body_bg;
                for (size_t k = (size_t)first_visible; k < n; ++k) {
                    int ly = header_y + 1 + (int)k;
                    if (ly >= bottom) break;
                    tui_printn(b, w->rect, body_x, ly, v.body + lines[k].start, lines[k].length, bs);
                }
                if (lines != stack_lines) free(lines);
            }
        }
    }
}

static uint64_t tiles_animate(TuiWidget *w, uint64_t now) {
    TilesData *d = w->data;
    uint64_t next = 0;
    for (size_t i = 0; i < d->state_count; ++i)
        if (d->states[i].anim_start && now - d->states[i].anim_start < ANIM_NS) next = now + 16000000ull;
    size_t count = d->source.count ? d->source.count(d->source.ctx) : 0;
    for (size_t i = 0; i < count; ++i) {
        TuiTileView v;
        memset(&v, 0, sizeof(v));
        d->source.tile(d->source.ctx, i, &v);
        if (v.user) v.expanded = true;   /* a user message is always shown */
        if (v.streaming) {
            uint64_t spin = (now / 80000000ull + 1) * 80000000ull;
            if (!next || spin < next) next = spin;
            break;
        }
    }
    return next;
}

size_t tui_tiles_index_at(TuiWidget *w, int y) {
    TilesData *d = w->data;
    size_t count = d->source.count ? d->source.count(d->source.ctx) : 0;
    size_t line = d->scroll + (size_t)(y - w->rect.y);
    for (size_t i = 0; i < count; ++i)
        if (line >= d->offsets[i] && line < d->offsets[i + 1]) return i;
    return (size_t)-1;
}

void tui_tiles_scroll_by(TuiWidget *w, int lines) {
    TilesData *d = w->data;
    size_t visible = (size_t)(w->rect.h > 0 ? w->rect.h : 1);
    size_t max_scroll = d->total_lines > visible ? d->total_lines - visible : 0;
    if (lines < 0) d->scroll = d->scroll > (size_t)-lines ? d->scroll - (size_t)-lines : 0;
    else d->scroll += (size_t)lines;
    if (d->scroll >= max_scroll) { d->scroll = max_scroll; d->follow = true; }
    else d->follow = false;
}

void tui_tiles_reveal(TuiWidget *w, size_t index) {
    TilesData *d = w->data;
    if (!d->offsets || index + 1 >= d->offsets_capacity) return;
    size_t count = d->source.count ? d->source.count(d->source.ctx) : 0;
    if (index >= count) return;
    size_t top = d->offsets[index], end = d->offsets[index + 1];
    size_t visible = (size_t)(w->rect.h > 0 ? w->rect.h : 1);
    if (top < d->scroll) d->scroll = top;
    else if (end > d->scroll + visible) d->scroll = end > visible ? end - visible : 0;
    if (d->scroll > top) d->scroll = top;
    d->follow = index + 1 >= count;
}

static bool tiles_event(TuiWidget *w, const TuiEvent *e) {
    if (tab_switch_key(e)) return false;
    TilesData *d = w->data;
    size_t count = d->source.count ? d->source.count(d->source.ctx) : 0;
    if (e->type == TUI_EV_MOUSE) {
        if (e->action == TUI_MOUSE_WHEEL_UP) { tui_tiles_scroll_by(w, -3); return true; }
        if (e->action == TUI_MOUSE_WHEEL_DOWN) { tui_tiles_scroll_by(w, 3); return true; }
        if (e->action == TUI_MOUSE_PRESS && e->button == 0) {
            size_t index = tui_tiles_index_at(w, e->y);
            if (index < count) {
                bool header = (size_t)(e->y - w->rect.y) + d->scroll <= d->offsets[index] + 1;
                if (d->source.select) d->source.select(d->source.ctx, index);
                if (header && d->source.toggle) d->source.toggle(d->source.ctx, index);
            }
            return true;
        }
        return false;
    }
    if (e->type != TUI_EV_KEY) return false;
    size_t page = w->rect.h > 2 ? (size_t)w->rect.h - 2 : 1;
    switch (e->key) {
    case TUI_KEY_PAGE_UP: tui_tiles_scroll_by(w, -(int)page); return true;
    case TUI_KEY_PAGE_DOWN: tui_tiles_scroll_by(w, (int)page); return true;
    case TUI_KEY_HOME: d->scroll = 0; d->follow = false; return true;
    case TUI_KEY_END: d->follow = true; return true;
    default: return false;
    }
}

static void tiles_destroy(TuiWidget *w) {
    TilesData *d = w->data;
    free(d->states);
    free(d->offsets);
}

static const TuiWidgetClass TILES_CLASS = {.name = "tiles", .draw = tiles_draw, .event = tiles_event,
                                           .destroy = tiles_destroy, .animate = tiles_animate};

TuiWidget *tui_tiles(const char *id, TuiTileSource source) {
    TuiWidget *w = tui_widget_new(&TILES_CLASS, id, sizeof(TilesData));
    if (!w) return NULL;
    TilesData *d = w->data;
    d->source = source;
    d->follow = true;
    d->animate = true;
    w->focusable = true;
    return w;
}

void tui_tiles_follow(TuiWidget *w, bool follow) { if (w && w->cls == &TILES_CLASS) ((TilesData *)w->data)->follow = follow; }
bool tui_tiles_following(const TuiWidget *w) { return w && w->cls == &TILES_CLASS && ((TilesData *)w->data)->follow; }
void tui_tiles_set_animation(TuiWidget *w, bool enabled) { if (w && w->cls == &TILES_CLASS) ((TilesData *)w->data)->animate = enabled; }
void tui_tiles_set_placeholder(TuiWidget *w, const char *text) {
    if (w && w->cls == &TILES_CLASS)
        (void)snprintf(((TilesData *)w->data)->placeholder, sizeof(((TilesData *)w->data)->placeholder), "%s", text ? text : "");
}

/* ---------------------------------------------------------------- tabs */

typedef struct {
    TuiTabSource source;
    size_t active;
    int bar_x[64], bar_w[64], close_x[64];
    size_t bar_index[64], bar_count;
} TabsData;

static void tabs_layout(TuiWidget *w) {
    for (size_t i = 0; i < w->child_count; ++i)
        w->children[i]->rect = (TuiRect){w->rect.x, w->rect.y + 1, w->rect.w, w->rect.h > 1 ? w->rect.h - 1 : 0};
}

static void tabs_draw(TuiWidget *w, TuiBuffer *b, TuiCursor *cursor) {
    (void)cursor;
    TabsData *d = w->data;
    size_t count = d->source.count ? d->source.count(d->source.ctx) : 0;
    TuiRect bar = {w->rect.x, w->rect.y, w->rect.w, 1};
    tui_fill(b, bar, style_of(tui_role(TUI_SUBTEXT0), tui_role(TUI_CRUST), 0));
    d->bar_count = 0;
    if (count == 0) return;
    if (d->active >= count) d->active = count - 1;
    /* widths; scroll the strip so the active tab is visible */
    int widths[64];
    size_t n = count < 64 ? count : 64;
    for (size_t i = 0; i < n; ++i) {
        const char *title = "";
        bool pinned = false, modified = false;
        d->source.tab(d->source.ctx, i, &title, &pinned, &modified);
        int tw = tui_text_width(title);
        if (tw > 24) tw = 24;
        widths[i] = tw + 4 + (pinned ? 2 : 0) + (modified ? 2 : 0);
    }
    size_t first = 0;
    for (;;) {
        int x = 0;
        for (size_t i = first; i <= d->active && i < n; ++i) x += widths[i];
        if (x <= w->rect.w || first >= d->active) break;
        ++first;
    }
    int x = w->rect.x;
    for (size_t i = first; i < n && x < w->rect.x + w->rect.w; ++i) {
        const char *title = "";
        bool pinned = false, modified = false;
        d->source.tab(d->source.ctx, i, &title, &pinned, &modified);
        bool active = i == d->active;
        TuiColor bg = active ? tui_role(TUI_BASE) : tui_role(TUI_MANTLE);
        TuiColor fg = active ? tui_role(TUI_TEXT) : tui_role(TUI_OVERLAY2);
        TuiRect r = tui_rect_intersect((TuiRect){x, w->rect.y, widths[i], 1}, bar);
        tui_fill(b, r, style_of(fg, bg, 0));
        if (active) tui_put(b, r, x, w->rect.y, 0x258E, style_of(tui_role(TUI_MAUVE), bg, 0));
        int tx = x + 1;
        if (pinned) tx = tui_print(b, r, tx, w->rect.y, "⊙ ", style_of(tui_role(TUI_PEACH), bg, 0));
        tx = tui_print_ellipsis(b, r, tx, w->rect.y, title, 24, style_of(fg, bg, active ? TUI_ATTR_BOLD : 0));
        if (modified) tx = tui_print(b, r, tx + 1, w->rect.y, "●", style_of(tui_role(TUI_YELLOW), bg, 0));
        int cx = x + widths[i] - 2;
        tui_print(b, r, cx, w->rect.y, "×", style_of(tui_role(TUI_OVERLAY1), bg, 0));
        if (d->bar_count < 64) {
            d->bar_x[d->bar_count] = x;
            d->bar_w[d->bar_count] = widths[i];
            d->close_x[d->bar_count] = cx;
            d->bar_index[d->bar_count] = i;
            ++d->bar_count;
        }
        x += widths[i];
    }
}

static bool tabs_event(TuiWidget *w, const TuiEvent *e) {
    TabsData *d = w->data;
    size_t count = d->source.count ? d->source.count(d->source.ctx) : 0;
    if (e->type == TUI_EV_MOUSE && e->action == TUI_MOUSE_PRESS && e->y == w->rect.y) {
        for (size_t i = 0; i < d->bar_count; ++i) {
            if (e->x < d->bar_x[i] || e->x >= d->bar_x[i] + d->bar_w[i]) continue;
            size_t index = d->bar_index[i];
            if ((e->x == d->close_x[i] || e->button == 1) && d->source.close) d->source.close(d->source.ctx, index);
            else {
                d->active = index;
                if (d->source.activate) d->source.activate(d->source.ctx, index);
            }
            return true;
        }
        return true;
    }
    if (e->type == TUI_EV_KEY && (e->mods & TUI_MOD_CTRL) && count > 0) {
        if (e->key == TUI_KEY_PAGE_UP || e->key == TUI_KEY_PAGE_DOWN) {
            d->active = e->key == TUI_KEY_PAGE_UP ? (d->active + count - 1) % count : (d->active + 1) % count;
            if (d->source.activate) d->source.activate(d->source.ctx, d->active);
            return true;
        }
    }
    return false;
}

static const TuiWidgetClass TABS_CLASS = {.name = "tabs", .layout = tabs_layout, .draw = tabs_draw, .event = tabs_event};

TuiWidget *tui_tabs(const char *id, TuiTabSource source, TuiWidget *content) {
    TuiWidget *w = tui_widget_new(&TABS_CLASS, id, sizeof(TabsData));
    if (!w) return NULL;
    ((TabsData *)w->data)->source = source;
    if (content) (void)tui_widget_add(w, content);
    return w;
}

void tui_tabs_set_active(TuiWidget *w, size_t index) { if (w && w->cls == &TABS_CLASS) ((TabsData *)w->data)->active = index; }
size_t tui_tabs_active(const TuiWidget *w) { return w && w->cls == &TABS_CLASS ? ((TabsData *)w->data)->active : 0; }

/* ---------------------------------------------------------------- modal */

typedef struct { int percent, max_cols; } ModalData;

static void modal_layout(TuiWidget *w) {
    ModalData *d = w->data;
    TuiRect area = w->parent ? w->parent->rect : w->rect;
    int width = area.w * d->percent / 100;
    if (d->max_cols > 0 && width > d->max_cols) width = d->max_cols;
    if (width < 20) width = area.w < 20 ? area.w : 20;
    int height = area.h - 2;
    if (w->child_count) {
        int cw = 0, ch = 0;
        TuiWidget *c = w->children[0];
        if (c->cls && c->cls->measure) c->cls->measure(c, width - 4, area.h, &cw, &ch);
        if (ch > 0 && ch + 2 < height) height = ch + 2;
    }
    if (height < 3) height = area.h < 3 ? area.h : 3;
    w->rect = (TuiRect){area.x + (area.w - width) / 2, area.y + (area.h - height) / 3, width, height};
    if (w->child_count) w->children[0]->rect = (TuiRect){w->rect.x + 2, w->rect.y + 1, w->rect.w - 4, w->rect.h - 2};
}

static void modal_draw(TuiWidget *w, TuiBuffer *b, TuiCursor *cursor) {
    (void)cursor;
    /* the modal stands out by its background; a darker strip below and to the
     * right suggests elevation without drawing an outline */
    TuiRect shadow = {w->rect.x + 1, w->rect.y + w->rect.h, w->rect.w, 1};
    tui_fill(b, shadow, style_of(TUI_COLOR_KEEP, tui_role(TUI_CRUST), 0));
    tui_fill(b, w->rect, style_of(tui_role(TUI_TEXT), tui_role(TUI_SURFACE0), 0));
}

static const TuiWidgetClass MODAL_CLASS = {.name = "modal", .layout = modal_layout, .draw = modal_draw};

TuiWidget *tui_modal(const char *id, TuiWidget *content, int percent, int max_cols) {
    TuiWidget *w = tui_widget_new(&MODAL_CLASS, id, sizeof(ModalData));
    if (!w) return NULL;
    ModalData *d = w->data;
    d->percent = percent > 0 ? percent : 60;
    d->max_cols = max_cols;
    if (content) (void)tui_widget_add(w, content);
    return w;
}
