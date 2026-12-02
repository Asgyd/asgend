/* term and term-gfx backends: ANSI output with minimal escapes, termios,
 * input thread pump, terminal capability detection. */
#include "internal.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

typedef struct {
    int in_fd, out_fd;
    int wake[2];
    struct termios saved, raw;
    bool saved_ok, active, gfx;
    TuiInputParser parser;
    /* output state */
    int cur_x, cur_y;           /* -1 unknown */
    TuiColor cur_fg, cur_bg;
    uint16_t cur_attr;
    bool sgr_known;
    bool cursor_visible_known, cursor_visible;
    TuiOut out;
    TuiPlacement placements[16];
    size_t placement_count;
    bool placements_dirty;
    int cols, rows;
} TermImpl;

static volatile sig_atomic_t winch_flag = 0;
static int winch_pipe_fd = -1;
static TermImpl *signal_owner = NULL;
static struct sigaction previous_winch, previous_int, previous_term, previous_hup;

static void winch_handler(int sig) {
    (void)sig;
    winch_flag = 1;
    if (winch_pipe_fd >= 0) {
        char c = 'w';
        ssize_t r = write(winch_pipe_fd, &c, 1);
        (void)r;
    }
}

static const char RESTORE_SEQ[] = "\x1b[?2026l\x1b[0m\x1b[?1004l\x1b[?2004l\x1b[?1006l\x1b[?1002l\x1b[?1000l"
                                  "\x1b[?7h\x1b[0 q\x1b[?25h\x1b[?1049l";

/* Fatal signals restore the terminal, then re-raise with the default action. */
static void fatal_handler(int sig) {
    TermImpl *t = signal_owner;
    if (t && t->active) {
        ssize_t r = write(t->out_fd, RESTORE_SEQ, sizeof(RESTORE_SEQ) - 1);
        (void)r;
        if (t->saved_ok) (void)tcsetattr(t->in_fd, TCSANOW, &t->saved);
    }
    signal(sig, SIG_DFL);
    raise(sig);
}

static void install_signals(TermImpl *t) {
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    sigemptyset(&action.sa_mask);
    action.sa_handler = winch_handler;
    action.sa_flags = SA_RESTART;
    (void)sigaction(SIGWINCH, &action, &previous_winch);
    action.sa_handler = fatal_handler;
    action.sa_flags = 0;
    (void)sigaction(SIGINT, &action, &previous_int);
    (void)sigaction(SIGTERM, &action, &previous_term);
    (void)sigaction(SIGHUP, &action, &previous_hup);
    signal_owner = t;
    winch_pipe_fd = t->wake[1];
}

static void restore_signals(void) {
    (void)sigaction(SIGWINCH, &previous_winch, NULL);
    (void)sigaction(SIGINT, &previous_int, NULL);
    (void)sigaction(SIGTERM, &previous_term, NULL);
    (void)sigaction(SIGHUP, &previous_hup, NULL);
    signal_owner = NULL;
    winch_pipe_fd = -1;
}

static int write_all(int fd, const char *data, size_t length) {
    while (length > 0) {
        ssize_t n = write(fd, data, length);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN) {
                struct pollfd p = {.fd = fd, .events = POLLOUT};
                (void)poll(&p, 1, 100);
                continue;
            }
            return -1;
        }
        data += n;
        length -= (size_t)n;
    }
    return 0;
}

/* ---------------------------------------------------------------- detection */

static bool env_has(const char *name) {
    const char *v = getenv(name);
    return v && *v;
}

static bool env_contains(const char *name, const char *needle) {
    const char *v = getenv(name);
    return v && strstr(v, needle);
}

