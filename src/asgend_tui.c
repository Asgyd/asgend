/* ASGEND CLI view on top of libtui (spec §14, §15.1).
 *
 * The model (AsgendTui) keeps the public fields the CLI reads; this file
 * draws it with libtui: an opencode-like layout without borders, areas
 * separated by Catppuccin Mocha background accents:
 *
 *   left    files of the task with extension icons          (hidden < 68 cols)
 *   center  chat tiles, the user message as a rectangle, composer
 *   right   tab panel: pinned "Goals · MCP" + file tabs (code, diff,
 *           markdown viewers), pin, close, search          (hidden < 100 cols)
 *   overlays: welcome column (1/3 width), /session modal with search,
 *           question overlay.
 *
 * Rendering is asynchronous: mutators change the model under the app lock
 * and invalidate; the libtui render thread diffs and presents. Input is
 * read by libtui into a queue; asgend_tui_poll_key() translates events into
 * the key codes the CLI dispatches, asgend_tui_wait() blocks on the queue.
 * The previous ANSI renderer is in legacy/src/asgend_tui_ansi.c. */
#define _GNU_SOURCE
#include "asgend_tui.h"
#include "libtui.h"

#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#define TUI_MIN_WIDTH 36
#define TUI_MIN_HEIGHT 8
#define TUI_BODY_MAX (ASGEND_TUI_TEXT_MAX * 8U)
#define TUI_MAX_TILES 512
#define TUI_TABS_MAX 8
#define TUI_SEARCH_MAX 96

#define ROLE(name) tui_role(TUI_##name)

/* ---------------------------------------------------------------- view state */

typedef struct {
    char path[ASGEND_TUI_PATH_MAX];
    char *content;
    size_t length;
    int64_t file_size, chunk_offset, next_offset;
    bool eof, no_wrap, pinned, scroll_to_end;
    size_t line_offset, hoffset;
} PreviewTab;

typedef struct View {
    AsgendTui *tui;
    TuiBackend *backend;
    TuiApp *app;
    TuiWidget *root, *left, *center, *head, *tiles, *composer, *right;
    /* visible tiles: normal mode hides the orchestrator group */
    size_t *map;
    size_t map_count, map_capacity;
    char scratch_meta[48];
    /* bytes of a multi-byte key or a paste, delivered one per poll */
    unsigned char *pending;
    size_t pending_length, pending_pos, pending_capacity;
    TuiEvent held;
    bool has_held;
    bool quit_requested;
    /* right panel tabs; index 0 is the pinned plan tab */
    PreviewTab tabs[TUI_TABS_MAX];
    size_t tab_count;
    size_t active_tab;
    int tab_x[TUI_TABS_MAX + 1], tab_w[TUI_TABS_MAX + 1], tab_close_x[TUI_TABS_MAX + 1];
    size_t tab_bar_count;
    int preview_columns, preview_rows;
    /* preview search (Ctrl+F) */
    bool search_active;
    char search[TUI_SEARCH_MAX];
    /* geometry of overlays (for the mouse) */
    TuiRect welcome_list, session_list, question_list;
    int plan_goal_row, plan_todo_row;   /* first row of each section, -1 if none */
    size_t plan_goal_first, plan_todo_first;
} View;

static View *view_of(const AsgendTui *tui) { return tui ? (View *)tui->view : NULL; }

static void lock(AsgendTui *tui) {
    View *v = view_of(tui);
    if (v && v->app) tui_app_lock(v->app);
}

static void unlock(AsgendTui *tui) {
    View *v = view_of(tui);
    if (v && v->app) tui_app_unlock(v->app);
}

static void text_copy(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0) return;
    (void)snprintf(dst, cap, "%s", src ? src : "");
}

/* Fields the CLI writes without the lock are read with a bound. */
#define FIELD(f) (int)strnlen((f), sizeof(f)), (f)

static TuiStyle sty(TuiColor fg, TuiColor bg, uint16_t attr) { return (TuiStyle){fg, bg, attr}; }

/* ---------------------------------------------------------------- model helpers */

static int tile_find(const AsgendTui *tui, const char *key) {
    for (size_t i = 0; i < tui->tile_count; ++i)
        if (strcmp(tui->tiles[i].key, key) == 0) return (int)i;
    return -1;
}

static bool tile_is_orchestrator(const AsgendTuiTile *tile) {
    return strncmp(tile->key, "orchestrator:", 13) == 0 || strncmp(tile->title, "Оркестратор", strlen("Оркестратор")) == 0;
}

static bool tile_is_user(const AsgendTuiTile *tile) {
    return strncmp(tile->key, "user:", 5) == 0 || strcmp(tile->title, "Вы") == 0;
}

static void rebuild_map(View *v) {
    AsgendTui *tui = v->tui;
    if (tui->tile_count > v->map_capacity) {
        size_t cap = v->map_capacity ? v->map_capacity : 64;
        while (cap < tui->tile_count) cap *= 2;
        size_t *next = realloc(v->map, cap * sizeof(*next));
        if (!next) return;
        v->map = next;
        v->map_capacity = cap;
    }
    v->map_count = 0;
    for (size_t i = 0; i < tui->tile_count; ++i)
        if (tui->debug_mode || !tile_is_orchestrator(&tui->tiles[i])) v->map[v->map_count++] = i;
}

static size_t map_index_of(const View *v, size_t tile) {
    for (size_t i = 0; i < v->map_count; ++i)
        if (v->map[i] == tile) return i;
    return SIZE_MAX;
}

static bool tui_task_is_active(const AsgendTuiTaskItem *task) {
    if (!task) return false;
    return strcmp(task->status, "в очереди") == 0 || strcmp(task->status, "выполняется") == 0 ||
           strcmp(task->status, "ожидает ответа") == 0 || strcmp(task->status, "queued") == 0 ||
           strcmp(task->status, "running") == 0 || strcmp(task->status, "waiting_input") == 0;
}

static bool tui_text_contains(const char *text, const char *query) {
    if (!query || !*query) return true;
    if (!text) return false;
    size_t qlen = strlen(query);
    for (const char *p = text; *p; ++p) {
        size_t i = 0;
        while (i < qlen && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)query[i])) ++i;
        if (i == qlen) return true;
    }
    return false;
}

static void tui_rebuild_task_filters(AsgendTui *tui) {
    tui->welcome_filtered_count = 0;
    tui->session_filtered_count = 0;
    for (size_t i = 0; i < tui->task_count && i < ASGEND_TUI_ITEMS_MAX; ++i) {
        const AsgendTuiTaskItem *task = &tui->tasks[i];
        if (tui_task_is_active(task)) tui->welcome_filtered_indices[tui->welcome_filtered_count++] = i;
        if (tui_text_contains(task->title, tui->session_query) || tui_text_contains(task->id, tui->session_query) ||
            tui_text_contains(task->status, tui->session_query) || tui_text_contains(task->created_at, tui->session_query))
            tui->session_filtered_indices[tui->session_filtered_count++] = i;
    }
    if (tui->selected_task >= tui->welcome_filtered_count)
        tui->selected_task = tui->welcome_filtered_count ? tui->welcome_filtered_count - 1 : 0;
    if (tui->session_selected >= tui->session_filtered_count)
        tui->session_selected = tui->session_filtered_count ? tui->session_filtered_count - 1 : 0;
    if (tui->session_scroll_offset > tui->session_selected) tui->session_scroll_offset = tui->session_selected;
}

/* Visual lines of a preview body at `columns` (wrapped or not). */
static size_t preview_visual_lines(const char *body, size_t length, int columns, bool no_wrap) {
    if (!body || !length) return 0;
    if (columns < 8) columns = 8;
    if (no_wrap) {
        size_t lines = 0;
        for (size_t i = 0; i < length; ++i) if (body[i] == '\n') ++lines;
        if (body[length - 1] != '\n') ++lines;
        return lines;
    }
    size_t lines = tui_wrap(body, length, columns, NULL, 0);
    /* a trailing newline does not open a visible line */
    if (lines > 0 && body[length - 1] == '\n') --lines;
    return lines;
}

static void preview_geometry(const AsgendTui *tui, int *columns, size_t *visible) {
    const View *v = view_of(tui);
    if (v && v->preview_columns > 0) {
        *columns = v->preview_columns;
        *visible = v->preview_rows > 0 ? (size_t)v->preview_rows : 1;
        return;
    }
    *columns = tui->right_width > 2 ? tui->right_width - 2 : 8;
    *visible = tui->content_rows > 2 ? (size_t)(tui->content_rows - 2) : 1;
}

/* ---------------------------------------------------------------- icons */

/* Extension icons of the file panel (standard Unicode, no icon font needed). */
static const char *tui_file_icon(const char *path, bool directory) {
    if (directory) return "▸";
    const char *dot = path ? strrchr(path, '.') : NULL;
    if (!dot) return "◇";
    if (!strcasecmp(dot, ".c") || !strcasecmp(dot, ".h") || !strcasecmp(dot, ".cpp") ||
        !strcasecmp(dot, ".hpp") || !strcasecmp(dot, ".rs") || !strcasecmp(dot, ".go")) return "⌘";
    if (!strcasecmp(dot, ".py") || !strcasecmp(dot, ".js") || !strcasecmp(dot, ".ts") ||
        !strcasecmp(dot, ".jsx") || !strcasecmp(dot, ".tsx") || !strcasecmp(dot, ".java")) return "λ";
    if (!strcasecmp(dot, ".json") || !strcasecmp(dot, ".toml") || !strcasecmp(dot, ".yaml") ||
        !strcasecmp(dot, ".yml") || !strcasecmp(dot, ".ini") || !strcasecmp(dot, ".xml")) return "⚙";
    if (!strcasecmp(dot, ".md") || !strcasecmp(dot, ".txt") || !strcasecmp(dot, ".rst") ||
        !strcasecmp(dot, ".log")) return "≡";
    if (!strcasecmp(dot, ".sh") || !strcasecmp(dot, ".bash") || !strcasecmp(dot, ".zsh")) return "$";
    if (!strcasecmp(dot, ".png") || !strcasecmp(dot, ".jpg") || !strcasecmp(dot, ".jpeg") ||
        !strcasecmp(dot, ".gif") || !strcasecmp(dot, ".svg") || !strcasecmp(dot, ".webp")) return "▧";
    if (!strcasecmp(dot, ".pdf") || !strcasecmp(dot, ".docx") || !strcasecmp(dot, ".xlsx") ||
        !strcasecmp(dot, ".pptx")) return "▤";
    return "◇";
}

static TuiColor tui_file_icon_color(const char *icon) {
    if (!strcmp(icon, "▸")) return ROLE(BLUE);
    if (!strcmp(icon, "⌘")) return ROLE(SAPPHIRE);
    if (!strcmp(icon, "λ")) return ROLE(YELLOW);
    if (!strcmp(icon, "⚙")) return ROLE(PEACH);
    if (!strcmp(icon, "≡")) return ROLE(TEAL);
    if (!strcmp(icon, "$")) return ROLE(GREEN);
    if (!strcmp(icon, "▧") || !strcmp(icon, "▤")) return ROLE(PINK);
    return ROLE(OVERLAY2);
}

static const char *tile_icon(const AsgendTuiTile *tile, TuiColor *color) {
    if (tile_is_user(tile)) { *color = ROLE(LAVENDER); return "❯"; }
    if (tile_is_orchestrator(tile)) { *color = ROLE(PINK); return "◈"; }
    switch (tile->kind) {
    case ASGEND_TUI_TILE_CHAT: *color = ROLE(BLUE); return "◆";
    case ASGEND_TUI_TILE_THINKING: *color = ROLE(MAUVE); return "✻";
    case ASGEND_TUI_TILE_TOOL: *color = ROLE(PEACH); return "⚙";
    case ASGEND_TUI_TILE_FILE: *color = ROLE(TEAL); return "≡";
    case ASGEND_TUI_TILE_PROGRESS: *color = ROLE(YELLOW); return "●";
    case ASGEND_TUI_TILE_PLAN: *color = ROLE(GREEN); return "☐";
    case ASGEND_TUI_TILE_ACTION:
    default: *color = ROLE(OVERLAY2); return "▸";
    }
}

/* ---------------------------------------------------------------- tile source */

static size_t src_count(void *ctx) { return ((View *)ctx)->map_count; }

static void src_tile(void *ctx, size_t index, TuiTileView *out) {
    View *v = ctx;
    AsgendTui *tui = v->tui;
    memset(out, 0, sizeof(*out));
    if (index >= v->map_count || v->map[index] >= tui->tile_count) return;
    size_t model_index = v->map[index];
    const AsgendTuiTile *tile = &tui->tiles[model_index];
    bool user = tile_is_user(tile);
    out->title = tile->title;
    out->icon = user ? NULL : tile_icon(tile, &out->icon_color);
    out->body = tile->body;
    out->body_length = tile->body ? tile->bytes : 0;
    out->expanded = tile->expanded;
    out->streaming = tile->streaming;
    out->user = user;
    out->selected = tui->focused_pane == 1 && model_index == tui->selected_tile && !user;
    out->key = tile->sequence;
    out->depth = 0;
    /* tokens: ~4 bytes per token for display; exact counts are not on the event stream */
    if (!user && tile->bytes > 0) {
        size_t tokens = (tile->bytes + 3) / 4;
        if (tokens >= 10000) (void)snprintf(v->scratch_meta, sizeof(v->scratch_meta), "≈%zuk tok", tokens / 1000);
        else if (tokens >= 1000) (void)snprintf(v->scratch_meta, sizeof(v->scratch_meta), "≈%zu.%zuk tok", tokens / 1000, (tokens % 1000) / 100);
        else (void)snprintf(v->scratch_meta, sizeof(v->scratch_meta), "≈%zu tok", tokens);
        out->meta = v->scratch_meta;
    }
    TuiColor title_color = user ? ROLE(LAVENDER) : tile->kind == ASGEND_TUI_TILE_THINKING ? ROLE(MAUVE)
                         : tile->kind == ASGEND_TUI_TILE_TOOL ? ROLE(PEACH) : ROLE(TEXT);
    out->header = sty(title_color, TUI_COLOR_KEEP, user ? TUI_ATTR_BOLD : 0);
    TuiColor body_color = tile->kind == ASGEND_TUI_TILE_THINKING ? ROLE(OVERLAY2)
                        : tile->kind == ASGEND_TUI_TILE_CHAT ? ROLE(TEXT) : ROLE(SUBTEXT0);
    out->body_style = sty(body_color, tile->kind == ASGEND_TUI_TILE_CHAT && !user ? ROLE(BASE) : TUI_COLOR_KEEP,
                          tile->kind == ASGEND_TUI_TILE_THINKING ? TUI_ATTR_ITALIC : 0);
}

static void src_toggle(void *ctx, size_t index) {
    View *v = ctx;
    if (index < v->map_count && v->map[index] < v->tui->tile_count)
        v->tui->tiles[v->map[index]].expanded = !v->tui->tiles[v->map[index]].expanded;
}

static void src_select(void *ctx, size_t index) {
    View *v = ctx;
    if (index >= v->map_count) return;
    v->tui->selected_tile = v->map[index];
    v->tui->focused_pane = 1;
}

/* ---------------------------------------------------------------- drawing helpers */

static void draw_text(TuiBuffer *b, TuiRect clip, int x, int y, int width, const char *text, TuiStyle style) {
    if (width > 0 && text) tui_print_ellipsis(b, clip, x, y, text, width, style);
}

