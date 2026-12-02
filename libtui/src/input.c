/* Terminal input parser: keys, modifiers, mouse, paste, focus. */
#include "internal.h"

#include <stdlib.h>
#include <string.h>

#define PASTE_MAX (16u * 1024u * 1024u)

void tui_event_free(TuiEvent *event) {
    if (!event) return;
    free(event->text);
    event->text = NULL;
}

void tui_parser_init(TuiInputParser *parser) { memset(parser, 0, sizeof(*parser)); }

void tui_parser_free(TuiInputParser *parser) {
    free(parser->paste);
    memset(parser, 0, sizeof(*parser));
}

bool tui_parser_has_pending(const TuiInputParser *parser) { return parser->pending_length > 0; }

static void emit_key(TuiEmitFn emit, void *ctx, uint32_t key, uint32_t mods) {
    TuiEvent ev = {.type = TUI_EV_KEY, .key = key, .mods = mods, .time_ns = tui_now_ns()};
    emit(ctx, &ev);
}

static uint32_t mods_from_param(int value) {
    /* xterm: 1 + (shift 1 | alt 2 | ctrl 4 | meta 8) */
    if (value <= 1) return 0;
    int bits = value - 1;
    uint32_t mods = 0;
    if (bits & 1) mods |= TUI_MOD_SHIFT;
    if (bits & (2 | 8)) mods |= TUI_MOD_ALT;
    if (bits & 4) mods |= TUI_MOD_CTRL;
    return mods;
}

/* Control byte -> key. */
static void emit_control(TuiEmitFn emit, void *ctx, unsigned char c, uint32_t mods) {
    switch (c) {
    case '\r': case '\n': emit_key(emit, ctx, TUI_KEY_ENTER, mods); return;
    case '\t': emit_key(emit, ctx, TUI_KEY_TAB, mods); return;
    case 0x7f: case 0x08: emit_key(emit, ctx, TUI_KEY_BACKSPACE, mods); return;
    case 0x1b: emit_key(emit, ctx, TUI_KEY_ESCAPE, mods); return;
    case 0: emit_key(emit, ctx, ' ', mods | TUI_MOD_CTRL); return;
    default:
        if (c < 0x20) emit_key(emit, ctx, (uint32_t)('a' + c - 1), mods | TUI_MOD_CTRL);
        return;
    }
}

static int parse_params(const unsigned char *p, size_t n, int *params, int max) {
    int count = 0, value = -1;
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = p[i];
        if (c >= '0' && c <= '9') {
            value = (value < 0 ? 0 : value) * 10 + (c - '0');
            if (value > 100000) value = 100000;
        } else if (c == ';' || c == ':') {
            if (count < max) params[count++] = value;
            value = -1;
            if (c == ':') {   /* sub-parameters (kitty alternate keys): skip to ';' */
                while (i + 1 < n && p[i + 1] != ';') ++i;
            }
        }
    }
    if (count < max) params[count++] = value;
    return count;
}

static uint32_t tilde_key(int code) {
    switch (code) {
    case 1: case 7: return TUI_KEY_HOME;
    case 4: case 8: return TUI_KEY_END;
    case 2: return TUI_KEY_INSERT;
    case 3: return TUI_KEY_DELETE;
    case 5: return TUI_KEY_PAGE_UP;
    case 6: return TUI_KEY_PAGE_DOWN;
    case 11: return TUI_KEY_F1; case 12: return TUI_KEY_F2; case 13: return TUI_KEY_F3;
    case 14: return TUI_KEY_F4; case 15: return TUI_KEY_F5; case 17: return TUI_KEY_F6;
    case 18: return TUI_KEY_F7; case 19: return TUI_KEY_F8; case 20: return TUI_KEY_F9;
    case 21: return TUI_KEY_F10; case 23: return TUI_KEY_F11; case 24: return TUI_KEY_F12;
    default: return 0;
    }
}

static uint32_t letter_key(unsigned char c) {
    switch (c) {
    case 'A': return TUI_KEY_UP; case 'B': return TUI_KEY_DOWN;
    case 'C': return TUI_KEY_RIGHT; case 'D': return TUI_KEY_LEFT;
    case 'H': return TUI_KEY_HOME; case 'F': return TUI_KEY_END;
    case 'P': return TUI_KEY_F1; case 'Q': return TUI_KEY_F2;
    case 'R': return TUI_KEY_F3; case 'S': return TUI_KEY_F4;
    default: return 0;
    }
}