void tui_term_detect(TuiProbe *probe) {
    const char *term = getenv("TERM");
    const char *program = getenv("TERM_PROGRAM");
    probe->kitty = env_has("KITTY_WINDOW_ID") || env_contains("TERM", "kitty") || env_contains("TERM", "ghostty") ||
                   env_has("GHOSTTY_RESOURCES_DIR") || (program && !strcmp(program, "WezTerm"));
    probe->iterm2 = (program && (!strcmp(program, "iTerm.app") || !strcmp(program, "WezTerm"))) ||
                    env_has("WEZTERM_EXECUTABLE");
    probe->sixel = env_contains("TERM", "foot") || env_contains("TERM", "mlterm") || env_has("WEZTERM_EXECUTABLE") ||
                   (program && !strcmp(program, "WezTerm")) || env_contains("TERM", "contour");
    const char *colorterm = getenv("COLORTERM");
    probe->truecolor = (colorterm && (strstr(colorterm, "truecolor") || strstr(colorterm, "24bit"))) ||
                       probe->kitty || probe->iterm2 || env_has("WT_SESSION") || env_contains("TERM", "direct") ||
                       env_contains("TERM", "alacritty") || env_contains("TERM", "foot");
    probe->sync_output = probe->kitty || env_contains("TERM", "alacritty") || env_has("ALACRITTY_SOCKET") ||
                         env_has("WEZTERM_EXECUTABLE") || env_contains("TERM", "foot") ||
                         env_contains("TERM", "contour") || (program && !strcmp(program, "iTerm.app")) ||
                         env_has("WT_SESSION");
    const char *name = program && *program ? program : (term && *term ? term : "unknown");
    if (env_has("KITTY_WINDOW_ID")) name = "kitty";
    else if (env_has("GHOSTTY_RESOURCES_DIR")) name = "ghostty";
    else if (env_has("ALACRITTY_SOCKET") || env_contains("TERM", "alacritty")) name = "alacritty";
    (void)snprintf(probe->terminal, sizeof(probe->terminal), "%s", name);
}

static int term_color_depth(const TuiOptions *options, const TuiProbe *probe) {
    if (options->color_depth == 24 || options->color_depth == 256 || options->color_depth == 16)
        return options->color_depth;
    if (env_has("NO_COLOR")) return 16;
    if (probe->truecolor) return 24;
    const char *term = getenv("TERM");
    if (term && strstr(term, "256")) return 256;
    if (term && (!strcmp(term, "linux") || !strcmp(term, "vt100") || !strcmp(term, "dumb"))) return 16;
    return 256;
}

/* Query the terminal (DECRQM 2026, kitty graphics, DA1) and read replies
 * until the DA1 answer or a short timeout. */
static void query_terminal(TermImpl *t, TuiCaps *caps) {
    const char *disabled = getenv("LIBTUI_NO_QUERY");
    if (disabled && *disabled && strcmp(disabled, "0") != 0) return;
    int timeout_ms = 120;
    const char *timeout_env = getenv("LIBTUI_QUERY_TIMEOUT_MS");
    if (timeout_env && *timeout_env) timeout_ms = atoi(timeout_env);
    if (timeout_ms <= 0) return;
    static const char query[] = "\x1b[?2026$p\x1b_Gi=31,s=1,v=1,a=q,t=d,f=24;AAAA\x1b\\\x1b[c";
    if (write_all(t->out_fd, query, sizeof(query) - 1) != 0) return;
    char reply[1024];
    size_t used = 0;
    uint64_t deadline = tui_now_ns() + (uint64_t)timeout_ms * 1000000ull;
    for (;;) {
        uint64_t now = tui_now_ns();
        if (now >= deadline || used + 1 >= sizeof(reply)) break;
        struct pollfd p = {.fd = t->in_fd, .events = POLLIN};
        int rc = poll(&p, 1, (int)((deadline - now) / 1000000ull) + 1);
        if (rc <= 0) break;
        ssize_t n = read(t->in_fd, reply + used, sizeof(reply) - 1 - used);
        if (n <= 0) break;
        used += (size_t)n;
        reply[used] = '\0';
        const char *da = strstr(reply, "\x1b[?");
        bool done = false;
        while (da) {
            const char *end = da + 3;
            while (*end && ((*end >= '0' && *end <= '9') || *end == ';')) ++end;
            if (*end == 'c') { done = true; break; }
            da = strstr(da + 1, "\x1b[?");
        }
        if (done) break;
    }
    reply[used] = '\0';
    if (strstr(reply, "\x1b[?2026;1$y") || strstr(reply, "\x1b[?2026;2$y")) caps->sync_output = true;
    if (strstr(reply, "\x1b_Gi=31;OK")) caps->kitty_graphics = true;
    const char *da = reply;
    while ((da = strstr(da, "\x1b[?")) != NULL) {
        const char *p = da + 3;
        const char *end = p;
        while (*end && ((*end >= '0' && *end <= '9') || *end == ';')) ++end;
        if (*end == 'c') {
            /* DA1 attribute 4 = sixel */
            const char *q = p;
            while (q < end) {
                int v = atoi(q);
                if (v == 4 && q != p) caps->sixel = true;
                while (q < end && *q != ';') ++q;
                if (q < end) ++q;
            }
            break;
        }
        da += 3;
    }
}