static void draw_row(TuiBuffer *b, TuiRect area, int y, const char *icon, TuiColor icon_color, const char *text,
                     const char *right, bool selected, bool focused) {
    TuiColor bg = selected ? (focused ? ROLE(SURFACE1) : ROLE(SURFACE0)) : TUI_COLOR_KEEP;
    TuiRect row = {area.x, y, area.w, 1};
    if (selected) {
        tui_fill(b, row, sty(TUI_COLOR_KEEP, bg, 0));
        tui_put(b, area, area.x, y, 0x258E, sty(focused ? ROLE(MAUVE) : ROLE(OVERLAY0), bg, 0));
    }
    int x = area.x + 2;
    if (icon) {
        x = tui_print(b, area, x, y, icon, sty(icon_color, bg, 0));
        x = tui_print(b, area, x, y, " ", sty(TUI_COLOR_KEEP, bg, 0));
    }
    int end = area.x + area.w - 1;
    if (right && *right) {
        int rw = tui_text_width(right);
        /* the name has priority: the right column is shown only when both fit */
        if (end - rw - 1 >= x + tui_text_width(text ? text : "")) {
            tui_print(b, area, end - rw, y, right, sty(ROLE(OVERLAY1), bg, 0));
            end -= rw + 1;
        }
    }
    draw_text(b, area, x, y, end - x, text, sty(selected ? ROLE(TEXT) : ROLE(SUBTEXT1), bg, selected ? TUI_ATTR_BOLD : 0));
}

static void format_size(char *out, size_t size, int64_t bytes) {
    if (bytes < 0) { (void)snprintf(out, size, "?"); return; }
    if (bytes >= 1024 * 1024) (void)snprintf(out, size, "%lld MiB", (long long)(bytes / (1024 * 1024)));
    else if (bytes >= 1024) (void)snprintf(out, size, "%lld KiB", (long long)(bytes / 1024));
    else (void)snprintf(out, size, "%lld B", (long long)bytes);
}

/* Composer: a rectangle with an accent strip, prompt line, text and a
 * rectangular cursor at the end when typing. */
static int composer_text_lines(const char *text, int width) {
    if (!text || !*text || width < 1) return 1;
    size_t n = tui_wrap(text, strlen(text), width, NULL, 0);
    return n < 1 ? 1 : n > 6 ? 6 : (int)n;
}

static void draw_composer(TuiBuffer *b, TuiRect r, bool active, const char *prompt, const char *text,
                          const char *placeholder, TuiCursor *cursor) {
    TuiColor bg = ROLE(SURFACE0);
    tui_fill(b, r, sty(ROLE(TEXT), bg, 0));
    for (int y = r.y; y < r.y + r.h; ++y)
        tui_put(b, r, r.x, y, 0x258C, sty(active ? ROLE(MAUVE) : ROLE(SURFACE2), bg, 0));
    int x = r.x + 2, width = r.w - 4;
    if (width < 1) return;
    int y = r.y + (r.h >= 3 ? 1 : 0);
    if (prompt && *prompt && r.h >= 4) {
        draw_text(b, r, x, y, width, prompt, sty(ROLE(OVERLAY1), bg, 0));
        ++y;
    }
    int rows = r.y + r.h - (r.h >= 3 ? 1 : 0) - y;
    if (rows < 1) rows = 1;
    if (!active || !text || !*text) {
        draw_text(b, r, x, y, width, active ? (prompt && *prompt && r.h < 4 ? prompt : "") : placeholder,
                  sty(ROLE(OVERLAY1), bg, 0));
        if (active && cursor) *cursor = (TuiCursor){x, y, true, true};
        return;
    }
    size_t length = strlen(text);
    TuiLine lines[64];
    size_t n = tui_wrap(text, length, width, lines, 64);
    if (n > 64) n = 64;
    size_t first = n > (size_t)rows ? n - (size_t)rows : 0;
    for (size_t i = first; i < n; ++i)
        tui_printn(b, r, x, y + (int)(i - first), text + lines[i].start, lines[i].length, sty(ROLE(TEXT), bg, 0));
    if (cursor && n > 0) {
        int cx = x + lines[n - 1].width;
        int cy = y + (int)(n - 1 - first);
        if (cx >= x + width) { cx = x; ++cy; }
        if (cy >= r.y + r.h) cy = r.y + r.h - 1;
        *cursor = (TuiCursor){cx, cy, true, true};
    }
}

/* ---------------------------------------------------------------- left panel */

static void draw_left(View *v, TuiWidget *w, TuiBuffer *b) {
    AsgendTui *tui = v->tui;
    TuiRect r = w->rect;
    tui_fill(b, r, sty(ROLE(SUBTEXT1), ROLE(MANTLE), 0));
    bool focused = tui->focused_pane == 0;
    char head[ASGEND_TUI_PATH_MAX + 32];
    (void)snprintf(head, sizeof(head), "Проект · %.*s", FIELD(tui->project_path));
    if (!tui->project_path[0]) (void)snprintf(head, sizeof(head), "Проект · workspace");
    draw_text(b, r, r.x + 2, r.y, r.w - 3, head, sty(focused ? ROLE(MAUVE) : ROLE(SUBTEXT0), ROLE(MANTLE), TUI_ATTR_BOLD));
    char where[ASGEND_TUI_PATH_MAX + 8];
    (void)snprintf(where, sizeof(where), "/%.*s", FIELD(tui->workspace_path));
    draw_text(b, r, r.x + 2, r.y + 1, r.w - 3, where, sty(ROLE(OVERLAY1), ROLE(MANTLE), 0));
    TuiRect list = {r.x, r.y + 3, r.w, r.h - 3};
    size_t visible = list.h > 0 ? (size_t)list.h : 1;
    if (tui->file_count == 0) {
        const char *a = tui->welcome_screen ? "Выберите задачу" : "Каталог пуст";
        const char *bb = tui->welcome_screen ? "Файлы выбранной задачи появятся здесь" : "Файлы проекта появятся здесь";
        draw_text(b, list, list.x + 2, list.y, list.w - 3, a, sty(ROLE(OVERLAY1), ROLE(MANTLE), 0));
        TuiLine lines[4];
        size_t n = tui_wrap(bb, strlen(bb), list.w - 4, lines, 4);
        for (size_t i = 0; i < n && i < 4; ++i)
            tui_printn(b, list, list.x + 2, list.y + 1 + (int)i, bb + lines[i].start, lines[i].length,
                       sty(ROLE(OVERLAY0), ROLE(MANTLE), 0));
        return;
    }
    if (tui->selected_file_index >= tui->file_count) tui->selected_file_index = tui->file_count - 1;
    if (tui->selected_file_index < tui->file_scroll_offset) tui->file_scroll_offset = tui->selected_file_index;
    else if (tui->selected_file_index >= tui->file_scroll_offset + visible)
        tui->file_scroll_offset = tui->selected_file_index - visible + 1;
    size_t max_offset = tui->file_count > visible ? tui->file_count - visible : 0;
    if (tui->file_scroll_offset > max_offset) tui->file_scroll_offset = max_offset;
    for (size_t i = 0; i < visible && tui->file_scroll_offset + i < tui->file_count; ++i) {
        size_t index = tui->file_scroll_offset + i;
        const AsgendTuiFileItem *file = &tui->files[index];
        bool dir = strcmp(file->kind, "directory") == 0;
        const char *icon = tui_file_icon(file->path, dir);
        char name[ASGEND_TUI_PATH_MAX + 2], size[24] = "";
        (void)snprintf(name, sizeof(name), "%s%s", file->path, dir ? "/" : "");
        if (!dir) format_size(size, sizeof(size), file->size);
        draw_row(b, list, list.y + (int)i, icon, tui_file_icon_color(icon), name, size,
                 index == tui->selected_file_index, focused);
    }
}

static bool left_event(View *v, TuiWidget *w, const TuiEvent *e) {
    AsgendTui *tui = v->tui;
    if (e->type != TUI_EV_MOUSE) return false;
    tui->focused_pane = 0;
    if (e->action == TUI_MOUSE_WHEEL_UP || e->action == TUI_MOUSE_WHEEL_DOWN) {
        int dir = e->action == TUI_MOUSE_WHEEL_UP ? -1 : 1;
        if (dir < 0 && tui->selected_file_index > 0) --tui->selected_file_index;
        else if (dir > 0 && tui->selected_file_index + 1 < tui->file_count) ++tui->selected_file_index;
        return true;
    }
    if (e->action == TUI_MOUSE_PRESS || e->action == TUI_MOUSE_DRAG) {
        int row = e->y - (w->rect.y + 3);
        if (row >= 0) {
            size_t index = tui->file_scroll_offset + (size_t)row;
            if (index < tui->file_count) tui->selected_file_index = index;
        }
        return true;
    }
    return true;
}

/* ---------------------------------------------------------------- center */

static const char *display_mode_name(AsgendTuiDisplayMode mode) {
    switch (mode) {
    case ASGEND_TUI_DISPLAY_ALL_EXPANDED: return "↓ все раскрыты";
    case ASGEND_TUI_DISPLAY_ALL_COLLAPSED: return "→ все скрыты";
    default: return "динамика";
    }
}

static void draw_head(View *v, TuiWidget *w, TuiBuffer *b) {
    AsgendTui *tui = v->tui;
    TuiRect r = w->rect;
    tui_fill(b, r, sty(ROLE(SUBTEXT0), ROLE(BASE), 0));
    char left[320];
    if (tui->task_id[0])
        (void)snprintf(left, sizeof(left), "Чат задачи · %.12s · %.*s", tui->task_id, FIELD(tui->status));
    else
        (void)snprintf(left, sizeof(left), "Чат · %.*s", FIELD(tui->status));
    char right[96];
    int n = snprintf(right, sizeof(right), "%s%s", display_mode_name(tui->display_mode), tui->debug_mode ? " · debug" : "");
    if (tui->history_truncated && n > 0 && (size_t)n < sizeof(right))
        (void)snprintf(right + n, sizeof(right) - (size_t)n, " · скрыто %llu", (unsigned long long)tui->dropped_tile_count);
    int rw = tui_text_width(right);
    bool focused = tui->focused_pane == 1;
    if (r.w - rw - 4 > 12) {
        tui_print(b, r, r.x + r.w - rw - 1, r.y, right, sty(tui->debug_mode ? ROLE(PINK) : ROLE(OVERLAY1), ROLE(BASE), 0));
        draw_text(b, r, r.x + 2, r.y, r.w - rw - 4, left, sty(focused ? ROLE(MAUVE) : ROLE(SUBTEXT0), ROLE(BASE), TUI_ATTR_BOLD));
    } else {
        draw_text(b, r, r.x + 2, r.y, r.w - 3, left, sty(focused ? ROLE(MAUVE) : ROLE(SUBTEXT0), ROLE(BASE), TUI_ATTR_BOLD));
    }
}

static void draw_composer_panel(View *v, TuiWidget *w, TuiBuffer *b, TuiCursor *cursor) {
    AsgendTui *tui = v->tui;
    TuiRect r = w->rect;
    tui_fill(b, r, sty(ROLE(TEXT), ROLE(BASE), 0));
    TuiRect box = {r.x + 1, r.y, r.w - 2, r.h};
    if (box.w < 6) box = r;
    char prompt[sizeof(tui->input_prompt)];
    (void)snprintf(prompt, sizeof(prompt), "%.*s", FIELD(tui->input_prompt));
    char text[ASGEND_TUI_INPUT_MAX];
    (void)snprintf(text, sizeof(text), "%.*s", FIELD(tui->input_line));
    bool typing = tui->input_mode && !tui->session_picker_active && !v->search_active;
    draw_composer(b, box, typing, prompt[0] ? prompt : (tui->question_active ? "Ответ · Enter отправить · Esc скрыть" : ""),
                  text, "Запрос · n — новая задача · /session — задачи · ? — справка", typing ? cursor : NULL);
}

static int composer_height(View *v, int width) {
    AsgendTui *tui = v->tui;
    char text[ASGEND_TUI_INPUT_MAX];
    (void)snprintf(text, sizeof(text), "%.*s", FIELD(tui->input_line));
    bool prompt = tui->input_mode && tui->input_prompt[0];
    return 2 + composer_text_lines(text, width - 6) + (prompt ? 1 : 0);
}

static bool composer_event(View *v, const TuiEvent *e) {
    AsgendTui *tui = v->tui;
    if (e->type == TUI_EV_MOUSE && e->action == TUI_MOUSE_PRESS) {
        tui->focused_pane = 1;
        if (!tui->question_active || tui->question_option_count == 0) tui->input_mode = true;
        return true;
    }
    return false;
}

/* ---------------------------------------------------------------- right panel */

static bool active_preview(const View *v) { return v->active_tab > 0 && v->active_tab <= v->tab_count; }

static void tab_save_state(View *v) {
    if (!active_preview(v)) return;
    PreviewTab *t = &v->tabs[v->active_tab - 1];
    t->line_offset = v->tui->preview_line_offset;
    t->hoffset = v->tui->preview_horizontal_offset;
    t->no_wrap = v->tui->preview_no_wrap;
}

/* Makes the model's preview_* fields describe the active tab. */
static void tab_load_state(View *v) {
    AsgendTui *tui = v->tui;
    if (!active_preview(v)) {
        tui->preview_content = NULL;
        tui->preview_length = 0;
        tui->preview_path[0] = '\0';
        tui->preview_line_offset = tui->preview_horizontal_offset = 0;
        tui->preview_file_size = tui->preview_chunk_offset = tui->preview_next_offset = 0;
        tui->preview_eof = true;
        tui->preview_no_wrap = false;
        tui->preview_scroll_direction = 0;
        return;
    }
    PreviewTab *t = &v->tabs[v->active_tab - 1];
    tui->preview_content = t->content;
    tui->preview_length = t->length;
    text_copy(tui->preview_path, sizeof(tui->preview_path), t->path);
    tui->preview_file_size = t->file_size;
    tui->preview_chunk_offset = t->chunk_offset;
    tui->preview_next_offset = t->next_offset;
    tui->preview_eof = t->eof;
    tui->preview_no_wrap = t->no_wrap;
    tui->preview_line_offset = t->line_offset;
    tui->preview_horizontal_offset = t->hoffset;
    tui->preview_scroll_direction = 0;
}

static void tab_activate(View *v, size_t index) {
    if (index > v->tab_count) return;
    tab_save_state(v);
    v->active_tab = index;
    v->search_active = false;
    tab_load_state(v);
    v->tui->right_pane_goals = index == 0;
}

static void tab_close(View *v, size_t index) {
    if (index == 0 || index > v->tab_count) return;
    tab_save_state(v);
    free(v->tabs[index - 1].content);
    memmove(&v->tabs[index - 1], &v->tabs[index], (v->tab_count - index) * sizeof(PreviewTab));
    --v->tab_count;
    memset(&v->tabs[v->tab_count], 0, sizeof(PreviewTab));
    if (v->active_tab == index) v->active_tab = index - 1;
    else if (v->active_tab > index) --v->active_tab;
    v->search_active = false;
    tab_load_state(v);
}

/* Opens (or refreshes) a file tab; returns it. */
static PreviewTab *tab_open(View *v, const char *path) {
    tab_save_state(v);
    for (size_t i = 0; i < v->tab_count; ++i) {
        if (strcmp(v->tabs[i].path, path) == 0) {
            v->active_tab = i + 1;
            return &v->tabs[i];
        }
    }
    if (v->tab_count == TUI_TABS_MAX) {
        /* evict the oldest unpinned tab */
        size_t victim = SIZE_MAX;
        for (size_t i = 0; i < v->tab_count; ++i)
            if (!v->tabs[i].pinned) { victim = i; break; }
        if (victim == SIZE_MAX) victim = 0;
        size_t keep_active = v->active_tab;
        v->active_tab = 0;
        tab_close(v, victim + 1);
        (void)keep_active;
    }
    PreviewTab *t = &v->tabs[v->tab_count++];
    memset(t, 0, sizeof(*t));
    text_copy(t->path, sizeof(t->path), path);
    v->active_tab = v->tab_count;
    return t;
}

typedef enum { VIEW_CODE, VIEW_DIFF, VIEW_MARKDOWN, VIEW_TEXT } ViewerKind;

