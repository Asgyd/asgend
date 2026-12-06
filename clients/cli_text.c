#include "cli_text.h"

#include <stdint.h>
#include <string.h>

#include "libtui.h"

enum { ESC_NONE, ESC_START, ESC_CSI, ESC_STRING, ESC_STRING_END };

void cli_text_init(CliText *w, FILE *out, int columns, int indent) {
    memset(w, 0, sizeof(*w));
    w->out = out;
    w->indent = indent < 0 ? 0 : indent;
    cli_text_set_columns(w, columns);
}

void cli_text_set_columns(CliText *w, int columns) {
    if (columns > 4096) columns = 4096;
    if (columns < w->indent + 1) columns = w->indent + 1;
    w->columns = columns;
}

bool cli_text_line_open(const CliText *w) { return w->column > 0 || w->word_len > 0; }

static void newline(CliText *w, bool soft) {
    fputc('\n', w->out);
    w->column = 0;
    w->soft_wrapped = soft;
}

static void start_row(CliText *w) {
    if (w->column > 0) return;
    for (int i = 0; i < w->indent; ++i) fputc(' ', w->out);
    w->column = w->indent;
}

/* One visible character; wraps before it when it would cross the edge. A
 * wide character on a row narrower than itself is shown as "?". */
static void emit(CliText *w, const char *bytes, size_t n, int width) {
    start_row(w);
    if (width > w->columns - w->indent) { bytes = "?"; n = 1; width = 1; }
    if (width > 0 && w->column + width > w->columns && w->column > w->indent) {
        newline(w, true);
        start_row(w);
    }
    fwrite(bytes, 1, n, w->out);
    w->column += width;
    w->soft_wrapped = false;
}

/* Held spaces go out only in front of a word on the same row: rows never end
 * in blanks and a wrapped row never starts with one. */
static void emit_spaces(CliText *w) {
    int spaces = w->spaces;
    w->spaces = 0;
    if (spaces == 0 || (w->column == 0 && w->soft_wrapped)) return;
    start_row(w);
    if (w->column + spaces >= w->columns) { newline(w, true); return; }
    for (int i = 0; i < spaces; ++i) fputc(' ', w->out);
    w->column += spaces;
}

/* Emit the collected word: on this row if it fits, else on the next one;
 * a word longer than a whole row is broken at the edge. */
void cli_text_flush(CliText *w) {
    if (w->word_len == 0) return;
    int room = w->columns - w->indent;
    if (!w->breaking && w->word_width <= room && w->column > w->indent &&
        w->column + w->spaces + w->word_width > w->columns) {
        w->spaces = 0;
        newline(w, true);
    }
    emit_spaces(w);
    if (w->word_width > room) w->breaking = true;
    size_t i = 0;
    while (i < w->word_len) {
        uint32_t cp = 0;
        size_t n = tui_utf8_decode(w->word + i, w->word_len - i, &cp);
        if (n == 0) break;
        emit(w, w->word + i, n, tui_wcwidth(cp));
        i += n;
    }
    w->word_len = 0;
    w->word_width = 0;
}

void cli_text_end_line(CliText *w) {
    cli_text_flush(w);
    w->breaking = false;
    w->spaces = 0;
    if (w->column > 0) newline(w, false);
    w->soft_wrapped = false;
}

static void space(CliText *w, int count) {
    cli_text_flush(w);
    w->breaking = false;
    if (w->column == 0 && w->soft_wrapped) return;      /* no leading space after a wrap */
    w->spaces += count;
}

static void codepoint(CliText *w, uint32_t cp, const char *bytes, size_t n) {
    if (cp == '\n') {
        cli_text_flush(w);
        w->breaking = false;
        w->spaces = 0;
        /* A wrap that just ended the row already counts as this newline. */
        if (w->column == 0 && w->soft_wrapped) { w->soft_wrapped = false; return; }
        newline(w, false);
        return;
    }
    if (cp == ' ') { space(w, 1); return; }
    if (cp == '\t') {
        cli_text_flush(w);
        int base = (w->column > w->indent ? w->column - w->indent : 0) + w->spaces;
        space(w, 8 - base % 8);
        return;
    }
    if (cp < 0x20 || cp == 0x7F || (cp >= 0x80 && cp <= 0x9F)) return;   /* other controls */
    int width = tui_wcwidth(cp);
    if (w->word_len + n > sizeof(w->word)) cli_text_flush(w);
    memcpy(w->word + w->word_len, bytes, n);
    w->word_len += n;
    w->word_width += width;
    if (w->word_width > w->columns - w->indent) cli_text_flush(w);    /* too long for any row */
}

/* Drop ESC sequences: CSI (ESC [ ... final), strings (OSC/DCS/APC/PM/SOS up
 * to BEL or ST) and two-byte escapes. Returns true if the byte was consumed. */
static bool escape_byte(CliText *w, unsigned char c) {
    switch (w->escape) {
    case ESC_NONE:
        if (c == 0x1B) { w->escape = ESC_START; return true; }
        return false;
    case ESC_START:
        if (c == '[') w->escape = ESC_CSI;
        else if (c == ']' || c == 'P' || c == '_' || c == '^' || c == 'X') w->escape = ESC_STRING;
        else if (c >= 0x20 && c <= 0x2F) w->escape = ESC_START;  /* intermediate bytes */
        else w->escape = ESC_NONE;
        return true;
    case ESC_CSI:
        if (c >= 0x40 && c <= 0x7E) w->escape = ESC_NONE;
        else if (c < 0x20 || c > 0x7E) w->escape = ESC_NONE;       /* malformed: stop eating */
        return true;
    case ESC_STRING:
        if (c == 0x07) w->escape = ESC_NONE;
        else if (c == 0x1B) w->escape = ESC_STRING_END;
        return true;
    case ESC_STRING_END:
        w->escape = c == '\\' ? ESC_NONE : ESC_STRING;
        return true;
    default:
        w->escape = ESC_NONE;
        return false;
    }
}

static size_t utf8_need(unsigned char lead) {
    if (lead < 0x80) return 1;
    if ((lead & 0xE0) == 0xC0) return 2;
    if ((lead & 0xF0) == 0xE0) return 3;
    if ((lead & 0xF8) == 0xF0) return 4;
    return 1;
}

void cli_text_write(CliText *w, const char *text, size_t length) {
    if (!w || !w->out || !text) return;
    for (size_t i = 0; i < length; ++i) {
        unsigned char c = (unsigned char)text[i];
        if (w->utf8_len == 0) {
            if (escape_byte(w, c)) continue;
            if (c == '\r') continue;
        }
        w->utf8[w->utf8_len++] = c;
        size_t need = utf8_need(w->utf8[0]);
        /* A broken sequence: replace its first byte and retry the rest. */
        if (w->utf8_len > 1 && (c & 0xC0) != 0x80) {
            codepoint(w, 0xFFFD, "\xEF\xBF\xBD", 3);
            w->utf8_len = 0;
            --i;
            continue;
        }
        if (w->utf8_len < need) continue;
        uint32_t cp = 0;
        size_t n = tui_utf8_decode((const char *)w->utf8, w->utf8_len, &cp);
        if (cp == 0xFFFD && n == 1 && !(w->utf8_len == 3 && !memcmp(w->utf8, "\xEF\xBF\xBD", 3)))
            codepoint(w, 0xFFFD, "\xEF\xBF\xBD", 3);
        else
            codepoint(w, cp, (const char *)w->utf8, w->utf8_len);
        w->utf8_len = 0;
    }
}