/* ---------------------------------------------------------------- colors */

static int nearest_256(TuiColor c) {
    int r = (c >> 16) & 0xff, g = (c >> 8) & 0xff, b = c & 0xff;
    static const int levels[6] = {0, 95, 135, 175, 215, 255};
    int ri = 0, gi = 0, bi = 0;
    for (int i = 1; i < 6; ++i) {
        if (abs(levels[i] - r) < abs(levels[ri] - r)) ri = i;
        if (abs(levels[i] - g) < abs(levels[gi] - g)) gi = i;
        if (abs(levels[i] - b) < abs(levels[bi] - b)) bi = i;
    }
    int cube = 16 + 36 * ri + 6 * gi + bi;
    int cube_err = (levels[ri] - r) * (levels[ri] - r) + (levels[gi] - g) * (levels[gi] - g) +
                   (levels[bi] - b) * (levels[bi] - b);
    int gray_level = (r + g + b) / 3;
    int gi2 = gray_level < 8 ? 0 : gray_level > 238 ? 23 : (gray_level - 8) / 10;
    int gv = 8 + gi2 * 10;
    int gray_err = (gv - r) * (gv - r) + (gv - g) * (gv - g) + (gv - b) * (gv - b);
    return gray_err < cube_err ? 232 + gi2 : cube;
}

static int nearest_16(TuiColor c) {
    static const TuiColor ansi[16] = {0x000000, 0xcd0000, 0x00cd00, 0xcdcd00, 0x0000ee, 0xcd00cd, 0x00cdcd,
                                      0xe5e5e5, 0x7f7f7f, 0xff0000, 0x00ff00, 0xffff00, 0x5c5cff, 0xff00ff,
                                      0x00ffff, 0xffffff};
    int best = 0;
    long best_err = -1;
    for (int i = 0; i < 16; ++i) {
        long dr = (long)((c >> 16) & 0xff) - (long)((ansi[i] >> 16) & 0xff);
        long dg = (long)((c >> 8) & 0xff) - (long)((ansi[i] >> 8) & 0xff);
        long db = (long)(c & 0xff) - (long)(ansi[i] & 0xff);
        long err = dr * dr + dg * dg + db * db;
        if (best_err < 0 || err < best_err) { best_err = err; best = i; }
    }
    return best;
}

static void put_color(TuiOut *out, int depth, TuiColor c, bool fg) {
    if (c == TUI_COLOR_DEFAULT || c == TUI_COLOR_KEEP) {
        tui_out_str(out, fg ? ";39" : ";49");
    } else if (depth == 24) {
        tui_out_fmt(out, ";%d;2;%u;%u;%u", fg ? 38 : 48, (c >> 16) & 0xff, (c >> 8) & 0xff, c & 0xff);
    } else if (depth == 256) {
        tui_out_fmt(out, ";%d;5;%d", fg ? 38 : 48, nearest_256(c));
    } else {
        int n = nearest_16(c);
        tui_out_fmt(out, ";%d", n < 8 ? (fg ? 30 : 40) + n : (fg ? 90 : 100) + n - 8);
    }
}