static ViewerKind viewer_kind(const char *path, const char *content) {
    if (content && (strncmp(content, "Изменения файла\n--- ", strlen("Изменения файла\n--- ")) == 0 ||
                    strncmp(content, "--- ", 4) == 0 || strncmp(content, "diff ", 5) == 0))
        return VIEW_DIFF;
    const char *dot = path ? strrchr(path, '.') : NULL;
    if (dot && (!strcasecmp(dot, ".diff") || !strcasecmp(dot, ".patch"))) return VIEW_DIFF;
    if (dot && (!strcasecmp(dot, ".md") || !strcasecmp(dot, ".markdown"))) return VIEW_MARKDOWN;
    if (dot && (!strcasecmp(dot, ".txt") || !strcasecmp(dot, ".log"))) return VIEW_TEXT;
    return VIEW_CODE;
}

static TuiStyle line_style(ViewerKind kind, const char *line, size_t length, bool *in_fence, TuiColor bg) {
    TuiStyle s = sty(ROLE(TEXT), bg, 0);
    if (kind == VIEW_DIFF) {
        if (length >= 3 && (!strncmp(line, "---", 3) || !strncmp(line, "+++", 3))) s.fg = ROLE(SUBTEXT0), s.attr = TUI_ATTR_BOLD;
        else if (length >= 2 && !strncmp(line, "@@", 2)) s.fg = ROLE(SAPPHIRE);
        else if (length >= 1 && line[0] == '+') s.fg = ROLE(GREEN), s.bg = tui_mix(bg, ROLE(GREEN), 0.10);
        else if (length >= 1 && line[0] == '-') s.fg = ROLE(RED), s.bg = tui_mix(bg, ROLE(RED), 0.10);
        else s.fg = ROLE(SUBTEXT0);
        return s;
    }
    if (kind == VIEW_MARKDOWN) {
        if (length >= 3 && !strncmp(line, "```", 3)) { *in_fence = !*in_fence; s.fg = ROLE(OVERLAY1); return s; }
        if (*in_fence) { s.fg = ROLE(GREEN); s.bg = ROLE(CRUST); return s; }
        if (length >= 1 && line[0] == '#') {
            size_t level = 0;
            while (level < length && line[level] == '#') ++level;
            s.fg = level == 1 ? ROLE(MAUVE) : level == 2 ? ROLE(BLUE) : ROLE(SAPPHIRE);
            s.attr = TUI_ATTR_BOLD;
            return s;
        }
        if (length >= 2 && (line[0] == '-' || line[0] == '*') && line[1] == ' ') { s.fg = ROLE(SUBTEXT1); return s; }
        if (length >= 1 && line[0] == '>') { s.fg = ROLE(OVERLAY2); s.attr = TUI_ATTR_ITALIC; return s; }
        return s;
    }
    if (kind == VIEW_CODE) {
        size_t i = 0;
        while (i < length && (line[i] == ' ' || line[i] == '\t')) ++i;
        if (i + 1 < length && ((line[i] == '/' && (line[i + 1] == '/' || line[i + 1] == '*')) || line[i] == '#'))
            s.fg = ROLE(OVERLAY1), s.attr = TUI_ATTR_ITALIC;
        else if (i < length && line[i] == '#')
            s.fg = ROLE(OVERLAY1), s.attr = TUI_ATTR_ITALIC;
    }
    return s;
}

/* Highlights occurrences of the search query in a printed line. */
static void highlight_matches(TuiBuffer *b, TuiRect clip, int x, int y, const char *text, size_t length,
                              const char *query, size_t skip_columns) {
    size_t qlen = strlen(query);
    if (!qlen) return;
    for (size_t i = 0; i + qlen <= length; ++i) {
        if (strncasecmp(text + i, query, qlen) != 0) continue;
        int col = tui_text_width_n(text, i);
        if ((size_t)col < skip_columns) continue;
        tui_printn(b, clip, x + col - (int)skip_columns, y, text + i, qlen, sty(ROLE(CRUST), ROLE(YELLOW), 0));
        i += qlen - 1;
    }
}

static void draw_preview(View *v, TuiBuffer *b, TuiRect r) {
    AsgendTui *tui = v->tui;
    PreviewTab *t = &v->tabs[v->active_tab - 1];
    const char *body = t->content ? t->content : "";
    size_t length = t->length;
    ViewerKind kind = viewer_kind(t->path, body);
    TuiColor bg = ROLE(MANTLE);
    tui_fill(b, r, sty(ROLE(TEXT), bg, 0));
    /* info line */
    char size[24], info[ASGEND_TUI_PATH_MAX + 96];
    format_size(size, sizeof(size), t->file_size);
    const char *kind_name = kind == VIEW_DIFF ? "ФАЙЛ · diff" : kind == VIEW_MARKDOWN ? "ФАЙЛ · markdown"
                          : kind == VIEW_TEXT ? "ФАЙЛ · text" : "ФАЙЛ · code";
    const char *wrap = tui->preview_no_wrap ? " · без переноса" : "";
    if (t->file_size > (int64_t)length)
        (void)snprintf(info, sizeof(info), "%s%s · %s · %lld–%lld%s", kind_name, wrap, size, (long long)t->chunk_offset,
                       (long long)t->next_offset, t->eof ? "" : " · далее ↓");
    else
        (void)snprintf(info, sizeof(info), "%s%s · %s", kind_name, wrap, size);
    draw_text(b, r, r.x + 2, r.y, r.w - 3, info, sty(ROLE(OVERLAY1), bg, 0));
    int top = r.y + 1;
    if (v->search_active) {
        TuiRect sr = {r.x + 1, top, r.w - 2, 1};
        tui_fill(b, sr, sty(ROLE(TEXT), ROLE(SURFACE0), 0));
        char line[TUI_SEARCH_MAX + 32];
        (void)snprintf(line, sizeof(line), "⌕ %s", v->search);
        int end = tui_print(b, sr, sr.x + 1, top, line, sty(ROLE(TEXT), ROLE(SURFACE0), 0));
        tui_put(b, sr, end, top, ' ', sty(ROLE(CRUST), ROLE(ROSEWATER), 0));
        ++top;
    }
    TuiRect text_area = {r.x, top, r.w, r.y + r.h - top};
    bool numbers = kind == VIEW_CODE || kind == VIEW_TEXT;
    int gutter = numbers ? 5 : 1;
    int x0 = r.x + 1 + gutter;
    int columns = r.w - gutter - 2;
    if (columns < 8) columns = 8;
    int rows = text_area.h > 0 ? text_area.h : 1;
    v->preview_columns = columns;
    v->preview_rows = rows;
    bool no_wrap = tui->preview_no_wrap;
    size_t total = preview_visual_lines(body, length, columns, no_wrap);
    size_t max_offset = total > (size_t)rows ? total - (size_t)rows : 0;
    if (t->scroll_to_end) { tui->preview_line_offset = max_offset; t->scroll_to_end = false; }
    if (tui->preview_line_offset > max_offset) tui->preview_line_offset = max_offset;
    size_t offset = tui->preview_line_offset;
    /* walk logical lines, counting visual lines until the viewport */
    size_t visual = 0, line_no = 0;
    bool fence = false;
    size_t pos = 0;
    int y = text_area.y;
    while (pos <= length && y < text_area.y + rows) {
        const char *nl = memchr(body + pos, '\n', length - pos);
        size_t end = nl ? (size_t)(nl - body) : length;
        if (!nl && pos == length && length > 0) break;
        const char *line = body + pos;
        size_t len = end - pos;
        ++line_no;
        TuiStyle ls = line_style(kind, line, len, &fence, bg);
        size_t pieces = 1;
        TuiLine wrapped[256];
        if (!no_wrap && len > 0) {
            pieces = tui_wrap(line, len, columns, wrapped, 256);
            if (pieces > 256) pieces = 256;
            if (pieces == 0) pieces = 1;
        } else {
            wrapped[0] = (TuiLine){0, len, 0};
        }
        for (size_t k = 0; k < pieces && y < text_area.y + rows; ++k, ++visual) {
            if (visual < offset) continue;
            if (ls.bg != bg) tui_fill(b, (TuiRect){r.x, y, r.w, 1}, sty(TUI_COLOR_KEEP, ls.bg, 0));
            if (numbers && k == 0) {
                char num[16];
                (void)snprintf(num, sizeof(num), "%4zu", line_no);
                tui_print(b, text_area, r.x + 1, y, num, sty(ROLE(SURFACE2), ls.bg, 0));
            }
            const char *piece = line + wrapped[k].start;
            size_t plen = wrapped[k].length;
            if (no_wrap) {
                /* skip horizontally */
                size_t skip = tui->preview_horizontal_offset, i = 0;
                int col = 0;
                while (i < plen && (size_t)col < skip) {
                    uint32_t cp;
                    size_t n = tui_utf8_decode(piece + i, plen - i, &cp);
                    if (!n) break;
                    col += tui_wcwidth(cp);
                    i += n;
                }
                TuiRect clip = {x0, y, columns, 1};
                tui_printn(b, clip, x0, y, piece + i, plen - i, ls);
                if (v->search[0]) highlight_matches(b, clip, x0, y, piece + i, plen - i, v->search, 0);
            } else {
                TuiRect clip = {x0, y, columns, 1};
                tui_printn(b, clip, x0, y, piece, plen, ls);
                if (v->search[0]) highlight_matches(b, clip, x0, y, piece, plen, v->search, 0);
            }
            ++y;
        }
        if (!nl) break;
        pos = end + 1;
    }
    if (length == 0) draw_text(b, text_area, x0, text_area.y, columns, "(пустой файл)", sty(ROLE(OVERLAY0), bg, 0));
}

static void draw_plan(View *v, TuiBuffer *b, TuiRect r) {
    AsgendTui *tui = v->tui;
    TuiColor bg = ROLE(CRUST);
    tui_fill(b, r, sty(ROLE(SUBTEXT1), bg, 0));
    bool focused = tui->focused_pane == 2;
    int y = r.y;
    int bottom = r.y + r.h;
    v->plan_goal_row = v->plan_todo_row = -1;
    /* Goals */
    char head[64];
    (void)snprintf(head, sizeof(head), "GOALS · %zu", tui->goal_count);
    draw_text(b, r, r.x + 2, y++, r.w - 3, head, sty(ROLE(MAUVE), bg, TUI_ATTR_BOLD));
    size_t room = (size_t)(r.h > 12 ? (r.h - 8) / 2 : 2);
    if (tui->goal_count == 0 && y < bottom) {
        draw_text(b, r, r.x + 2, y++, r.w - 3, "нет целей · g — добавить", sty(ROLE(OVERLAY0), bg, 0));
    } else {
        size_t first = 0;
        if (tui->selected_plan_is_goal && tui->selected_plan >= room) first = tui->selected_plan - room + 1;
        v->plan_goal_row = y;
        v->plan_goal_first = first;
        for (size_t i = first; i < tui->goal_count && i < first + room && y < bottom; ++i) {
            const AsgendTuiPlanItem *item = &tui->goals[i];
            bool done = strcmp(item->status, "done") == 0 || strcmp(item->status, "completed") == 0;
            draw_row(b, r, y++, done ? "✓" : "○", done ? ROLE(GREEN) : ROLE(OVERLAY2), item->title, NULL,
                     tui->selected_plan_is_goal && tui->selected_plan == i, focused);
        }
    }
    ++y;
    /* To-do */
    if (y < bottom) {
        (void)snprintf(head, sizeof(head), "TO-DO · %zu", tui->todo_count);
        draw_text(b, r, r.x + 2, y++, r.w - 3, head, sty(ROLE(BLUE), bg, TUI_ATTR_BOLD));
    }
    if (tui->todo_count == 0 && y < bottom) {
        draw_text(b, r, r.x + 2, y++, r.w - 3, "пусто · t — добавить", sty(ROLE(OVERLAY0), bg, 0));
    } else {
        size_t first = 0;
        if (!tui->selected_plan_is_goal && tui->selected_plan >= room) first = tui->selected_plan - room + 1;
        v->plan_todo_row = y;
        v->plan_todo_first = first;
        for (size_t i = first; i < tui->todo_count && i < first + room && y < bottom; ++i) {
            const AsgendTuiPlanItem *item = &tui->todos[i];
            bool done = strcmp(item->status, "done") == 0 || strcmp(item->status, "completed") == 0;
            draw_row(b, r, y++, done ? "✓" : "○", done ? ROLE(GREEN) : ROLE(OVERLAY2), item->title, NULL,
                     !tui->selected_plan_is_goal && tui->selected_plan == i, focused);
        }
    }
    ++y;
    /* MCP / Connector status */
    if (y < bottom) {
        (void)snprintf(head, sizeof(head), "MCP · %zu", tui->mcp_server_count);
        draw_text(b, r, r.x + 2, y++, r.w - 3, head, sty(ROLE(TEAL), bg, TUI_ATTR_BOLD));
    }
    if (tui->mcp_server_count == 0 && y < bottom)
        draw_text(b, r, r.x + 2, y++, r.w - 3, "серверы не подключены", sty(ROLE(OVERLAY0), bg, 0));
    for (size_t i = 0; i < tui->mcp_server_count && y < bottom; ++i) {
        const AsgendTuiMcpItem *m = &tui->mcp_servers[i];
        char right[48];
        (void)snprintf(right, sizeof(right), "%s", m->transport);
        draw_row(b, r, y++, m->connected ? "●" : "○", m->connected ? ROLE(GREEN) : ROLE(RED), m->name, right, false, false);
    }
}

static void draw_right(View *v, TuiWidget *w, TuiBuffer *b) {
    AsgendTui *tui = v->tui;
    TuiRect r = w->rect;
    tui_fill(b, r, sty(ROLE(SUBTEXT1), ROLE(CRUST), 0));
    /* tab bar */
    TuiRect bar = {r.x, r.y, r.w, 1};
    tui_fill(b, bar, sty(ROLE(OVERLAY1), ROLE(CRUST), 0));
    int x = r.x;
    v->tab_bar_count = 0;
    bool focused = tui->focused_pane == 2;
    for (size_t i = 0; i <= v->tab_count && x < r.x + r.w; ++i) {
        const char *title;
        char name[ASGEND_TUI_PATH_MAX];
        bool pinned = i == 0 || v->tabs[i - 1].pinned;
        if (i == 0) title = "Goals · MCP";
        else {
            const char *slash = strrchr(v->tabs[i - 1].path, '/');
            text_copy(name, sizeof(name), slash ? slash + 1 : v->tabs[i - 1].path);
            title = name;
        }
        bool active = i == v->active_tab;
        TuiColor tbg = active ? (i == 0 ? ROLE(CRUST) : ROLE(MANTLE)) : ROLE(CRUST);
        if (active) tbg = i == 0 ? ROLE(SURFACE0) : ROLE(MANTLE);
        int start = x;
        x = tui_print(b, bar, x, r.y, " ", sty(TUI_COLOR_KEEP, tbg, 0));
        if (pinned && i > 0) x = tui_print(b, bar, x, r.y, "⊙ ", sty(ROLE(YELLOW), tbg, 0));
        int maxw = 22;
        int tw = tui_text_width(title);
        if (tw > maxw) {
            tui_print_ellipsis(b, bar, x, r.y, title, maxw, sty(active ? (focused ? ROLE(MAUVE) : ROLE(TEXT)) : ROLE(OVERLAY1), tbg, active ? TUI_ATTR_BOLD : 0));
            x += maxw;
        } else {
            x = tui_print(b, bar, x, r.y, title, sty(active ? (focused ? ROLE(MAUVE) : ROLE(TEXT)) : ROLE(OVERLAY1), tbg, active ? TUI_ATTR_BOLD : 0));
        }
        int close_x = -1;
        if (i > 0) {
            x = tui_print(b, bar, x, r.y, " ", sty(TUI_COLOR_KEEP, tbg, 0));
            close_x = x;
            x = tui_print(b, bar, x, r.y, "×", sty(ROLE(OVERLAY0), tbg, 0));
        }
        x = tui_print(b, bar, x, r.y, " ", sty(TUI_COLOR_KEEP, tbg, 0));
        if (v->tab_bar_count < TUI_TABS_MAX + 1) {
            v->tab_x[v->tab_bar_count] = start;
            v->tab_w[v->tab_bar_count] = x - start;
            v->tab_close_x[v->tab_bar_count] = close_x;
            ++v->tab_bar_count;
        }
    }
    TuiRect body = {r.x, r.y + 1, r.w, r.h - 1};
    if (active_preview(v)) draw_preview(v, b, body);
    else {
        v->preview_columns = v->preview_rows = 0;
        draw_plan(v, b, (TuiRect){body.x, body.y + 1, body.w, body.h - 1});
    }
}