/* Keys reported as code points (CSI-u, modifyOtherKeys). */
static void emit_codepoint_key(TuiEmitFn emit, void *ctx, int code, uint32_t mods) {
    if (code < 0) return;
    if (code == 13) { emit_key(emit, ctx, TUI_KEY_ENTER, mods); return; }
    if (code == 9) { emit_key(emit, ctx, (mods & TUI_MOD_SHIFT) ? TUI_KEY_BACKTAB : TUI_KEY_TAB, mods & ~(uint32_t)TUI_MOD_SHIFT); return; }
    if (code == 27) { emit_key(emit, ctx, TUI_KEY_ESCAPE, mods); return; }
    if (code == 127 || code == 8) { emit_key(emit, ctx, TUI_KEY_BACKSPACE, mods); return; }
    if (code >= 57344 && code <= 63743) return;   /* kitty functional keys we don't map */
    if (code > 0x10FFFF) return;
    emit_key(emit, ctx, (uint32_t)code, mods);
}

static void emit_mouse(TuiEmitFn emit, void *ctx, int b, int x, int y, bool release) {
    TuiEvent ev = {.type = TUI_EV_MOUSE, .x = x - 1, .y = y - 1, .time_ns = tui_now_ns()};
    if (ev.x < 0) ev.x = 0;
    if (ev.y < 0) ev.y = 0;
    if (b & 4) ev.mods |= TUI_MOD_SHIFT;
    if (b & 8) ev.mods |= TUI_MOD_ALT;
    if (b & 16) ev.mods |= TUI_MOD_CTRL;
    int button = b & 3;
    if (b & 64) {
        static const TuiMouseAction wheel[4] = {TUI_MOUSE_WHEEL_UP, TUI_MOUSE_WHEEL_DOWN,
                                                TUI_MOUSE_WHEEL_LEFT, TUI_MOUSE_WHEEL_RIGHT};
        ev.action = wheel[button];
    } else if (b & 32) {
        ev.action = button == 3 ? TUI_MOUSE_MOVE : TUI_MOUSE_DRAG;
        ev.button = button == 3 ? 0 : button;
    } else {
        ev.action = release ? TUI_MOUSE_RELEASE : TUI_MOUSE_PRESS;
        ev.button = button == 3 ? 0 : button;
    }
    emit(ctx, &ev);
}

/* Returns bytes consumed by a complete CSI sequence starting at p[0] = ESC,
 * p[1] = '['; 0 when incomplete. */
static size_t parse_csi(TuiInputParser *parser, const unsigned char *p, size_t n, TuiEmitFn emit, void *ctx) {
    /* Legacy X10 mouse: ESC [ M b x y */
    if (n >= 3 && p[2] == 'M') {
        if (n < 6) return 0;
        int b = p[3] - 32, x = p[4] - 32, y = p[5] - 32;
        emit_mouse(emit, ctx, b, x, y, (b & 3) == 3 && !(b & 32) && !(b & 64));
        return 6;
    }
    size_t i = 2;
    while (i < n && p[i] >= 0x30 && p[i] <= 0x3F) ++i;      /* parameters */
    while (i < n && p[i] >= 0x20 && p[i] <= 0x2F) ++i;      /* intermediates */
    if (i >= n) return 0;
    unsigned char final = p[i];
    size_t length = i + 1;
    const unsigned char *params = p + 2;
    size_t params_length = i - 2;
    char prefix = 0;
    if (params_length && (params[0] == '<' || params[0] == '?' || params[0] == '>' || params[0] == '=')) {
        prefix = (char)params[0];
        ++params;
        --params_length;
    }
    int v[8] = {-1, -1, -1, -1, -1, -1, -1, -1};
    int count = parse_params(params, params_length, v, 8);
    if (prefix == '<' && (final == 'M' || final == 'm') && count >= 3) {
        emit_mouse(emit, ctx, v[0] < 0 ? 0 : v[0], v[1], v[2], final == 'm');
        return length;
    }
    if (prefix) return length;   /* device replies etc. */
    if (final == '~') {
        int code = v[0];
        if (code == 200) { parser->in_paste = true; parser->paste_length = 0; return length; }
        if (code == 201) return length;
        if (code == 27 && count >= 3) {   /* modifyOtherKeys: 27;mods;code~ */
            emit_codepoint_key(emit, ctx, v[2], mods_from_param(v[1]));
            return length;
        }
        uint32_t key = tilde_key(code);
        if (key) emit_key(emit, ctx, key, mods_from_param(count > 1 ? v[1] : 1));
        return length;
    }
    if (final == 'u') {
        emit_codepoint_key(emit, ctx, v[0], mods_from_param(count > 1 ? v[1] : 1));
        return length;
    }
    if (final == 'Z') { emit_key(emit, ctx, TUI_KEY_BACKTAB, 0); return length; }
    if (final == 'I' || final == 'O') {
        TuiEvent ev = {.type = TUI_EV_FOCUS, .focused = final == 'I', .time_ns = tui_now_ns()};
        emit(ctx, &ev);
        return length;
    }
    uint32_t key = letter_key(final);
    if (key) emit_key(emit, ctx, key, mods_from_param(count > 1 ? v[1] : 1));
    return length;
}