static void put_style(TermImpl *t, int depth, const TuiCell *cell) {
    if (t->sgr_known && cell->fg == t->cur_fg && cell->bg == t->cur_bg && cell->attr == t->cur_attr) return;
    TuiOut *out = &t->out;
    bool reset = !t->sgr_known || (t->cur_attr & ~cell->attr) != 0;
    tui_out_str(out, "\x1b[");
    tui_out_str(out, reset ? "0" : "");
    uint16_t add = reset ? cell->attr : (uint16_t)(cell->attr & ~t->cur_attr);
    bool first = !reset;
    static const struct { uint16_t bit; const char *code; } attrs[] = {
        {TUI_ATTR_BOLD, "1"}, {TUI_ATTR_DIM, "2"}, {TUI_ATTR_ITALIC, "3"}, {TUI_ATTR_UNDERLINE, "4"},
        {TUI_ATTR_REVERSE, "7"}, {TUI_ATTR_STRIKE, "9"}};
    for (size_t i = 0; i < sizeof(attrs) / sizeof(attrs[0]); ++i) {
        if (!(add & attrs[i].bit)) continue;
        if (!first) tui_out_str(out, ";");
        tui_out_str(out, attrs[i].code);
        first = false;
    }
    /* put_color emits a leading ';' — when nothing preceded, drop it. */
    size_t mark = out->length;
    if (reset || cell->fg != t->cur_fg) put_color(out, depth, cell->fg, true);
    if (reset || cell->bg != t->cur_bg) put_color(out, depth, cell->bg, false);
    if (first && !out->failed && out->length > mark && out->data[mark] == ';') {
        memmove(out->data + mark, out->data + mark + 1, out->length - mark - 1);
        --out->length;
        out->data[out->length] = '\0';
    }
    tui_out_str(out, "m");
    t->cur_fg = cell->fg;
    t->cur_bg = cell->bg;
    t->cur_attr = cell->attr;
    t->sgr_known = true;
}

static void move_to(TermImpl *t, int x, int y) {
    if (t->cur_x == x && t->cur_y == y) return;
    if (t->cur_y == y && t->cur_x >= 0 && x > t->cur_x && x - t->cur_x <= 4) {
        tui_out_fmt(&t->out, "\x1b[%dC", x - t->cur_x);
    } else if (x == 0 && t->cur_y >= 0 && y == t->cur_y + 1) {
        tui_out_str(&t->out, "\r\n");
    } else if (x == 0) {
        tui_out_fmt(&t->out, "\x1b[%dH", y + 1);
    } else {
        tui_out_fmt(&t->out, "\x1b[%d;%dH", y + 1, x + 1);
    }
    t->cur_x = x;
    t->cur_y = y;
}

/* ---------------------------------------------------------------- backend */

static void enter_screen(TuiBackend *backend, TermImpl *t) {
    if (t->saved_ok) (void)tcsetattr(t->in_fd, TCSANOW, &t->raw);
    TuiOut seq = {0};
    if (!backend->options.no_alt_screen) tui_out_str(&seq, "\x1b[?1049h");
    tui_out_str(&seq, "\x1b[?25l\x1b[?7l\x1b[0m\x1b[2J\x1b[H\x1b[?2004h\x1b[?1004h");
    if (!backend->options.no_mouse) tui_out_str(&seq, "\x1b[?1000h\x1b[?1002h\x1b[?1006h");
    if (!seq.failed) (void)write_all(t->out_fd, seq.data, seq.length);
    backend->bytes += seq.length;
    tui_out_free(&seq);
    t->active = true;
    t->cur_x = t->cur_y = -1;
    t->sgr_known = false;
    t->cursor_visible_known = false;
}

static void leave_screen(TuiBackend *backend, TermImpl *t) {
    if (!t->active) return;
    const char *seq = backend->options.no_alt_screen ? "\x1b[0m\x1b[?1004l\x1b[?2004l\x1b[?1006l\x1b[?1002l\x1b[?1000l\x1b[?7h\x1b[0 q\x1b[?25h\r\n"
                                                     : RESTORE_SEQ;
    (void)write_all(t->out_fd, seq, strlen(seq));
    if (t->saved_ok) (void)tcsetattr(t->in_fd, TCSANOW, &t->saved);
    t->active = false;
}