static bool right_event(View *v, TuiWidget *w, const TuiEvent *e) {
    AsgendTui *tui = v->tui;
    if (e->type != TUI_EV_MOUSE) return false;
    tui->focused_pane = 2;
    if (e->y == w->rect.y && e->action == TUI_MOUSE_PRESS) {
        for (size_t i = 0; i < v->tab_bar_count; ++i) {
            if (e->x < v->tab_x[i] || e->x >= v->tab_x[i] + v->tab_w[i]) continue;
            if ((e->x == v->tab_close_x[i] || e->button == 1) && i > 0) tab_close(v, i);
            else tab_activate(v, i);
            return true;
        }
        return true;
    }
    int dir = e->action == TUI_MOUSE_WHEEL_UP ? -1 : e->action == TUI_MOUSE_WHEEL_DOWN ? 1 : 0;
    if (active_preview(v)) {
        if (dir) {
            tui->preview_scroll_direction = dir;
            if (dir < 0) tui->preview_line_offset = tui->preview_line_offset > 3 ? tui->preview_line_offset - 3 : 0;
            else tui->preview_line_offset += 3;
        } else if (e->action == TUI_MOUSE_WHEEL_LEFT || e->action == TUI_MOUSE_WHEEL_RIGHT) {
            tui->preview_no_wrap = true;
            if (e->action == TUI_MOUSE_WHEEL_LEFT)
                tui->preview_horizontal_offset = tui->preview_horizontal_offset > 4 ? tui->preview_horizontal_offset - 4 : 0;
            else tui->preview_horizontal_offset += 4;
        }
        return true;
    }
    if (dir) {
        size_t count = tui->selected_plan_is_goal ? tui->goal_count : tui->todo_count;
        if (dir < 0 && tui->selected_plan > 0) --tui->selected_plan;
        else if (dir > 0 && tui->selected_plan + 1 < count) ++tui->selected_plan;
        return true;
    }
    if (e->action == TUI_MOUSE_PRESS) {
        if (v->plan_goal_row >= 0 && e->y >= v->plan_goal_row) {
            size_t index = v->plan_goal_first + (size_t)(e->y - v->plan_goal_row);
            if (index < tui->goal_count && (v->plan_todo_row < 0 || e->y < v->plan_todo_row - 2)) {
                tui->selected_plan_is_goal = true;
                tui->selected_plan = index;
                return true;
            }
        }
        if (v->plan_todo_row >= 0 && e->y >= v->plan_todo_row) {
            size_t index = v->plan_todo_first + (size_t)(e->y - v->plan_todo_row);
            if (index < tui->todo_count) {
                tui->selected_plan_is_goal = false;
                tui->selected_plan = index;
            }
        }
    }
    return true;
}

/* ---------------------------------------------------------------- panel widget */

enum { PANEL_LEFT, PANEL_HEAD, PANEL_COMPOSER, PANEL_RIGHT };
typedef struct { View *view; int kind; } PanelData;

static void panel_draw(TuiWidget *w, TuiBuffer *b, TuiCursor *cursor) {
    PanelData *d = w->data;
    switch (d->kind) {
    case PANEL_LEFT: draw_left(d->view, w, b); break;
    case PANEL_HEAD: draw_head(d->view, w, b); break;
    case PANEL_COMPOSER: draw_composer_panel(d->view, w, b, cursor); break;
    default: draw_right(d->view, w, b); break;
    }
}

static bool panel_event(TuiWidget *w, const TuiEvent *e) {
    PanelData *d = w->data;
    switch (d->kind) {
    case PANEL_LEFT: return left_event(d->view, w, e);
    case PANEL_COMPOSER: return composer_event(d->view, e);
    case PANEL_RIGHT: return right_event(d->view, w, e);
    default: return false;
    }
}

static const TuiWidgetClass PANEL_CLASS = {.name = "asgend-panel", .draw = panel_draw, .event = panel_event};

static TuiWidget *panel(View *v, const char *id, int kind) {
    TuiWidget *w = tui_widget_new(&PANEL_CLASS, id, sizeof(PanelData));
    if (!w) return NULL;
    PanelData *d = w->data;
    d->view = v;
    d->kind = kind;
    return w;
}

/* ---------------------------------------------------------------- overlays */

static void draw_too_small(TuiBuffer *b) {
    TuiRect all = {0, 0, b->cols, b->rows};
    tui_fill(b, all, sty(ROLE(TEXT), ROLE(BASE), 0));
    const char *lines[] = {"ASGEND", "Увеличьте окно", "минимум 36×8"};
    for (int i = 0; i < 3; ++i) {
        int w = tui_text_width(lines[i]);
        int x = (b->cols - w) / 2;
        if (x < 0) x = 0;
        int y = b->rows / 2 - 1 + i;
        if (y >= 0 && y < b->rows)
            tui_print(b, all, x, y, lines[i], sty(i == 0 ? ROLE(MAUVE) : ROLE(SUBTEXT0), ROLE(BASE), i == 0 ? TUI_ATTR_BOLD : 0));
    }
}

static void draw_welcome(View *v, TuiBuffer *b, TuiRect area, TuiCursor *cursor) {
    AsgendTui *tui = v->tui;
    tui_fill(b, area, sty(ROLE(TEXT), ROLE(BASE), 0));
    int col_w = area.w / 3;
    int min_w = area.w - 4 < 48 ? area.w - 4 : 48;
    if (col_w < min_w) col_w = min_w;
    TuiRect col = {area.x + (area.w - col_w) / 2, area.y, col_w, area.h};
    size_t count = tui->welcome_filtered_count;
    int list_rows = count ? (int)count * 2 : 2;
    int max_list = area.h - 12;
    if (max_list < 2) max_list = 2;
    if (list_rows > max_list) list_rows = max_list - (max_list % 2);
    int block = 2 + 2 + 1 + list_rows + 2 + 4;
    int y = area.y + (area.h - block) / 2;
    if (y < area.y) y = area.y;
    tui_print(b, col, col.x, y, "ASGEND", sty(ROLE(MAUVE), ROLE(BASE), TUI_ATTR_BOLD));
    draw_text(b, col, col.x + 7, y, col.w - 7, "· локальная оркестрация моделей", sty(ROLE(OVERLAY1), ROLE(BASE), 0));
    y += 2;
    if (count == 0) {
        draw_text(b, col, col.x, y++, col.w, "Активные задачи", sty(ROLE(SUBTEXT1), ROLE(BASE), TUI_ATTR_BOLD));
        draw_text(b, col, col.x, y++, col.w, "Нет активных задач · введите запрос ниже", sty(ROLE(OVERLAY1), ROLE(BASE), 0));
        draw_text(b, col, col.x, y++, col.w, "/session — история всех задач", sty(ROLE(OVERLAY1), ROLE(BASE), 0));
        v->welcome_list = (TuiRect){0, 0, 0, 0};
        tui->welcome_visible_count = 0;
    } else {
        draw_text(b, col, col.x, y++, col.w, "Активные задачи · ↑/↓ выбор · Enter открыть", sty(ROLE(SUBTEXT1), ROLE(BASE), TUI_ATTR_BOLD));
        ++y;
        size_t visible = (size_t)(list_rows / 2);
        if (visible < 1) visible = 1;
        size_t offset = tui->selected_task >= visible ? tui->selected_task - visible + 1 : 0;
        tui->welcome_scroll_offset = offset;
        tui->welcome_visible_count = visible;
        tui->welcome_start_row = y;
        v->welcome_list = (TuiRect){col.x, y, col.w, (int)visible * 2};
        for (size_t i = 0; i < visible && offset + i < count; ++i) {
            size_t task_index = tui->welcome_filtered_indices[offset + i];
            const AsgendTuiTaskItem *task = &tui->tasks[task_index];
            bool selected = offset + i == tui->selected_task;
            TuiColor bg = selected ? ROLE(SURFACE0) : ROLE(BASE);
            TuiRect tile = {col.x, y, col.w, 2};
            tui_fill(b, tile, sty(ROLE(TEXT), bg, 0));
            if (selected) {
                tui_put(b, tile, col.x, y, 0x258C, sty(ROLE(MAUVE), bg, 0));
                tui_put(b, tile, col.x, y + 1, 0x258C, sty(ROLE(MAUVE), bg, 0));
            }
            draw_text(b, tile, col.x + 2, y, col.w - 3, task->title[0] ? task->title : task->id,
                      sty(selected ? ROLE(TEXT) : ROLE(SUBTEXT1), bg, selected ? TUI_ATTR_BOLD : 0));
            char meta[160];
            (void)snprintf(meta, sizeof(meta), "%s · %.19s", task->status[0] ? task->status : "статус неизвестен", task->created_at);
            draw_text(b, tile, col.x + 2, y + 1, col.w - 3, meta, sty(ROLE(OVERLAY1), bg, 0));
            y += 2;
        }
        y += 1;
    }
    y += 1;
    int ch = composer_height(v, col.w);
    if (y + ch > area.y + area.h) y = area.y + area.h - ch;
    char prompt[sizeof(tui->input_prompt)];
    (void)snprintf(prompt, sizeof(prompt), "%.*s", FIELD(tui->input_prompt));
    char text[ASGEND_TUI_INPUT_MAX];
    (void)snprintf(text, sizeof(text), "%.*s", FIELD(tui->input_line));
    draw_composer(b, (TuiRect){col.x, y, col.w, ch}, tui->input_mode && !tui->session_picker_active, prompt, text,
                  "Запрос · n — новая задача · /session — все задачи", tui->input_mode ? cursor : NULL);
    y += ch + 1;
    if (y < area.y + area.h)
        draw_text(b, col, col.x, y, col.w, "Enter — открыть · n — новая · s — сессии · q — выход",
                  sty(ROLE(OVERLAY0), ROLE(BASE), 0));
}

/* Modal frame: a centered panel with a shadow strip, no outline. */
static TuiRect modal_rect(const TuiBuffer *b, int want_w, int want_h) {
    int w = want_w > b->cols - 4 ? b->cols - 4 : want_w;
    int h = want_h > b->rows - 3 ? b->rows - 3 : want_h;
    return (TuiRect){(b->cols - w) / 2, (b->rows - 1 - h) / 2, w, h};
}

static void draw_modal_bg(TuiBuffer *b, TuiRect m) {
    TuiRect all = {0, 0, b->cols, b->rows};
    TuiRect shadow = {m.x + 1, m.y + m.h, m.w, 1};
    tui_fill(b, tui_rect_intersect(shadow, all), sty(TUI_COLOR_KEEP, ROLE(CRUST), 0));
    TuiRect side = {m.x + m.w, m.y + 1, 1, m.h};
    tui_fill(b, tui_rect_intersect(side, all), sty(TUI_COLOR_KEEP, ROLE(CRUST), 0));
    tui_fill(b, m, sty(ROLE(TEXT), ROLE(SURFACE0), 0));
}

static void draw_session_picker(View *v, TuiBuffer *b, TuiCursor *cursor) {
    AsgendTui *tui = v->tui;
    int want_w = b->cols * 60 / 100;
    if (want_w < 56) want_w = 56;
    int want_h = 6 + (int)(tui->session_filtered_count ? tui->session_filtered_count : 1) * 2;
    if (want_h > b->rows * 80 / 100) want_h = b->rows * 80 / 100;
    if (want_h < 8) want_h = 8;
    TuiRect m = modal_rect(b, want_w, want_h);
    draw_modal_bg(b, m);
    TuiColor bg = ROLE(SURFACE0);
    char title[64];
    (void)snprintf(title, sizeof(title), "%zu из %zu", tui->session_filtered_count, tui->task_count);
    tui_print(b, m, m.x + 2, m.y + 1, "Выбор задачи · /session", sty(ROLE(MAUVE), bg, TUI_ATTR_BOLD));
    int tw = tui_text_width(title);
    tui_print(b, m, m.x + m.w - tw - 2, m.y + 1, title, sty(ROLE(OVERLAY1), bg, 0));
    TuiRect search = {m.x + 2, m.y + 2, m.w - 4, 1};
    tui_fill(b, search, sty(ROLE(TEXT), ROLE(SURFACE1), 0));
    int x = tui_print(b, search, search.x + 1, search.y, "⌕ ", sty(ROLE(OVERLAY2), ROLE(SURFACE1), 0));
    char query[sizeof(tui->session_query)];
    (void)snprintf(query, sizeof(query), "%.*s", FIELD(tui->session_query));
    if (query[0]) x = tui_print(b, search, x, search.y, query, sty(ROLE(TEXT), ROLE(SURFACE1), 0));
    else draw_text(b, search, x + 1, search.y, search.w - 5, "поиск по названию, ID, статусу, дате", sty(ROLE(OVERLAY0), ROLE(SURFACE1), 0));
    if (cursor) *cursor = (TuiCursor){x, search.y, true, true};
    tui->session_cursor_row = search.y + 1;
    tui->session_cursor_col = x + 1;
    TuiRect list = {m.x + 1, m.y + 4, m.w - 2, m.h - 6};
    size_t visible = list.h > 1 ? (size_t)(list.h / 2) : 1;
    if (tui->session_selected < tui->session_scroll_offset) tui->session_scroll_offset = tui->session_selected;
    else if (tui->session_selected >= tui->session_scroll_offset + visible)
        tui->session_scroll_offset = tui->session_selected - visible + 1;
    tui->session_modal_x = m.x;
    tui->session_modal_width = m.w;
    tui->session_modal_top = m.y;
    tui->session_modal_list_top = list.y;
    tui->session_modal_visible_count = visible;
    v->session_list = list;
    if (tui->session_filtered_count == 0)
        draw_text(b, list, list.x + 2, list.y, list.w - 3, "ничего не найдено", sty(ROLE(OVERLAY1), bg, 0));
    for (size_t i = 0; i < visible && tui->session_scroll_offset + i < tui->session_filtered_count; ++i) {
        size_t fi = tui->session_scroll_offset + i;
        const AsgendTuiTaskItem *task = &tui->tasks[tui->session_filtered_indices[fi]];
        bool selected = fi == tui->session_selected;
        TuiColor rbg = selected ? ROLE(SURFACE1) : bg;
        int y = list.y + (int)i * 2;
        TuiRect row = {list.x, y, list.w, 2};
        tui_fill(b, row, sty(ROLE(TEXT), rbg, 0));
        if (selected) {
            tui_put(b, row, list.x, y, 0x258C, sty(ROLE(MAUVE), rbg, 0));
            tui_put(b, row, list.x, y + 1, 0x258C, sty(ROLE(MAUVE), rbg, 0));
        }
        char right[48];
        (void)snprintf(right, sizeof(right), "%.10s", task->created_at);
        int rw = tui_text_width(right);
        tui_print(b, row, list.x + list.w - rw - 1, y, right, sty(ROLE(OVERLAY1), rbg, 0));
        draw_text(b, row, list.x + 2, y, list.w - rw - 4, task->title[0] ? task->title : task->id,
                  sty(selected ? ROLE(TEXT) : ROLE(SUBTEXT1), rbg, selected ? TUI_ATTR_BOLD : 0));
        char meta[200];
        (void)snprintf(meta, sizeof(meta), "%s · %.19s · %.24s", task->status, task->created_at, task->id);
        draw_text(b, row, list.x + 2, y + 1, list.w - 3, meta, sty(ROLE(OVERLAY1), rbg, 0));
    }
    draw_text(b, m, m.x + 2, m.y + m.h - 1, m.w - 3, "↑/↓ выбор · Enter открыть · Esc закрыть",
              sty(ROLE(OVERLAY0), bg, 0));
}