static void paste_append(TuiInputParser *parser, const unsigned char *data, size_t n) {
    if (parser->paste_length + n > PASTE_MAX) n = PASTE_MAX - parser->paste_length;
    if (parser->paste_length + n + 1 > parser->paste_capacity) {
        size_t cap = parser->paste_capacity ? parser->paste_capacity : 256;
        while (cap < parser->paste_length + n + 1) cap *= 2;
        char *next = realloc(parser->paste, cap);
        if (!next) return;
        parser->paste = next;
        parser->paste_capacity = cap;
    }
    memcpy(parser->paste + parser->paste_length, data, n);
    parser->paste_length += n;
}

static void finish_paste(TuiInputParser *parser, TuiEmitFn emit, void *ctx) {
    parser->in_paste = false;
    TuiEvent ev = {.type = TUI_EV_PASTE, .time_ns = tui_now_ns()};
    ev.text = malloc(parser->paste_length + 1);
    if (!ev.text) return;
    if (parser->paste_length) memcpy(ev.text, parser->paste, parser->paste_length);
    ev.text[parser->paste_length] = '\0';
    parser->paste_length = 0;
    emit(ctx, &ev);
}

/* Consumes as much of `p` as forms complete input; returns bytes used. */
static size_t consume(TuiInputParser *parser, const unsigned char *p, size_t n, TuiEmitFn emit, void *ctx) {
    if (parser->in_paste) {
        static const unsigned char end_marker[] = "\x1b[201~";
        for (size_t i = 0; i < n; ++i) {
            if (p[i] != 0x1b) continue;
            size_t avail = n - i;
            size_t cmp = avail < 6 ? avail : 6;
            if (memcmp(p + i, end_marker, cmp) == 0) {
                if (avail < 6) {   /* marker may continue in the next read */
                    paste_append(parser, p, i);
                    return i;
                }
                paste_append(parser, p, i);
                finish_paste(parser, emit, ctx);
                return i + 6;
            }
        }
        paste_append(parser, p, n);
        return n;
    }
    unsigned char c = p[0];
    if (c == 0x1b) {
        if (n < 2) return 0;
        if (p[1] == '[') return parse_csi(parser, p, n, emit, ctx);
        if (p[1] == 'O') {
            if (n < 3) return 0;
            uint32_t key = letter_key(p[2]);
            if (key) emit_key(emit, ctx, key, 0);
            return 3;
        }
        if (p[1] == 0x1b) { emit_key(emit, ctx, TUI_KEY_ESCAPE, 0); return 1; }
        /* Alt + key. */
        if (p[1] < 0x20 || p[1] == 0x7f) { emit_control(emit, ctx, p[1], TUI_MOD_ALT); return 2; }
        uint32_t cp;
        size_t len = tui_utf8_decode((const char *)p + 1, n - 1, &cp);
        if (cp == 0xFFFD && n - 1 < 4 && (p[1] & 0x80)) {
            /* maybe incomplete UTF-8 */
            size_t need = (p[1] & 0xE0) == 0xC0 ? 2 : (p[1] & 0xF0) == 0xE0 ? 3 : (p[1] & 0xF8) == 0xF0 ? 4 : 1;
            if (n - 1 < need) return 0;
        }
        emit_key(emit, ctx, cp, TUI_MOD_ALT);
        return 1 + len;
    }
    if (c < 0x20 || c == 0x7f) { emit_control(emit, ctx, c, 0); return 1; }
    if (c >= 0x80) {
        size_t need = (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 1;
        if (n < need) {
            /* incomplete only if the present bytes are valid continuations */
            for (size_t i = 1; i < n; ++i)
                if ((p[i] & 0xC0) != 0x80) { emit_key(emit, ctx, 0xFFFD, 0); return 1; }
            return 0;
        }
    }
    uint32_t cp;
    size_t len = tui_utf8_decode((const char *)p, n, &cp);
    emit_key(emit, ctx, cp, 0);
    return len;
}

void tui_parser_feed(TuiInputParser *parser, const unsigned char *data, size_t length,
                     TuiEmitFn emit, void *ctx) {
    while (length > 0) {
        /* Work buffer = pending + new bytes (bounded). */
        unsigned char work[sizeof(parser->pending) + 256];
        size_t take = sizeof(work) - parser->pending_length;
        if (take > length) take = length;
        memcpy(work, parser->pending, parser->pending_length);
        memcpy(work + parser->pending_length, data, take);
        size_t total = parser->pending_length + take;
        size_t pos = 0;
        while (pos < total) {
            size_t used = consume(parser, work + pos, total - pos, emit, ctx);
            if (used == 0) break;
            pos += used;
        }
        size_t rest = total - pos;
        if (rest > sizeof(parser->pending)) {
            /* an overlong unterminated sequence: drop it */
            rest = 0;
            pos = total;
        }
        memmove(parser->pending, work + pos, rest);
        if (rest && !parser->pending_length) parser->pending_since_ns = tui_now_ns();
        else if (rest && pos > 0) parser->pending_since_ns = tui_now_ns();
        parser->pending_length = rest;
        data += take;
        length -= take;
    }
}

void tui_parser_timeout(TuiInputParser *parser, uint64_t now_ns, int timeout_ms, TuiEmitFn emit, void *ctx) {
    if (!parser->pending_length || parser->in_paste) return;
    if (now_ns - parser->pending_since_ns < (uint64_t)timeout_ms * 1000000ull) return;
    /* An incomplete sequence after silence: a lone ESC, or ESC + prefix typed
     * by the user (Alt+[). Emit ESC, then the rest as keys. */
    unsigned char copy[sizeof(parser->pending)];
    size_t n = parser->pending_length;
    memcpy(copy, parser->pending, n);
    parser->pending_length = 0;
    size_t i = 0;
    if (copy[0] == 0x1b) {
        if (n >= 2) {
            emit_key(emit, ctx, copy[1] < 0x80 ? copy[1] : 0xFFFD, TUI_MOD_ALT);
            i = 2;
        } else {
            emit_key(emit, ctx, TUI_KEY_ESCAPE, 0);
            i = 1;
        }
    }
    for (; i < n; ++i) {
        if (copy[i] < 0x20 || copy[i] == 0x7f) emit_control(emit, ctx, copy[i], 0);
        else emit_key(emit, ctx, copy[i] < 0x80 ? copy[i] : 0xFFFD, 0);
    }
}

void tui_event_describe(const TuiEvent *event, char *out, size_t size) {
    if (!out || size == 0) return;
    out[0] = '\0';
    if (!event) return;
    char mods[32] = "";
    if (event->mods & TUI_MOD_CTRL) strcat(mods, "Ctrl+");
    if (event->mods & TUI_MOD_ALT) strcat(mods, "Alt+");
    if (event->mods & TUI_MOD_SHIFT) strcat(mods, "Shift+");
    switch (event->type) {
    case TUI_EV_KEY: {
        static const char *const names[] = {"Enter", "Tab", "BackTab", "Backspace", "Escape", "Up", "Down",
            "Left", "Right", "Home", "End", "PageUp", "PageDown", "Insert", "Delete", "F1", "F2", "F3",
            "F4", "F5", "F6", "F7", "F8", "F9", "F10", "F11", "F12"};
        if (event->key >= TUI_KEY_ENTER && event->key <= TUI_KEY_F12) {
            (void)snprintf(out, size, "%s%s", mods, names[event->key - TUI_KEY_ENTER]);
        } else {
            char utf8[5] = {0};
            (void)tui_utf8_encode(event->key, utf8);
            (void)snprintf(out, size, "%s%s", mods, utf8);
        }
        break;
    }
    case TUI_EV_PASTE: (void)snprintf(out, size, "Paste(%zu)", event->text ? strlen(event->text) : 0); break;
    case TUI_EV_MOUSE: {
        static const char *const actions[] = {"press", "release", "move", "drag", "wheel-up", "wheel-down",
                                              "wheel-left", "wheel-right"};
        (void)snprintf(out, size, "%sMouse(%s,%d,%d,%d)", mods, actions[event->action], event->button,
                       event->x, event->y);
        break;
    }
    case TUI_EV_RESIZE: (void)snprintf(out, size, "Resize(%dx%d)", event->cols, event->rows); break;
    case TUI_EV_FOCUS: (void)snprintf(out, size, "Focus(%s)", event->focused ? "in" : "out"); break;
    case TUI_EV_USER: (void)snprintf(out, size, "User(%lu)", (unsigned long)event->user); break;
    case TUI_EV_QUIT: (void)snprintf(out, size, "Quit"); break;
    default: break;
    }
}