static int term_open(TuiBackend *backend, const TuiOptions *options, char *err, size_t err_size) {
    TermImpl *t = calloc(1, sizeof(*t));
    if (!t) return -1;
    t->in_fd = options->in_fd >= 0 ? options->in_fd : STDIN_FILENO;
    t->out_fd = options->out_fd >= 0 ? options->out_fd : STDOUT_FILENO;
    if (!isatty(t->out_fd) || !isatty(t->in_fd)) {
        tui_errf(err, err_size, "not a terminal");
        free(t);
        return -1;
    }
    if (pipe(t->wake) != 0) { tui_errf(err, err_size, "pipe: %s", strerror(errno)); free(t); return -1; }
    for (int i = 0; i < 2; ++i) {
        int flags = fcntl(t->wake[i], F_GETFL);
        (void)fcntl(t->wake[i], F_SETFL, flags | O_NONBLOCK);
        (void)fcntl(t->wake[i], F_SETFD, FD_CLOEXEC);
    }
    t->gfx = options->renderer && !strcmp(options->renderer, "term-gfx");
    tui_parser_init(&t->parser);
    t->saved_ok = tcgetattr(t->in_fd, &t->saved) == 0;
    if (t->saved_ok) {
        t->raw = t->saved;
        t->raw.c_lflag &= (tcflag_t)~(ICANON | ECHO | IEXTEN);
        t->raw.c_iflag &= (tcflag_t)~(IXON | ICRNL | INLCR | IGNCR);
        t->raw.c_cc[VMIN] = 0;
        t->raw.c_cc[VTIME] = 0;
        (void)tcsetattr(t->in_fd, TCSANOW, &t->raw);
    }
    backend->impl = t;
    TuiProbe probe;
    memset(&probe, 0, sizeof(probe));
    tui_term_detect(&probe);
    TuiCaps *caps = &backend->caps;
    caps->color_depth = term_color_depth(options, &probe);
    caps->sync_output = probe.sync_output || options->sync_output;
    caps->kitty_graphics = probe.kitty;
    caps->iterm2 = probe.iterm2;
    caps->sixel = probe.sixel;
    query_terminal(t, caps);
    caps->mouse = !options->no_mouse;
    caps->focus_events = true;
    caps->bracketed_paste = true;
    caps->scale = 1;
    if (t->gfx && !caps->kitty_graphics && !caps->iterm2 && !caps->sixel) t->gfx = false;
    (void)snprintf(caps->name, sizeof(caps->name), "%s", t->gfx ? "term-gfx" : "term");
    (void)snprintf(caps->terminal, sizeof(caps->terminal), "%s", probe.terminal);
    install_signals(t);
    enter_screen(backend, t);
    return 0;
}

static void term_close(TuiBackend *backend) {
    TermImpl *t = backend->impl;
    if (!t) return;
    leave_screen(backend, t);
    restore_signals();
    close(t->wake[0]);
    close(t->wake[1]);
    tui_parser_free(&t->parser);
    tui_out_free(&t->out);
    for (size_t i = 0; i < t->placement_count; ++i) tui_image_free(t->placements[i].image);
    free(t);
    backend->impl = NULL;
}