static void draw_question(View *v, TuiBuffer *b, TuiRect center) {
    AsgendTui *tui = v->tui;
    int want_w = center.w - 4 < 76 ? center.w - 4 : 76;
    if (want_w < 20) want_w = center.w;
    char text[sizeof(tui->question_text)];
    (void)snprintf(text, sizeof(text), "%.*s", FIELD(tui->question_text));
    TuiLine lines[16];
    size_t n = tui_wrap(text, strlen(text), want_w - 4, lines, 16);
    if (n > 16) n = 16;
    int want_h = 3 + (int)n + (tui->question_option_count ? 1 + (int)tui->question_option_count : 0) + 2;
    int h = want_h > center.h - 2 ? center.h - 2 : want_h;
    TuiRect m = {center.x + (center.w - want_w) / 2, center.y + (center.h - h) / 3, want_w, h};
    draw_modal_bg(b, m);
    TuiColor bg = ROLE(SURFACE0);
    for (int y = m.y; y < m.y + m.h; ++y) tui_put(b, m, m.x, y, 0x258C, sty(ROLE(PEACH), bg, 0));
    char title[sizeof(tui->question_title)];
    (void)snprintf(title, sizeof(title), "%.*s", FIELD(tui->question_title));
    int y = m.y + 1;
    draw_text(b, m, m.x + 2, y++, m.w - 3, title[0] ? title : "Уточнение от модели", sty(ROLE(PEACH), bg, TUI_ATTR_BOLD));
    for (size_t i = 0; i < n && y < m.y + m.h - 1; ++i)
        tui_printn(b, m, m.x + 2, y++, text + lines[i].start, lines[i].length, sty(ROLE(TEXT), bg, 0));
    v->question_list = (TuiRect){0, 0, 0, 0};
    if (tui->question_option_count) {
        ++y;
        v->question_list = (TuiRect){m.x + 1, y, m.w - 2, (int)tui->question_option_count};
        for (size_t i = 0; i < tui->question_option_count && y < m.y + m.h - 1; ++i)
            draw_row(b, (TuiRect){m.x + 1, y, m.w - 2, 1}, y, i == tui->question_selected ? "▸" : " ", ROLE(MAUVE),
                     tui->question_options[i], NULL, i == tui->question_selected, true), ++y;
    }
    draw_text(b, m, m.x + 2, m.y + m.h - 1, m.w - 3,
              tui->question_option_count ? "↑/↓ выбор · Enter ответить · Esc скрыть"
                                         : "Ответ в поле ниже · Enter отправить · Esc скрыть",
              sty(ROLE(OVERLAY0), bg, 0));
}

static void draw_status(View *v, TuiBuffer *b) {
    AsgendTui *tui = v->tui;
    TuiRect bar = {0, b->rows - 1, b->cols, 1};
    tui_fill(b, bar, sty(ROLE(OVERLAY1), ROLE(CRUST), 0));
    char left[256];
    if (strncmp(tui->header, "ASGEND", 6) == 0) (void)snprintf(left, sizeof(left), "%.*s", FIELD(tui->header));
    else (void)snprintf(left, sizeof(left), "ASGEND · %.*s", FIELD(tui->header));
    char right[96];
    (void)snprintf(right, sizeof(right), "%s · Tab панель · ? справка", tui->renderer[0] ? tui->renderer : "term");
    int rw = tui_text_width(right);
    if (b->cols - rw - 4 > 16) {
        tui_print(b, bar, b->cols - rw - 1, bar.y, right, sty(ROLE(OVERLAY0), ROLE(CRUST), 0));
        draw_text(b, bar, 1, bar.y, b->cols - rw - 3, left, sty(ROLE(SUBTEXT0), ROLE(CRUST), 0));
    } else {
        draw_text(b, bar, 1, bar.y, b->cols - 2, left, sty(ROLE(SUBTEXT0), ROLE(CRUST), 0));
    }
}

/* ---------------------------------------------------------------- frame */

static void layout(View *v, int cols, int rows) {
    AsgendTui *tui = v->tui;
    int usable_width = cols;
    int right_w = 0, left_w = 0;
    if (usable_width >= 100) {
        right_w = usable_width * 30 / 100;
        if (right_w < 34) right_w = 34;
        if (right_w > 56) right_w = 56;
    }
    if (usable_width >= 68) {
        left_w = usable_width * 22 / 100;
        if (left_w < 24) left_w = 24;
        if (left_w > 36) left_w = 36;
    }
    tui->width = cols;
    tui->height = rows;
    tui->left_width = left_w;
    tui->right_width = right_w;
    tui->center_width = cols - left_w - right_w;
    tui->content_rows = rows - 4 > 1 ? rows - 4 : 1;
    v->left->fixed = left_w;
    v->left->hidden = left_w == 0;
    v->right->fixed = right_w;
    v->right->hidden = right_w == 0;
    v->composer->fixed = composer_height(v, tui->center_width - 2);
    if (tui->focused_pane == 0 && left_w == 0) tui->focused_pane = 1;
    if (tui->focused_pane == 2 && right_w == 0) tui->focused_pane = 1;
}

static void draw_frame(void *user, TuiBuffer *b, TuiCursor *cursor, uint64_t now, uint64_t *next) {
    View *v = user;
    AsgendTui *tui = v->tui;
    *cursor = (TuiCursor){0, 0, false, true};
    if (b->cols < TUI_MIN_WIDTH || b->rows < TUI_MIN_HEIGHT) {
        draw_too_small(b);
        return;
    }
    rebuild_map(v);
    layout(v, b->cols, b->rows);
    TuiBuffer body = *b;
    body.rows = b->rows - 1;   /* status bar row is drawn separately */
    if (tui->welcome_screen) {
        /* welcome: centered column; the global plan stays visible on wide screens */
        int right_w = tui->right_width;
        tui->left_width = 0;
        tui->center_width = b->cols - right_w;
        if (tui->focused_pane == 0) tui->focused_pane = 1;
        draw_welcome(v, b, (TuiRect){0, 0, b->cols - right_w, b->rows - 1}, cursor);
        if (right_w > 0) {
            v->right->rect = (TuiRect){b->cols - right_w, 0, right_w, b->rows - 1};
            draw_right(v, v->right, b);
        }
    } else {
        tui_widget_render(v->root, &body, cursor);
        if (tui->question_active && v->center->rect.w > 0)
            draw_question(v, b, (TuiRect){v->center->rect.x, v->center->rect.y + 1, v->center->rect.w,
                                          v->center->rect.h - v->composer->rect.h - 1});
    }
    if (tui->session_picker_active) draw_session_picker(v, b, cursor);
    draw_status(v, b);
    uint64_t deadline = tui->welcome_screen ? 0 : tui_widget_animate(v->root, now);
    if (deadline && (!*next || deadline < *next)) *next = deadline;
}

/* ---------------------------------------------------------------- render entry */

void asgend_tui_render(AsgendTui *tui) {
    View *v = view_of(tui);
    if (!v || !v->app || !tui->active || tui->suspended) return;
    if (tui->render_defer_depth > 0) { tui->render_pending = true; return; }
    tui_app_invalidate(v->app);
}

void asgend_tui_batch_begin(AsgendTui *tui) {
    if (tui && tui->render_defer_depth < UINT_MAX) ++tui->render_defer_depth;
}

void asgend_tui_batch_end(AsgendTui *tui) {
    if (!tui || tui->render_defer_depth == 0) return;
    --tui->render_defer_depth;
    if (tui->render_defer_depth == 0) {
        lock(tui);
        View *v = view_of(tui);
        if (tui->follow_stream_tail_pending && tui->follow_stream_tail && v) tui_tiles_follow(v->tiles, true);
        tui->follow_stream_tail_pending = false;
        unlock(tui);
        if (tui->render_pending) {
            tui->render_pending = false;
            asgend_tui_render(tui);
        }
    }
}

/* ---------------------------------------------------------------- init / shutdown */

static View *view_new(AsgendTui *tui) {
    View *v = calloc(1, sizeof(*v));
    if (!v) return NULL;
    v->tui = tui;
    v->root = tui_hbox("root");
    v->left = panel(v, "left", PANEL_LEFT);
    v->center = tui_vbox("center");
    v->head = panel(v, "head", PANEL_HEAD);
    v->tiles = tui_tiles("tiles", (TuiTileSource){src_count, src_tile, src_toggle, src_select, v});
    v->composer = panel(v, "composer", PANEL_COMPOSER);
    v->right = panel(v, "right", PANEL_RIGHT);
    if (!v->root || !v->left || !v->center || !v->head || !v->tiles || !v->composer || !v->right) {
        tui_widget_free(v->root); tui_widget_free(v->left); tui_widget_free(v->center); tui_widget_free(v->head);
        tui_widget_free(v->tiles); tui_widget_free(v->composer); tui_widget_free(v->right);
        free(v);
        return NULL;
    }
    v->root->style = sty(ROLE(TEXT), ROLE(BASE), 0);
    v->center->style = sty(ROLE(TEXT), ROLE(BASE), 0);
    v->tiles->style = sty(ROLE(TEXT), ROLE(BASE), 0);
    v->head->fixed = 1;
    v->left->style = sty(ROLE(TEXT), ROLE(MANTLE), 0);
    v->right->style = sty(ROLE(TEXT), ROLE(CRUST), 0);
    tui_tiles_set_placeholder(v->tiles, "Здесь появятся сообщения, мысли модели и действия. n — новая задача, /session — выбрать задачу.");
    tui_widget_add(v->center, v->head);
    tui_widget_add(v->center, v->tiles);
    tui_widget_add(v->center, v->composer);
    tui_widget_add(v->root, v->left);
    tui_widget_add(v->root, v->center);
    tui_widget_add(v->root, v->right);
    v->plan_goal_row = v->plan_todo_row = -1;
    return v;
}

static void view_free(View *v) {
    if (!v) return;
    tui_widget_free(v->root);
    for (size_t i = 0; i < v->tab_count; ++i) free(v->tabs[i].content);
    free(v->map);
    free(v->pending);
    if (v->has_held) tui_event_free(&v->held);
    free(v);
}

int asgend_tui_init(AsgendTui *tui, const char *header) { return asgend_tui_init_with(tui, header, NULL); }

int asgend_tui_init_with(AsgendTui *tui, const char *header, const AsgendTuiOptions *options) {
    if (!tui) return -1;
    memset(tui, 0, sizeof(*tui));
    text_copy(tui->header, sizeof(tui->header), header ? header : "ASGEND");
    text_copy(tui->status, sizeof(tui->status), "Ожидание команды");
    tui->display_mode = ASGEND_TUI_DISPLAY_DYNAMIC;
    tui->focused_pane = 1;   /* chat has the keyboard focus */
    tui->follow_stream_tail = true;
    tui->preview_eof = true;
    tui->tile_capacity = 16;
    tui->tiles = calloc(tui->tile_capacity, sizeof(*tui->tiles));
    if (!tui->tiles) return -1;
    const char *mode = options && options->mode ? options->mode : getenv("ASGEND_TUI_MODE");
    tui->debug_mode = mode && strcmp(mode, "debug") == 0;
    View *v = view_new(tui);
    if (!v) return -1;
    tui->view = v;
    const char *renderer = getenv("ASGEND_TUI_RENDERER");
    if ((!renderer || !*renderer) && options) renderer = options->renderer;
    TuiOptions o;
    memset(&o, 0, sizeof(o));
    o.renderer = renderer && *renderer ? renderer : "auto";
    o.in_fd = o.out_fd = -1;
    o.gui_preferred = options && options->gui_preferred;
    o.cols = options && options->cols > 0 ? options->cols : 0;
    o.rows = options && options->rows > 0 ? options->rows : 0;
    o.title = "ASGEND";
    if (options && options->font_family && *options->font_family) o.font.family = options->font_family;
    if (options && options->font_size > 0) o.font.size_pt = options->font_size;
    /* Without a terminal or a display the model still works (tests, line mode). */
    char err[512] = "";
    v->backend = tui_backend_open(&o, err, sizeof(err));
    if (!v->backend) return 0;
    if (!strcmp(tui_backend_caps(v->backend)->name, "soft") && !(renderer && !strcmp(renderer, "soft"))) {
        tui_backend_close(v->backend);
        v->backend = NULL;
        return 0;
    }
    text_copy(tui->renderer, sizeof(tui->renderer), tui_backend_caps(v->backend)->name);
    v->app = tui_app_new(v->backend, draw_frame, v);
    if (!v->app || tui_app_start(v->app) != 0) {
        if (v->app) tui_app_free(v->app);
        v->app = NULL;
        tui_backend_close(v->backend);
        v->backend = NULL;
        return 0;
    }
    tui->active = true;
    asgend_tui_render(tui);
    return 1;
}

void asgend_tui_shutdown(AsgendTui *tui) {
    if (!tui) return;
    View *v = view_of(tui);
    if (v && v->app) {
        tui_app_invalidate(v->app);
        tui_app_flush(v->app, 1000);
        tui_app_stop(v->app);
        tui_app_free(v->app);
        v->app = NULL;
    }
    if (v && v->backend) tui_backend_close(v->backend);
    for (size_t i = 0; i < tui->tile_count; ++i) free(tui->tiles[i].body);
    free(tui->tiles);
    /* preview_content is owned by the active tab */
    view_free(v);
    memset(tui, 0, sizeof(*tui));
}

void asgend_tui_suspend(AsgendTui *tui) {
    View *v = view_of(tui);
    if (!tui || !tui->active || tui->suspended || !v || !v->app) return;
    tui_app_flush(v->app, 500);
    tui_app_suspend(v->app);
    tui->suspended = true;
}

void asgend_tui_resume(AsgendTui *tui) {
    View *v = view_of(tui);
    if (!tui || !tui->active || !tui->suspended || !v || !v->app) return;
    tui->suspended = false;
    tui_app_resume(v->app);
    tui_app_redraw_full(v->app);
}

const char *asgend_tui_renderer(const AsgendTui *tui) { return tui && tui->renderer[0] ? tui->renderer : "none"; }

bool asgend_tui_frame_stats(AsgendTui *tui, AsgendTuiFrameStats *out) {
    View *v = view_of(tui);
    if (!out || !v || !v->app) return false;
    TuiStats st = tui_app_stats(v->app);
    *out = (AsgendTuiFrameStats){st.frames, st.bytes, st.cells, st.fps, st.frame_ms_p50, st.frame_ms_p95, st.input_ms_p95};
    return true;
}

void asgend_tui_flush(AsgendTui *tui, int timeout_ms) {
    View *v = view_of(tui);
    if (v && v->app) tui_app_flush(v->app, timeout_ms);
}

void asgend_tui_set_debug(AsgendTui *tui, bool debug) {
    if (!tui) return;
    lock(tui);
    tui->debug_mode = debug;
    unlock(tui);
    asgend_tui_render(tui);
}

/* ---------------------------------------------------------------- model setters */

void asgend_tui_set_header(AsgendTui *tui, const char *header) {
    if (!tui) return;
    lock(tui);
    text_copy(tui->header, sizeof(tui->header), header);
    unlock(tui);
    View *v = view_of(tui);
    if (v && v->backend) {
        char title[200];
        (void)snprintf(title, sizeof(title), "ASGEND · %s", header ? header : "");
        tui_backend_set_title(v->backend, title);
    }
    asgend_tui_render(tui);
}