static void term_size(TuiBackend *backend, int *cols, int *rows) {
    TermImpl *t = backend->impl;
    struct winsize ws;
    if (ioctl(t->out_fd, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0 && ws.ws_row > 0) {
        *cols = ws.ws_col;
        *rows = ws.ws_row;
    } else {
        *cols = 80;
        *rows = 24;
    }
}

static void emit_placements(TuiBackend *backend, TermImpl *t) {
    for (size_t i = 0; i < t->placement_count; ++i) {
        TuiPlacement *pl = &t->placements[i];
        if (!pl->image || pl->cells.w <= 0 || pl->cells.h <= 0) continue;
        char *seq = NULL;
        size_t n = 0;
        if (backend->caps.kitty_graphics) seq = tui_kitty_encode(pl->image, pl->id, pl->cells.w, pl->cells.h, &n);
        else if (backend->caps.iterm2) seq = tui_iterm2_encode(pl->image, pl->cells.w, pl->cells.h, &n);
        else if (backend->caps.sixel) seq = tui_sixel_encode(pl->image, &n);
        if (!seq) continue;
        move_to(t, pl->cells.x, pl->cells.y);
        tui_out_put(&t->out, seq, n);
        free(seq);
        t->cur_x = t->cur_y = -1;   /* image protocols move the cursor */
    }
    t->placements_dirty = false;
}

static int term_present(TuiBackend *backend, const TuiBuffer *front, const TuiBuffer *back,
                        const TuiSpan *spans, size_t count, const TuiCursor *cursor, bool full) {
    (void)front;
    TermImpl *t = backend->impl;
    if (!t->active) return 0;
    TuiOut *out = &t->out;
    out->length = 0;
    if (backend->caps.sync_output) tui_out_str(out, "\x1b[?2026h");
    if (full) {
        tui_out_str(out, "\x1b[0m\x1b[2J");
        t->sgr_known = false;
        t->cur_x = t->cur_y = -1;
        t->placements_dirty = true;
    }
    if (!t->cursor_visible_known || t->cursor_visible) {
        tui_out_str(out, "\x1b[?25l");
        t->cursor_visible = false;
        t->cursor_visible_known = true;
    }
    int depth = backend->caps.color_depth;
    for (size_t s = 0; s < count; ++s) {
        const TuiSpan *span = &spans[s];
        if (span->row < 0 || span->row >= back->rows) continue;
        const TuiCell *row = &back->cells[(size_t)span->row * (size_t)back->cols];
        int x = span->x0;
        while (x < span->x1 && x < back->cols) {
            const TuiCell *c = &row[x];
            if (c->width == 0) { ++x; continue; }
            if (c->image && t->gfx) { ++x; t->placements_dirty = true; continue; }
            move_to(t, x, span->row);
            put_style(t, depth, c);
            char utf8[4];
            uint32_t cp = c->cp ? c->cp : ' ';
            size_t n = tui_utf8_encode(cp, utf8);
            tui_out_put(out, utf8, n);
            int w = c->width == 2 && x + 1 < back->cols ? 2 : 1;
            t->cur_x += w;
            if (t->cur_x >= back->cols) t->cur_x = -1;   /* autowrap is off: position unknown at edge */
            x += w;
        }
    }
    if (t->gfx && t->placements_dirty) emit_placements(backend, t);
    if (cursor && cursor->visible && cursor->x >= 0 && cursor->y >= 0 && cursor->x < back->cols &&
        cursor->y < back->rows) {
        t->cur_x = t->cur_y = -1;
        move_to(t, cursor->x, cursor->y);
        tui_out_str(out, cursor->block ? "\x1b[2 q" : "\x1b[6 q");
        tui_out_str(out, "\x1b[?25h");
        t->cursor_visible = true;
    }
    if (backend->caps.sync_output) tui_out_str(out, "\x1b[?2026l");
    if (out->failed) return -1;
    backend->bytes += out->length;
    return write_all(t->out_fd, out->data, out->length);
}

static void term_emit_resize(TuiBackend *backend, TuiEmitFn emit, void *ctx) {
    TuiEvent ev = {.type = TUI_EV_RESIZE, .time_ns = tui_now_ns()};
    term_size(backend, &ev.cols, &ev.rows);
    emit(ctx, &ev);
}

static int term_pump(TuiBackend *backend, int timeout_ms, TuiEmitFn emit, void *ctx) {
    TermImpl *t = backend->impl;
    if (tui_parser_has_pending(&t->parser) && (timeout_ms < 0 || timeout_ms > 25)) timeout_ms = 25;
    struct pollfd fds[2] = {{.fd = t->in_fd, .events = POLLIN}, {.fd = t->wake[0], .events = POLLIN}};
    int rc = poll(fds, 2, timeout_ms);
    if (rc < 0) return errno == EINTR ? 0 : -1;
    if (fds[1].revents & POLLIN) {
        char drain[64];
        while (read(t->wake[0], drain, sizeof(drain)) > 0) {}
    }
    if (winch_flag) {
        winch_flag = 0;
        term_emit_resize(backend, emit, ctx);
    }
    if (fds[0].revents & (POLLHUP | POLLERR | POLLNVAL)) {
        if (!(fds[0].revents & POLLIN)) {
            TuiEvent ev = {.type = TUI_EV_QUIT, .time_ns = tui_now_ns()};
            emit(ctx, &ev);
            return -1;
        }
    }
    if (fds[0].revents & POLLIN) {
        unsigned char data[4096];
        ssize_t n = read(t->in_fd, data, sizeof(data));
        if (n > 0) tui_parser_feed(&t->parser, data, (size_t)n, emit, ctx);
        else if (n == 0) {
            TuiEvent ev = {.type = TUI_EV_QUIT, .time_ns = tui_now_ns()};
            emit(ctx, &ev);
            return -1;
        }
    }
    tui_parser_timeout(&t->parser, tui_now_ns(), 25, emit, ctx);
    return 0;
}

static void term_wake(TuiBackend *backend) {
    TermImpl *t = backend->impl;
    char c = 'x';
    ssize_t r = write(t->wake[1], &c, 1);
    (void)r;
}

static int term_image(TuiBackend *backend, unsigned id, const TuiImage *image, TuiRect cells) {
    TermImpl *t = backend->impl;
    if (!t->gfx) return -1;
    size_t slot = t->placement_count;
    for (size_t i = 0; i < t->placement_count; ++i)
        if (t->placements[i].id == id) slot = i;
    if (!image) {   /* remove */
        if (slot == t->placement_count) return 0;
        tui_image_free(t->placements[slot].image);
        if (backend->caps.kitty_graphics) {
            char seq[64];
            int n = snprintf(seq, sizeof(seq), "\x1b_Ga=d,d=i,i=%u,q=2\x1b\\", id);
            (void)write_all(t->out_fd, seq, (size_t)n);
        }
        t->placements[slot] = t->placements[--t->placement_count];
        t->placements_dirty = true;
        return 0;
    }
    if (slot == t->placement_count) {
        if (t->placement_count >= sizeof(t->placements) / sizeof(t->placements[0])) return -1;
        ++t->placement_count;
        t->placements[slot].image = NULL;
    }
    TuiImage *copy = tui_image_new(image->width, image->height);
    if (!copy) return -1;
    memcpy(copy->rgba, image->rgba, (size_t)image->width * (size_t)image->height * 4);
    tui_image_free(t->placements[slot].image);
    t->placements[slot] = (TuiPlacement){id, copy, cells};
    t->placements_dirty = true;
    return 0;
}

static void term_suspend(TuiBackend *backend) { leave_screen(backend, backend->impl); }
static void term_resume(TuiBackend *backend) { enter_screen(backend, backend->impl); }

static int term_clipboard(TuiBackend *backend, const char *text) {
    TermImpl *t = backend->impl;
    size_t n = 0;
    char *b64 = tui_base64((const unsigned char *)text, strlen(text), &n);
    if (!b64) return -1;
    TuiOut seq = {0};
    tui_out_str(&seq, "\x1b]52;c;");
    tui_out_put(&seq, b64, n);
    tui_out_str(&seq, "\x07");
    free(b64);
    int rc = seq.failed ? -1 : write_all(t->out_fd, seq.data, seq.length);
    tui_out_free(&seq);
    return rc;
}

static void term_title(TuiBackend *backend, const char *title) {
    TermImpl *t = backend->impl;
    TuiOut seq = {0};
    tui_out_str(&seq, "\x1b]2;");
    for (const char *p = title; *p; ++p)
        if ((unsigned char)*p >= 0x20 && *p != 0x7f) tui_out_put(&seq, p, 1);
    tui_out_str(&seq, "\x07");
    if (!seq.failed) (void)write_all(t->out_fd, seq.data, seq.length);
    tui_out_free(&seq);
}

const TuiBackendOps TUI_TERM_OPS = {
    .name = "term", .open = term_open, .close = term_close, .size = term_size, .present = term_present,
    .pump = term_pump, .wake = term_wake, .image = term_image, .suspend = term_suspend,
    .resume = term_resume, .clipboard = term_clipboard, .title = term_title,
};