void asgend_tui_clear_tiles(AsgendTui *tui) {
    if (!tui) return;
    lock(tui);
    for (size_t i = 0; i < tui->tile_count; ++i) free(tui->tiles[i].body);
    tui->tile_count = 0;
    tui->selected_tile = 0;
    tui->scroll_offset = 0;
    tui->follow_stream_tail = true;
    tui->follow_stream_tail_pending = false;
    View *v = view_of(tui);
    if (v) { tui_tiles_follow(v->tiles, true); v->map_count = 0; }
    unlock(tui);
    asgend_tui_render(tui);
}

void asgend_tui_set_task(AsgendTui *tui, const char *task_id, const char *status) {
    if (!tui) return;
    lock(tui);
    text_copy(tui->task_id, sizeof(tui->task_id), task_id);
    text_copy(tui->status, sizeof(tui->status), status);
    unlock(tui);
    asgend_tui_render(tui);
}

void asgend_tui_set_tasks(AsgendTui *tui, const AsgendTuiTaskItem *tasks, size_t count) {
    if (!tui) return;
    lock(tui);
    if (count > ASGEND_TUI_ITEMS_MAX) count = ASGEND_TUI_ITEMS_MAX;
    if (tasks && count) memcpy(tui->tasks, tasks, count * sizeof(*tasks));
    tui->task_count = tasks ? count : 0;
    if (tui->selected_left_index >= tui->task_count + tui->todo_count) tui->selected_left_index = 0;
    tui_rebuild_task_filters(tui);
    unlock(tui);
    asgend_tui_render(tui);
}

void asgend_tui_set_welcome(AsgendTui *tui, bool enabled) {
    if (!tui) return;
    lock(tui);
    tui->welcome_screen = enabled;
    if (enabled) {
        tui->session_picker_active = false;
        tui->input_mode = false;
        tui->input_prompt[0] = '\0';
    }
    unlock(tui);
    asgend_tui_render(tui);
}

void asgend_tui_open_session_picker(AsgendTui *tui, const char *initial_query) {
    if (!tui) return;
    lock(tui);
    tui->session_picker_active = true;
    tui->session_query[0] = '\0';
    if (initial_query) text_copy(tui->session_query, sizeof(tui->session_query), initial_query);
    tui->session_selected = 0;
    tui->session_scroll_offset = 0;
    tui_rebuild_task_filters(tui);
    unlock(tui);
    asgend_tui_render(tui);
}

void asgend_tui_close_session_picker(AsgendTui *tui) {
    if (!tui) return;
    lock(tui);
    tui->session_picker_active = false;
    tui->focused_pane = 1;
    tui->session_query[0] = '\0';
    tui->session_selected = 0;
    tui->session_scroll_offset = 0;
    tui->session_cursor_row = 0;
    tui->session_cursor_col = 0;
    unlock(tui);
    asgend_tui_render(tui);
}

bool asgend_tui_session_picker_active(const AsgendTui *tui) { return tui && tui->session_picker_active; }
bool asgend_tui_welcome_active(const AsgendTui *tui) { return tui && tui->welcome_screen; }

bool asgend_tui_selected_session(AsgendTui *tui, AsgendTuiTaskItem *out) {
    if (!tui || !out) return false;
    lock(tui);
    size_t source_index = SIZE_MAX;
    if (tui->session_picker_active) {
        if (tui->session_selected < tui->session_filtered_count)
            source_index = tui->session_filtered_indices[tui->session_selected];
    } else if (tui->welcome_screen) {
        if (tui->selected_task < tui->welcome_filtered_count)
            source_index = tui->welcome_filtered_indices[tui->selected_task];
    }
    bool ok = source_index < tui->task_count;
    if (ok) *out = tui->tasks[source_index];
    unlock(tui);
    return ok;
}

bool asgend_tui_session_query_append(AsgendTui *tui, const char *text) {
    if (!tui || !tui->session_picker_active || !text || !*text) return false;
    lock(tui);
    size_t len = strlen(text), used = strlen(tui->session_query);
    bool ok = len + used < sizeof(tui->session_query);
    if (ok) {
        memcpy(tui->session_query + used, text, len + 1);
        tui_rebuild_task_filters(tui);
        tui->session_selected = 0;
        tui->session_scroll_offset = 0;
    }
    unlock(tui);
    if (ok) asgend_tui_render(tui);
    return ok;
}

void asgend_tui_session_query_backspace(AsgendTui *tui) {
    if (!tui || !tui->session_picker_active) return;
    lock(tui);
    size_t len = strlen(tui->session_query);
    if (len > 0) {
        do { --len; } while (len > 0 && (((unsigned char)tui->session_query[len] & 0xc0U) == 0x80U));
        tui->session_query[len] = '\0';
        tui_rebuild_task_filters(tui);
        tui->session_selected = 0;
        tui->session_scroll_offset = 0;
    }
    unlock(tui);
    asgend_tui_render(tui);
}

static int tui_file_item_compare(const void *left, const void *right) {
    const AsgendTuiFileItem *a = left;
    const AsgendTuiFileItem *b = right;
    /* directories first, then names case-insensitively, byte order as a tie-breaker */
    int a_rank = strcmp(a->kind, "directory") == 0 ? 0 : strcmp(a->kind, "file") == 0 ? 1 : 2;
    int b_rank = strcmp(b->kind, "directory") == 0 ? 0 : strcmp(b->kind, "file") == 0 ? 1 : 2;
    if (a_rank != b_rank) return a_rank - b_rank;
    int name_order = strcasecmp(a->path, b->path);
    if (name_order != 0) return name_order;
    return strcmp(a->path, b->path);
}

void asgend_tui_set_files(AsgendTui *tui, const AsgendTuiFileItem *files, size_t count) {
    if (!tui) return;
    lock(tui);
    if (count > ASGEND_TUI_ITEMS_MAX) count = ASGEND_TUI_ITEMS_MAX;
    if (files && count) memcpy(tui->files, files, count * sizeof(*files));
    if (files && count > 1) qsort(tui->files, count, sizeof(tui->files[0]), tui_file_item_compare);
    tui->file_count = files ? count : 0;
    if (tui->file_count == 0) {
        tui->selected_file_index = 0;
        tui->file_scroll_offset = 0;
    } else if (tui->selected_file_index >= tui->file_count) {
        tui->selected_file_index = tui->file_count - 1;
    }
    unlock(tui);
    asgend_tui_render(tui);
}

void asgend_tui_set_workspace_path(AsgendTui *tui, const char *path) {
    if (!tui) return;
    char normalized[ASGEND_TUI_PATH_MAX];
    text_copy(normalized, sizeof(normalized), path);
    while (normalized[0] == '.' && normalized[1] == '/') memmove(normalized, normalized + 2, strlen(normalized + 2) + 1);
    while (normalized[0] == '/') memmove(normalized, normalized + 1, strlen(normalized + 1) + 1);
    lock(tui);
    bool same = strcmp(tui->workspace_path, normalized) == 0;
    if (!same) {
        text_copy(tui->workspace_path, sizeof(tui->workspace_path), normalized);
        tui->selected_file_index = 0;
        tui->file_scroll_offset = 0;
    }
    unlock(tui);
    if (same) return;
    asgend_tui_close_file_preview(tui);
    asgend_tui_render(tui);
}

const char *asgend_tui_workspace_path(const AsgendTui *tui) { return tui ? tui->workspace_path : ""; }

void asgend_tui_set_project_path(AsgendTui *tui, const char *path) {
    if (!tui) return;
    lock(tui);
    text_copy(tui->project_path, sizeof(tui->project_path), path);
    unlock(tui);
    asgend_tui_render(tui);
}

void asgend_tui_set_mcp_servers(AsgendTui *tui, const AsgendTuiMcpItem *items, size_t count) {
    if (!tui) return;
    lock(tui);
    if (count > ASGEND_TUI_MCP_MAX) count = ASGEND_TUI_MCP_MAX;
    if (items && count) memcpy(tui->mcp_servers, items, count * sizeof(*items));
    tui->mcp_server_count = items ? count : 0;
    unlock(tui);
    asgend_tui_render(tui);
}

/* ---------------------------------------------------------------- input line */

void asgend_tui_input_begin(AsgendTui *tui) {
    if (!tui) return;
    lock(tui);
    tui->input_mode = true;
    tui->input_length = strlen(tui->input_line);
    tui->focused_pane = 1;
    unlock(tui);
    asgend_tui_render(tui);
}

void asgend_tui_input_cancel(AsgendTui *tui) {
    if (!tui) return;
    lock(tui);
    tui->input_mode = false;
    tui->input_length = 0;
    tui->input_line[0] = '\0';
    unlock(tui);
    asgend_tui_render(tui);
}

bool asgend_tui_input_append(AsgendTui *tui, const char *text) {
    if (!tui || !text || !tui->input_mode) return false;
    size_t length = strlen(text);
    if (length == 0 || tui->input_length + length >= sizeof(tui->input_line)) return false;
    lock(tui);
    memcpy(tui->input_line + tui->input_length, text, length);
    tui->input_length += length;
    tui->input_line[tui->input_length] = '\0';
    unlock(tui);
    asgend_tui_render(tui);
    return true;
}

void asgend_tui_input_backspace(AsgendTui *tui) {
    if (!tui || !tui->input_mode || tui->input_length == 0) return;
    lock(tui);
    do {
        --tui->input_length;
    } while (tui->input_length > 0 && (((unsigned char)tui->input_line[tui->input_length] & 0xC0U) == 0x80U));
    tui->input_line[tui->input_length] = '\0';
    unlock(tui);
    asgend_tui_render(tui);
}

char *asgend_tui_input_take(AsgendTui *tui) {
    if (!tui) return NULL;
    lock(tui);
    char *copy = strdup(tui->input_line);
    tui->input_mode = false;
    tui->input_length = 0;
    tui->input_line[0] = '\0';
    tui->input_prompt[0] = '\0';
    unlock(tui);
    asgend_tui_render(tui);
    return copy;
}

/* ---------------------------------------------------------------- question */

void asgend_tui_set_question(AsgendTui *tui, const char *question, const char *const *options, size_t option_count) {
    if (!tui) return;
    lock(tui);
    text_copy(tui->question_text, sizeof(tui->question_text), question ? question : "Агенту нужна дополнительная информация.");
    if (option_count > ASGEND_TUI_QUESTION_OPTIONS_MAX) option_count = ASGEND_TUI_QUESTION_OPTIONS_MAX;
    tui->question_option_count = option_count;
    tui->question_selected = 0;
    for (size_t i = 0; i < option_count; ++i)
        text_copy(tui->question_options[i], sizeof(tui->question_options[i]), options ? options[i] : "");
    tui->question_active = true;
    tui->focused_pane = 1;
    tui->input_mode = option_count == 0;
    tui->input_prompt[0] = '\0';
    tui->input_length = 0;
    tui->input_line[0] = '\0';
    unlock(tui);
    asgend_tui_render(tui);
}

void asgend_tui_set_question_title(AsgendTui *tui, const char *title) {
    if (!tui) return;
    lock(tui);
    text_copy(tui->question_title, sizeof(tui->question_title), title ? title : "Уточнение от модели");
    unlock(tui);
    asgend_tui_render(tui);
}

void asgend_tui_clear_question(AsgendTui *tui) {
    if (!tui) return;
    lock(tui);
    tui->question_active = false;
    tui->question_text[0] = '\0';
    tui->question_title[0] = '\0';
    tui->question_option_count = 0;
    tui->question_selected = 0;
    unlock(tui);
    asgend_tui_render(tui);
}

const char *asgend_tui_question_answer(const AsgendTui *tui) {
    if (!tui || !tui->question_active) return "";
    if (tui->question_option_count > 0 && tui->question_selected < tui->question_option_count)
        return tui->question_options[tui->question_selected];
    return tui->input_line;
}

/* ---------------------------------------------------------------- files / preview */

bool asgend_tui_selected_file(AsgendTui *tui, AsgendTuiFileItem *out) {
    if (!tui || !out || tui->selected_file_index >= tui->file_count) return false;
    lock(tui);
    const AsgendTuiFileItem *file = &tui->files[tui->selected_file_index];
    memset(out, 0, sizeof(*out));
    bool ok = true;
    if (tui->workspace_path[0]) {
        int n = snprintf(out->path, sizeof(out->path), "%s/%s", tui->workspace_path, file->path);
        ok = n >= 0 && (size_t)n < sizeof(out->path);
    } else {
        text_copy(out->path, sizeof(out->path), file->path);
    }
    text_copy(out->kind, sizeof(out->kind), file->kind);
    out->size = file->size;
    unlock(tui);
    return ok && out->path[0] != '\0';
}

bool asgend_tui_enter_selected_directory(AsgendTui *tui) {
    if (!tui || tui->selected_file_index >= tui->file_count) return false;
    const AsgendTuiFileItem *file = &tui->files[tui->selected_file_index];
    if (strcmp(file->kind, "directory") != 0 || !file->path[0] || strcmp(file->path, ".") == 0 ||
        strcmp(file->path, "..") == 0 || strchr(file->path, '/'))
        return false;
    char next_path[ASGEND_TUI_PATH_MAX];
    int n = tui->workspace_path[0] ? snprintf(next_path, sizeof(next_path), "%s/%s", tui->workspace_path, file->path)
                                   : snprintf(next_path, sizeof(next_path), "%s", file->path);
    if (n < 0 || (size_t)n >= sizeof(next_path)) return false;
    asgend_tui_set_workspace_path(tui, next_path);
    return true;
}

bool asgend_tui_parent_directory(AsgendTui *tui) {
    if (!tui || !tui->workspace_path[0]) return false;
    char parent[ASGEND_TUI_PATH_MAX];
    text_copy(parent, sizeof(parent), tui->workspace_path);
    char *slash = strrchr(parent, '/');
    if (slash) *slash = '\0';
    else parent[0] = '\0';
    asgend_tui_set_workspace_path(tui, parent);
    return true;
}

static void preview_store(AsgendTui *tui, const char *path, char *copy, size_t length, int64_t file_size,
                          int64_t chunk_offset, int64_t next_offset, bool eof, bool start_at_end) {
    View *v = view_of(tui);
    PreviewTab *t = tab_open(v, path && *path ? path : "(файл)");
    free(t->content);
    t->content = copy;
    t->length = length;
    t->file_size = file_size;
    t->chunk_offset = chunk_offset;
    t->next_offset = next_offset;
    t->eof = eof;
    t->no_wrap = false;
    t->hoffset = 0;
    t->line_offset = 0;
    t->scroll_to_end = start_at_end;
    v->search_active = false;
    tab_load_state(v);
    tui->right_pane_goals = false;
    tui->focused_pane = 2;
    if (start_at_end) {
        /* also resolvable without a frame (model-only use) */
        int columns;
        size_t visible;
        preview_geometry(tui, &columns, &visible);
        size_t lines = preview_visual_lines(copy, length, columns, false);
        tui->preview_line_offset = lines > visible ? lines - visible : 0;
        t->line_offset = tui->preview_line_offset;
    }
}

void asgend_tui_show_file_preview(AsgendTui *tui, const char *path, const char *content) {
    if (!tui || !view_of(tui)) return;
    const char *text = content ? content : "";
    size_t length = strlen(text);
    bool truncated = length > TUI_BODY_MAX - 1;
    if (truncated) length = TUI_BODY_MAX - 1;
    char *copy = malloc(length + (truncated ? 48U : 1U));
    if (!copy) return;
    memcpy(copy, text, length);
    copy[length] = '\0';
    if (truncated) (void)snprintf(copy + length, 48U, "\n\n[предпросмотр урезан]");
    size_t stored = strlen(copy);
    lock(tui);
    preview_store(tui, path, copy, stored, (int64_t)stored, 0, (int64_t)stored, true, false);
    unlock(tui);
    asgend_tui_render(tui);
}

void asgend_tui_show_file_preview_chunk(AsgendTui *tui, const char *path, const char *content, int64_t file_size,
                                        int64_t chunk_offset, int64_t next_offset, bool eof, bool start_at_end) {
    if (!tui || !view_of(tui)) return;
    char *copy = strdup(content ? content : "");
    if (!copy) return;
    lock(tui);
    preview_store(tui, path, copy, strlen(copy), file_size, chunk_offset, next_offset, eof, start_at_end);
    unlock(tui);
    asgend_tui_render(tui);
}

void asgend_tui_close_file_preview(AsgendTui *tui) {
    View *v = view_of(tui);
    if (!tui || !v || !tui->preview_content) return;
    lock(tui);
    /* the CLI's "close preview" returns to the plan tab; other tabs stay open */
    if (active_preview(v)) {
        tab_close(v, v->active_tab);
        tab_activate(v, 0);
    }
    unlock(tui);
    asgend_tui_render(tui);
}

int asgend_tui_preview_stream_action(AsgendTui *tui) {
    if (!tui || !tui->preview_content) return 0;
    lock(tui);
    int direction = tui->preview_scroll_direction;
    tui->preview_scroll_direction = 0;
    int action = 0;
    if (direction < 0 && tui->preview_chunk_offset > 0 && tui->preview_line_offset == 0) action = -1;
    else if (direction > 0 && !tui->preview_eof) {
        int columns;
        size_t visible;
        preview_geometry(tui, &columns, &visible);
        size_t lines = preview_visual_lines(tui->preview_content, tui->preview_length, columns, tui->preview_no_wrap);
        if (tui->preview_line_offset + visible >= lines) action = 1;
    }
    unlock(tui);
    return action;
}

void asgend_tui_set_plan(AsgendTui *tui, const AsgendTuiPlanItem *items, size_t count) {
    if (!tui) return;
    lock(tui);
    tui->todo_count = 0;
    tui->goal_count = 0;
    for (size_t i = 0; items && i < count; ++i) {
        if (strcmp(items[i].kind, "goal") == 0) {
            if (tui->goal_count < ASGEND_TUI_ITEMS_MAX) tui->goals[tui->goal_count++] = items[i];
        } else if (tui->todo_count < ASGEND_TUI_ITEMS_MAX) {
            tui->todos[tui->todo_count++] = items[i];
        }
    }
    size_t focused_count = tui->selected_plan_is_goal ? tui->goal_count : tui->todo_count;
    if (focused_count == 0) {
        tui->selected_plan = 0;
        tui->selected_plan_is_goal = false;
    } else if (tui->selected_plan >= focused_count) {
        tui->selected_plan = 0;
    }
    if (tui->selected_left_index >= tui->task_count + tui->todo_count) tui->selected_left_index = tui->task_count;
    unlock(tui);
    asgend_tui_render(tui);
}

/* ---------------------------------------------------------------- tiles */

static const char TUI_BODY_TRUNCATION_PREFIX[] = "[… начало вывода скрыто из-за лимита …]\n";

static size_t tui_utf8_suffix_start(const char *text, size_t length, size_t start) {
    if (start > length) start = length;
    while (start < length && (((unsigned char)text[start]) & 0xC0U) == 0x80U) ++start;
    return start;
}

static char *tui_body_copy_limited(const char *body, bool *truncated) {
    const char *source = body ? body : "";
    size_t length = strlen(source);
    if (length <= TUI_BODY_MAX) {
        *truncated = false;
        return strdup(source);
    }
    size_t marker_size = sizeof(TUI_BODY_TRUNCATION_PREFIX) - 1;
    size_t budget = TUI_BODY_MAX - marker_size;
    size_t start = tui_utf8_suffix_start(source, length, length - budget);
    size_t tail_size = length - start;
    char *copy = malloc(marker_size + tail_size + 1);
    if (!copy) return NULL;
    memcpy(copy, TUI_BODY_TRUNCATION_PREFIX, marker_size);
    memcpy(copy + marker_size, source + start, tail_size);
    copy[marker_size + tail_size] = '\0';
    *truncated = true;
    return copy;
}

/* Appends a fragment; past the limit keeps recent context plus the newest
 * fragment behind an explicit marker (never silently truncated). */
static char *tui_body_append_limited(char *old_body, size_t old_size, const char *fragment, bool *truncated) {
    const char *new_text = fragment ? fragment : "";
    size_t new_size = strlen(new_text);
    if (old_size <= TUI_BODY_MAX && new_size <= TUI_BODY_MAX - old_size) {
        char *copy = realloc(old_body, old_size + new_size + 1);
        if (!copy) return NULL;
        memcpy(copy + old_size, new_text, new_size + 1);
        *truncated = false;
        return copy;
    }
    size_t marker_size = sizeof(TUI_BODY_TRUNCATION_PREFIX) - 1;
    size_t budget = TUI_BODY_MAX - marker_size;
    size_t new_keep = new_size < (budget * 2U) / 3U ? new_size : (budget * 2U) / 3U;
    size_t new_start = tui_utf8_suffix_start(new_text, new_size, new_size - new_keep);
    new_keep = new_size - new_start;
    size_t old_keep_budget = budget > new_keep ? budget - new_keep : 0;
    size_t old_start = old_size > old_keep_budget ? old_size - old_keep_budget : 0;
    old_start = tui_utf8_suffix_start(old_body, old_size, old_start);
    size_t old_keep = old_size - old_start;
    char *copy = malloc(marker_size + old_keep + new_keep + 1);
    if (!copy) return NULL;
    memcpy(copy, TUI_BODY_TRUNCATION_PREFIX, marker_size);
    memcpy(copy + marker_size, old_body + old_start, old_keep);
    memcpy(copy + marker_size + old_keep, new_text + new_start, new_keep);
    copy[marker_size + old_keep + new_keep] = '\0';
    free(old_body);
    *truncated = true;
    return copy;
}

static int upsert_locked(AsgendTui *tui, const char *key, AsgendTuiTileKind kind, const char *title, const char *body,
                         bool append, bool streaming, bool expanded) {
    int found = tile_find(tui, key);
    AsgendTuiTile *tile = NULL;
    if (found < 0 && streaming && tui->display_mode == ASGEND_TUI_DISPLAY_DYNAMIC) {
        /* dynamic mode: a new stream collapses finished non-chat tiles (and older chat on a new chat stream) */
        for (size_t i = 0; i < tui->tile_count; ++i) {
            if (!tui->tiles[i].streaming && tui->tiles[i].kind != ASGEND_TUI_TILE_CHAT) tui->tiles[i].expanded = false;
            if (kind == ASGEND_TUI_TILE_CHAT && tui->tiles[i].kind == ASGEND_TUI_TILE_CHAT) tui->tiles[i].expanded = false;
        }
    }
    if (found >= 0) {
        tile = &tui->tiles[found];
    } else {
        if (tui->tile_count >= TUI_MAX_TILES) {
            size_t victim = SIZE_MAX;
            /* evict completed non-chat tiles first, never an active stream */
            for (size_t i = 0; i < tui->tile_count && victim == SIZE_MAX; ++i)
                if (!tui->tiles[i].streaming && tui->tiles[i].kind != ASGEND_TUI_TILE_CHAT) victim = i;
            for (size_t i = 0; i < tui->tile_count && victim == SIZE_MAX; ++i)
                if (!tui->tiles[i].streaming) victim = i;
            if (victim == SIZE_MAX) {
                tui->history_truncated = true;
                ++tui->dropped_tile_count;
                return -1;
            }
            free(tui->tiles[victim].body);
            memmove(tui->tiles + victim, tui->tiles + victim + 1, (tui->tile_count - victim - 1) * sizeof(*tui->tiles));
            --tui->tile_count;
            memset(&tui->tiles[tui->tile_count], 0, sizeof(*tui->tiles));
            if (tui->selected_tile > victim) --tui->selected_tile;
            else if (tui->selected_tile == victim && tui->selected_tile >= tui->tile_count)
                tui->selected_tile = tui->tile_count ? tui->tile_count - 1 : 0;
            tui->history_truncated = true;
            ++tui->dropped_tile_count;
        }
        if (tui->tile_count == tui->tile_capacity) {
            size_t next_capacity = tui->tile_capacity * 2;
            AsgendTuiTile *next = realloc(tui->tiles, next_capacity * sizeof(*next));
            if (!next) return -1;
            memset(next + tui->tile_capacity, 0, (next_capacity - tui->tile_capacity) * sizeof(*next));
            tui->tiles = next;
            tui->tile_capacity = next_capacity;
        }
        tile = &tui->tiles[tui->tile_count++];
        memset(tile, 0, sizeof(*tile));
        text_copy(tile->key, sizeof(tile->key), key);
        tile->sequence = ++tui->next_sequence;
        tile->expanded = expanded;
    }
    tile->kind = kind;
    text_copy(tile->title, sizeof(tile->title), title);
    if (!append || !tile->body) {
        bool truncated = false;
        char *copy = tui_body_copy_limited(body, &truncated);
        if (!copy) return -1;
        free(tile->body);
        tile->body = copy;
        tile->body_truncated = truncated;
        tile->bytes = strlen(copy);
    } else if (body && *body && !tile->body_truncated) {
        bool truncated = false;
        char *next = tui_body_append_limited(tile->body, tile->bytes, body, &truncated);
        if (!next) return -1;
        tile->body = next;
        tile->body_truncated = truncated;
        tile->bytes = strlen(next);
    }
    tile->streaming = streaming;
    if (tui->display_mode == ASGEND_TUI_DISPLAY_ALL_EXPANDED) tile->expanded = true;
    else if (tui->display_mode == ASGEND_TUI_DISPLAY_ALL_COLLAPSED) tile->expanded = false;
    else if (tile->kind != ASGEND_TUI_TILE_CHAT && !streaming) tile->expanded = false;
    if (streaming && tui->display_mode == ASGEND_TUI_DISPLAY_DYNAMIC && tui->follow_stream_tail) {
        tui->selected_tile = (size_t)(tile - tui->tiles);
        tui->follow_stream_tail_pending = true;
        View *v = view_of(tui);
        if (tui->render_defer_depth == 0 && v) {
            tui_tiles_follow(v->tiles, true);
            tui->follow_stream_tail_pending = false;
        }
    }
    return 0;
}

int asgend_tui_upsert_tile(AsgendTui *tui, const char *key, AsgendTuiTileKind kind, const char *title,
                           const char *body, bool append, bool streaming, bool expanded) {
    if (!tui || !key || !*key) return -1;
    lock(tui);
    int rc = upsert_locked(tui, key, kind, title, body, append, streaming, expanded);
    unlock(tui);
    asgend_tui_render(tui);
    return rc;
}

void asgend_tui_set_display_mode(AsgendTui *tui, AsgendTuiDisplayMode mode) {
    if (!tui) return;
    lock(tui);
    tui->display_mode = mode;
    for (size_t i = 0; i < tui->tile_count; ++i) {
        if (mode == ASGEND_TUI_DISPLAY_ALL_EXPANDED) tui->tiles[i].expanded = true;
        else if (mode == ASGEND_TUI_DISPLAY_ALL_COLLAPSED) tui->tiles[i].expanded = false;
        else if (!tui->tiles[i].streaming && tui->tiles[i].kind != ASGEND_TUI_TILE_CHAT) tui->tiles[i].expanded = false;
    }
    unlock(tui);
    asgend_tui_render(tui);
}

void asgend_tui_toggle_selected(AsgendTui *tui) {
    if (!tui || tui->tile_count == 0) return;
    lock(tui);
    if (tui->selected_tile >= tui->tile_count) tui->selected_tile = tui->tile_count - 1;
    tui->tiles[tui->selected_tile].expanded = !tui->tiles[tui->selected_tile].expanded;
    unlock(tui);
    asgend_tui_render(tui);
}

/* ---------------------------------------------------------------- navigation */

static void move_selection(AsgendTui *tui, int direction) {
    View *v = view_of(tui);
    if (tui->session_picker_active) {
        if (direction < 0 && tui->session_selected > 0) --tui->session_selected;
        else if (direction > 0 && tui->session_selected + 1 < tui->session_filtered_count) ++tui->session_selected;
        return;
    }
    if (tui->welcome_screen) {
        if (direction < 0 && tui->selected_task > 0) --tui->selected_task;
        else if (direction > 0 && tui->selected_task + 1 < tui->welcome_filtered_count) ++tui->selected_task;
        return;
    }
    if (tui->question_active && tui->question_option_count > 0) {
        if (direction < 0 && tui->question_selected > 0) --tui->question_selected;
        else if (direction > 0 && tui->question_selected + 1 < tui->question_option_count) ++tui->question_selected;
        return;
    }
    if (tui->focused_pane == 0 && tui->file_count > 0) {
        if (direction < 0 && tui->selected_file_index > 0) --tui->selected_file_index;
        else if (direction > 0 && tui->selected_file_index + 1 < tui->file_count) ++tui->selected_file_index;
    } else if (tui->focused_pane == 2 && tui->preview_content) {
        tui->preview_scroll_direction = direction;
        if (direction < 0) tui->preview_line_offset = tui->preview_line_offset > 3 ? tui->preview_line_offset - 3 : 0;
        else tui->preview_line_offset += 3;
    } else if (tui->focused_pane == 2) {
        size_t count = tui->selected_plan_is_goal ? tui->goal_count : tui->todo_count;
        if (direction > 0 && tui->selected_plan_is_goal && tui->selected_plan + 1 >= count && tui->todo_count > 0) {
            tui->selected_plan_is_goal = false;
            tui->selected_plan = 0;
        } else if (direction < 0 && !tui->selected_plan_is_goal && tui->selected_plan == 0 && tui->goal_count > 0) {
            tui->selected_plan_is_goal = true;
            tui->selected_plan = tui->goal_count - 1;
        } else if (count > 0) {
            if (direction < 0 && tui->selected_plan > 0) --tui->selected_plan;
            else if (direction > 0 && tui->selected_plan + 1 < count) ++tui->selected_plan;
        } else if (tui->selected_plan_is_goal && tui->todo_count > 0) {
            tui->selected_plan_is_goal = false; tui->selected_plan = 0;
        } else if (!tui->selected_plan_is_goal && tui->goal_count > 0) {
            tui->selected_plan_is_goal = true; tui->selected_plan = 0;
        }
    } else if (tui->focused_pane == 1 && tui->tile_count > 0 && v) {
        rebuild_map(v);
        size_t at = map_index_of(v, tui->selected_tile);
        if (at == SIZE_MAX) at = v->map_count ? v->map_count - 1 : 0;
        if (direction < 0 && at > 0) --at;
        else if (direction > 0 && at + 1 < v->map_count) ++at;
        if (at < v->map_count) {
            tui->selected_tile = v->map[at];
            tui_tiles_reveal(v->tiles, at);
            tui->follow_stream_tail = at + 1 >= v->map_count;
        }
    }
}

static void cycle_focus(AsgendTui *tui, int direction) {
    int next = tui->focused_pane;
    for (int attempts = 0; attempts < 3; ++attempts) {
        next = (next + (direction < 0 ? 2 : 1)) % 3;
        if ((next == 0 && tui->left_width > 0) || next == 1 || (next == 2 && tui->right_width > 0)) break;
    }
    tui->focused_pane = next;
}

/* Preview search: jumps to the next line containing the query. */
static void search_next(View *v) {
    AsgendTui *tui = v->tui;
    if (!tui->preview_content || !v->search[0]) return;
    int columns = v->preview_columns > 0 ? v->preview_columns : 40;
    const char *body = tui->preview_content;
    size_t length = tui->preview_length, qlen = strlen(v->search);
    size_t visual = 0, pos = 0;
    size_t first_match = SIZE_MAX;
    while (pos < length) {
        const char *nl = memchr(body + pos, '\n', length - pos);
        size_t end = nl ? (size_t)(nl - body) : length;
        bool hit = false;
        for (size_t i = pos; i + qlen <= end && !hit; ++i) hit = strncasecmp(body + i, v->search, qlen) == 0;
        if (hit) {
            if (first_match == SIZE_MAX) first_match = visual;
            if (visual > tui->preview_line_offset) { tui->preview_line_offset = visual; return; }
        }
        size_t pieces = tui->preview_no_wrap || end == pos ? 1 : tui_wrap(body + pos, end - pos, columns, NULL, 0);
        visual += pieces ? pieces : 1;
        pos = end + 1;
    }
    if (first_match != SIZE_MAX) tui->preview_line_offset = first_match;   /* wrap around */
}

/* ---------------------------------------------------------------- input */

static void pending_push(View *v, const char *bytes, size_t n) {
    if (v->pending_pos == v->pending_length) v->pending_pos = v->pending_length = 0;
    if (v->pending_length + n > v->pending_capacity) {
        size_t cap = v->pending_capacity ? v->pending_capacity : 64;
        while (cap < v->pending_length + n) cap *= 2;
        unsigned char *next = realloc(v->pending, cap);
        if (!next) return;
        v->pending = next;
        v->pending_capacity = cap;
    }
    memcpy(v->pending + v->pending_length, bytes, n);
    v->pending_length += n;
}

static int pending_pop(View *v) {
    if (v->pending_pos >= v->pending_length) return 0;
    return v->pending[v->pending_pos++];
}

static int deliver_text(View *v, uint32_t cp) {
    char utf8[4];
    size_t n = tui_utf8_encode(cp, utf8);
    if (n == 0) return 0;
    if (n == 1) return (unsigned char)utf8[0];
    pending_push(v, utf8 + 1, n - 1);
    return (unsigned char)utf8[0];
}

static int handle_mouse(View *v, const TuiEvent *e) {
    AsgendTui *tui = v->tui;
    if (tui->width < TUI_MIN_WIDTH || tui->height < TUI_MIN_HEIGHT) return 0;
    if (e->action == TUI_MOUSE_MOVE || e->action == TUI_MOUSE_RELEASE) return 0;
    int dir = e->action == TUI_MOUSE_WHEEL_UP ? -1 : e->action == TUI_MOUSE_WHEEL_DOWN ? 1 : 0;
    if (tui->session_picker_active) {
        if (dir) move_selection(tui, dir);
        else if (e->action == TUI_MOUSE_PRESS && tui_rect_contains(v->session_list, e->x, e->y)) {
            size_t index = tui->session_scroll_offset + (size_t)((e->y - v->session_list.y) / 2);
            if (index < tui->session_filtered_count) tui->session_selected = index;
        }
        return ASGEND_TUI_KEY_MOUSE;
    }
    if (tui->welcome_screen && tui->right_width > 0 && tui_rect_contains(v->right->rect, e->x, e->y)) {
        (void)right_event(v, v->right, e);
        return ASGEND_TUI_KEY_MOUSE;
    }
    if (tui->welcome_screen) {
        if (dir) move_selection(tui, dir);
        else if (e->action == TUI_MOUSE_PRESS && tui_rect_contains(v->welcome_list, e->x, e->y)) {
            size_t index = tui->welcome_scroll_offset + (size_t)((e->y - v->welcome_list.y) / 2);
            if (index < tui->welcome_filtered_count) tui->selected_task = index;
        }
        return ASGEND_TUI_KEY_MOUSE;
    }
    if (tui->question_active && tui->question_option_count > 0) {
        if (dir) { move_selection(tui, dir); return ASGEND_TUI_KEY_MOUSE; }
        if (e->action == TUI_MOUSE_PRESS && tui_rect_contains(v->question_list, e->x, e->y)) {
            size_t index = (size_t)(e->y - v->question_list.y);
            if (index < tui->question_option_count) tui->question_selected = index;
            return ASGEND_TUI_KEY_MOUSE;
        }
    }
    if (e->action == TUI_MOUSE_PRESS || dir) {
        if (tui_rect_contains(v->left->rect, e->x, e->y) && !v->left->hidden) tui->focused_pane = 0;
        else if (tui_rect_contains(v->right->rect, e->x, e->y) && !v->right->hidden) tui->focused_pane = 2;
        else tui->focused_pane = 1;
    }
    rebuild_map(v);
    (void)tui_widget_dispatch(v->root, e);
    tui->follow_stream_tail = tui_tiles_following(v->tiles);
    return ASGEND_TUI_KEY_MOUSE;
}

static int handle_key(View *v, const TuiEvent *e) {
    AsgendTui *tui = v->tui;
    uint32_t key = e->key;
    bool ctrl = (e->mods & TUI_MOD_CTRL) != 0;
    /* preview search owns the keyboard while open */
    if (v->search_active) {
        if (key == TUI_KEY_ESCAPE) { v->search_active = false; v->search[0] = '\0'; }
        else if (key == TUI_KEY_ENTER) search_next(v);
        else if (key == TUI_KEY_BACKSPACE) {
            size_t len = strlen(v->search);
            while (len > 0 && (((unsigned char)v->search[--len]) & 0xC0U) == 0x80U) {}
            v->search[len] = '\0';
        } else if (key >= 0x20 && key < 0x110000 && !ctrl) {
            char utf8[4];
            size_t n = tui_utf8_encode(key, utf8), len = strlen(v->search);
            if (n && len + n < sizeof(v->search)) { memcpy(v->search + len, utf8, n); v->search[len + n] = '\0'; }
            search_next(v);
        }
        return ASGEND_TUI_KEY_NAVIGATION;
    }
    if (ctrl && (key == 'l' || key == 'L')) {
        if (v->app) tui_app_redraw_full(v->app);
        return ASGEND_TUI_KEY_NAVIGATION;
    }
    if (ctrl && (key == 'f' || key == 'F') && tui->preview_content && !tui->input_mode) {
        tui->focused_pane = 2;
        v->search_active = true;
        v->search[0] = '\0';
        return ASGEND_TUI_KEY_NAVIGATION;
    }
    if (ctrl && (key == TUI_KEY_PAGE_UP || key == TUI_KEY_PAGE_DOWN)) {
        size_t n = v->tab_count + 1;
        tab_activate(v, key == TUI_KEY_PAGE_UP ? (v->active_tab + n - 1) % n : (v->active_tab + 1) % n);
        if (tui->right_width > 0) tui->focused_pane = 2;
        return ASGEND_TUI_KEY_NAVIGATION;
    }
    bool text_entry = tui->session_picker_active || tui->input_mode;
    switch (key) {
    case TUI_KEY_ENTER:
        if (e->mods & (TUI_MOD_SHIFT | TUI_MOD_ALT)) return text_entry ? ' ' : 0;
        return '\n';
    case TUI_KEY_ESCAPE: return ASGEND_TUI_KEY_ESCAPE;
    case TUI_KEY_BACKSPACE: return 127;
    case TUI_KEY_TAB:
    case TUI_KEY_BACKTAB:
        if (tui->session_picker_active) return '\t';
        cycle_focus(tui, key == TUI_KEY_BACKTAB ? -1 : 1);
        if (tui->focused_pane == 2) tui->right_pane_goals = !active_preview(v);
        return '\t';
    case TUI_KEY_UP: move_selection(tui, -1); return ASGEND_TUI_KEY_NAVIGATION;
    case TUI_KEY_DOWN: move_selection(tui, 1); return ASGEND_TUI_KEY_NAVIGATION;
    case TUI_KEY_LEFT:
    case TUI_KEY_RIGHT:
        if (tui->focused_pane == 2 && tui->preview_content && !text_entry) {
            tui->preview_no_wrap = true;
            if (key == TUI_KEY_LEFT) tui->preview_horizontal_offset = tui->preview_horizontal_offset > 4 ? tui->preview_horizontal_offset - 4 : 0;
            else tui->preview_horizontal_offset += 4;
        }
        return ASGEND_TUI_KEY_NAVIGATION;
    case TUI_KEY_PAGE_UP:
    case TUI_KEY_PAGE_DOWN: {
        int dir = key == TUI_KEY_PAGE_UP ? -1 : 1;
        if (tui->focused_pane == 2 && tui->preview_content) {
            size_t page = v->preview_rows > 2 ? (size_t)v->preview_rows - 2 : 1;
            tui->preview_scroll_direction = dir;
            if (dir < 0) tui->preview_line_offset = tui->preview_line_offset > page ? tui->preview_line_offset - page : 0;
            else tui->preview_line_offset += page;
        } else if (tui->focused_pane == 1) {
            int page = v->tiles->rect.h > 2 ? v->tiles->rect.h - 2 : 1;
            tui_tiles_scroll_by(v->tiles, dir * page);
            tui->follow_stream_tail = tui_tiles_following(v->tiles);
        } else {
            for (int i = 0; i < 10; ++i) move_selection(tui, dir);
        }
        return dir < 0 ? ASGEND_TUI_KEY_PAGE_UP : ASGEND_TUI_KEY_PAGE_DOWN;
    }
    case TUI_KEY_HOME:
    case TUI_KEY_END:
        if (tui->focused_pane == 1 && !text_entry) {
            TuiEvent forward = *e;
            (void)v->tiles->cls->event(v->tiles, &forward);
            tui->follow_stream_tail = tui_tiles_following(v->tiles);
        } else if (tui->focused_pane == 2 && tui->preview_content && !text_entry) {
            tui->preview_line_offset = key == TUI_KEY_HOME ? 0 : SIZE_MAX / 2;
            tui->preview_scroll_direction = key == TUI_KEY_HOME ? -1 : 1;
        }
        return ASGEND_TUI_KEY_NAVIGATION;
    case TUI_KEY_DELETE: return text_entry ? 127 : 0;
    default: break;
    }
    if (key >= TUI_KEY_ENTER) return 0;   /* F-keys and other specials */
    if (ctrl || (e->mods & TUI_MOD_ALT)) return 0;
    if (text_entry) return deliver_text(v, key);
    /* view commands (also returned to the CLI) */
    switch (key) {
    case 'p': case 'P':
        if (tui->focused_pane == 2) tab_activate(v, 0);
        tui->right_pane_goals = true;
        return (int)key;
    case 'x': case 'X':
        if (tui->focused_pane == 2 && active_preview(v)) { tab_close(v, v->active_tab); return ASGEND_TUI_KEY_NAVIGATION; }
        return (int)key;
    case '*':
        if (active_preview(v)) v->tabs[v->active_tab - 1].pinned = !v->tabs[v->active_tab - 1].pinned;
        return ASGEND_TUI_KEY_NAVIGATION;
    case '[': case ']': {
        size_t n = v->tab_count + 1;
        tab_activate(v, key == '[' ? (v->active_tab + n - 1) % n : (v->active_tab + 1) % n);
        return ASGEND_TUI_KEY_NAVIGATION;
    }
    default: break;
    }
    if (key == '1' || key == '2' || key == '3') {
        AsgendTuiDisplayMode mode = key == '1' ? ASGEND_TUI_DISPLAY_ALL_EXPANDED : key == '2' ? ASGEND_TUI_DISPLAY_ALL_COLLAPSED
                                                                                         : ASGEND_TUI_DISPLAY_DYNAMIC;
        tui->display_mode = mode;
        for (size_t i = 0; i < tui->tile_count; ++i) {
            if (mode == ASGEND_TUI_DISPLAY_ALL_EXPANDED) tui->tiles[i].expanded = true;
            else if (mode == ASGEND_TUI_DISPLAY_ALL_COLLAPSED) tui->tiles[i].expanded = false;
            else if (!tui->tiles[i].streaming && tui->tiles[i].kind != ASGEND_TUI_TILE_CHAT) tui->tiles[i].expanded = false;
        }
        return (int)key;
    }
    if (key == 'j') { move_selection(tui, 1); return (int)key; }
    if (key == 'k') { move_selection(tui, -1); return (int)key; }
    return deliver_text(v, key);
}

static int handle_event(View *v, TuiEvent *e) {
    AsgendTui *tui = v->tui;
    switch (e->type) {
    case TUI_EV_KEY: return handle_key(v, e);
    case TUI_EV_PASTE: {
        if (!e->text || !(tui->input_mode || tui->session_picker_active || v->search_active)) return 0;
        size_t length = strlen(e->text);
        for (size_t i = 0; i < length; ++i) {
            char c = e->text[i];
            if (c == '\n' || c == '\r' || c == '\t') c = ' ';
            if ((unsigned char)c < 0x20 || c == 0x7f) continue;
            if (v->search_active) {
                size_t len = strlen(v->search);
                if (len + 1 < sizeof(v->search)) { v->search[len] = c; v->search[len + 1] = '\0'; }
            } else {
                pending_push(v, &c, 1);
            }
        }
        if (v->search_active) { search_next(v); return ASGEND_TUI_KEY_NAVIGATION; }
        return pending_pop(v);
    }
    case TUI_EV_MOUSE: return handle_mouse(v, e);
    case TUI_EV_RESIZE: return ASGEND_TUI_KEY_RESIZE;
    case TUI_EV_QUIT:
        v->quit_requested = true;
        tui->input_mode = false;
        tui->session_picker_active = false;
        return 'q';
    default: return 0;
    }
}

int asgend_tui_poll_key(AsgendTui *tui) {
    View *v = view_of(tui);
    if (!tui || !v || !v->app || !tui->active || tui->suspended) return 0;
    int key = 0;
    lock(tui);
    if (v->pending_pos < v->pending_length) {
        key = pending_pop(v);
    } else {
        TuiEvent e;
        bool have = false;
        if (v->has_held) {
            e = v->held;
            v->has_held = false;
            have = true;
        } else {
            unlock(tui);
            have = tui_app_wait_event(v->app, &e, 0) == 1;
            lock(tui);
        }
        if (have) {
            key = handle_event(v, &e);
            tui_event_free(&e);
            if (e.type != TUI_EV_USER && e.type != TUI_EV_FOCUS) tui_app_invalidate(v->app);
        } else if (v->quit_requested && !tui->input_mode) {
            key = 'q';
        }
    }
    unlock(tui);
    return key;
}

int asgend_tui_wait(AsgendTui *tui, int timeout_ms) {
    View *v = view_of(tui);
    if (!tui || !v || !v->app || !tui->active) {
        if (timeout_ms > 0) {
            struct timespec ts = {timeout_ms / 1000, (long)(timeout_ms % 1000) * 1000000L};
            (void)nanosleep(&ts, NULL);
        }
        return 0;
    }
    lock(tui);
    bool ready = v->pending_pos < v->pending_length || v->has_held;
    unlock(tui);
    if (ready) return 1;
    TuiEvent e;
    if (tui_app_wait_event(v->app, &e, timeout_ms) != 1) return 0;
    lock(tui);
    if (v->has_held) tui_event_free(&v->held);
    v->held = e;
    v->has_held = true;
    unlock(tui);
    return 1;
}

void asgend_tui_wake(AsgendTui *tui) {
    View *v = view_of(tui);
    if (!v || !v->app) return;
    TuiEvent e = {.type = TUI_EV_USER, .user = 1};
    tui_app_post(v->app, &e);
}

/* Activity indicators are animated by the render thread; tick only
 * refreshes when something streams. */
void asgend_tui_tick(AsgendTui *tui) {
    if (!tui || !tui->active || tui->suspended || tui->render_defer_depth > 0) return;
    tui->spinner_frame = (tui->spinner_frame + 1U) % 4U;
}

bool asgend_tui_selected_plan(AsgendTui *tui, AsgendTuiPlanItem *out) {
    if (!tui || !out || tui->focused_pane != 2 || tui->preview_content) return false;
    if (tui->selected_plan_is_goal) {
        if (tui->goal_count == 0 || tui->selected_plan >= tui->goal_count) return false;
        *out = tui->goals[tui->selected_plan];
    } else {
        if (tui->todo_count == 0 || tui->selected_plan >= tui->todo_count) return false;
        *out = tui->todos[tui->selected_plan];
    }
    return true;
}

bool asgend_tui_selected_task(AsgendTui *tui, AsgendTuiTaskItem *out) {
    if (!tui || !out || tui->focused_pane != 0 || tui->selected_left_index >= tui->task_count) return false;
    *out = tui->tasks[tui->selected_left_index];
    return true;
}
