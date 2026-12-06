/* Regression §16.2.4: the final answer "drifted" in the CLI.
 *
 * Snapshot tests of the line-mode text writer (clients/cli_text.c): word wrap
 * with the indent kept on every row, display widths of Cyrillic, CJK and
 * emoji, escape sequences and controls from the model removed, UTF-8 split
 * between stream deltas, tabs; and properties over many widths: no row is
 * wider than the terminal, the visible text is unchanged, and feeding the
 * text in arbitrary pieces gives the same bytes as feeding it at once. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cli_text.h"
#include "libtui.h"

static int failures;

static char *render_chunks(const char *const *chunks, size_t count, int columns, int indent) {
    char *buffer = NULL;
    size_t size = 0;
    FILE *out = open_memstream(&buffer, &size);
    assert(out);
    CliText w;
    cli_text_init(&w, out, columns, indent);
    for (size_t i = 0; i < count; ++i) cli_text_puts(&w, chunks[i]);
    cli_text_end_line(&w);
    fclose(out);
    return buffer;
}

static char *render(const char *text, int columns, int indent) {
    const char *chunks[] = {text};
    return render_chunks(chunks, 1, columns, indent);
}

static void expect(const char *name, const char *got, const char *want) {
    if (strcmp(got, want) != 0) {
        fprintf(stderr, "FAIL %s\n--- got ---\n%s\n--- want ---\n%s\n", name, got, want);
        ++failures;
    }
}

static void snapshot(const char *name, const char *text, int columns, int indent, const char *want) {
    char *got = render(text, columns, indent);
    expect(name, got, want);
    free(got);
}

/* Every row fits; no byte below 0x20 other than \n; no ESC. */
static void check_rows(const char *name, const char *out, int columns) {
    const char *row = out;
    while (*row) {
        const char *end = strchr(row, '\n');
        size_t n = end ? (size_t)(end - row) : strlen(row);
        int width = tui_text_width_n(row, n);
        if (width > columns) {
            fprintf(stderr, "FAIL %s: row of width %d > %d: %.*s\n", name, width, columns, (int)n, row);
            ++failures;
            return;
        }
        for (size_t i = 0; i < n; ++i)
            if ((unsigned char)row[i] < 0x20 || row[i] == 0x7F) {
                fprintf(stderr, "FAIL %s: control byte 0x%02x in output\n", name, (unsigned char)row[i]);
                ++failures;
                return;
            }
        if (!end) break;
        row = end + 1;
    }
}

/* Visible characters (no whitespace) of `text` after removing escapes. */
static char *visible(const char *text) {
    char *out = malloc(strlen(text) + 1);
    size_t o = 0;
    for (const char *p = text; *p;) {
        if (*p == '\x1b' && p[1] == '[') { p += 2; while (*p && !(*p >= 0x40 && *p <= 0x7E)) ++p; if (*p) ++p; continue; }
        if (*p == '\x1b' && p[1] == ']') { p += 2; while (*p && *p != '\a') ++p; if (*p) ++p; continue; }
        if ((unsigned char)*p <= 0x20 || *p == 0x7F) { ++p; continue; }
        out[o++] = *p++;
    }
    out[o] = '\0';
    return out;
}

static void snapshots(void) {
    snapshot("plain fits", "Готово.", 40, 2, "  Готово.\n");
    snapshot("cyrillic word wrap keeps the indent",
             "Итоговый ответ модели должен переноситься по словам и не съезжать.", 24, 2,
             "  Итоговый ответ модели\n"
             "  должен переноситься по\n"
             "  словам и не съезжать.\n");
    snapshot("CJK is two columns wide", "中文字符测试中文字符测试", 10, 0,
             "中文字符测\n试中文字符\n测试\n");
    snapshot("CJK never splits at an odd column", "a中文字符", 4, 0, "a中\n文字\n符\n");
    snapshot("emoji width", "ok 👍 done 🚀🚀🚀", 8, 0, "ok 👍\ndone\n🚀🚀🚀\n");
    snapshot("combining marks have no width", "e\xcc\x81" "e\xcc\x81" "e\xcc\x81 abc", 5, 0,
             "e\xcc\x81" "e\xcc\x81" "e\xcc\x81\nabc\n");
    snapshot("SGR, OSC and cursor moves are dropped",
             "\x1b[31mred\x1b[0m text\x1b]0;title\x07!\x1b[2J\x1b[H\x1b(B end", 40, 0, "red text! end\n");
    snapshot("carriage return and controls are dropped", "abc\rdef\b\x07ghi", 40, 0, "abcdefghi\n");
    snapshot("tabs expand to the next stop", "a\tb\tc", 40, 2, "  a       b       c\n");
    snapshot("exact width, no blank row", "aaaa bbbb\nc", 9, 0, "aaaa bbbb\nc\n");
    snapshot("space at the edge is not a blank row", "abcd \nx", 4, 0, "abcd\nx\n");
    snapshot("blank lines are kept", "a\n\nb", 10, 2, "  a\n\n  b\n");
    snapshot("long token is broken at the edge",
             "see https://example.org/a/very/long/path/that/does/not/fit ok", 20, 2,
             "  see https://exampl\n  e.org/a/very/long/\n  path/that/does/not\n  /fit ok\n");
    snapshot("invalid UTF-8 becomes U+FFFD", "a\xff" "b\xd0" "c", 10, 0, "a\xef\xbf\xbd" "b\xef\xbf\xbd" "c\n");
    snapshot("no blanks around a wrap", "aaaa    bbbb", 6, 0, "aaaa\nbbbb\n");

    /* A stream splits a Cyrillic letter and an escape sequence between deltas. */
    const char *pieces[] = {"\xd0", "\x9f\xd1\x80\xd0\xb8\xd0", "\xb2\xd0\xb5\xd1\x82 \x1b[", "1mмир\x1b", "[0m!"};
    char *got = render_chunks(pieces, 5, 40, 0);
    expect("UTF-8 and escapes split between deltas", got, "Привет мир!\n");
    free(got);
}

static void properties(void) {
    const char *text =
        "## Итог\n\nМодель ответила: всё готово. 中文混合 text with emoji 👍🏽 и длинным_идентификатором_без_пробелов_"
        "который_надо_разрезать. Таблица:\n| a | b |\n|---|---|\n| 1 | 2 |\n\tкод с табуляцией\n"
        "\x1b[1mжирный\x1b[0m и \x1b]8;;https://x\x07ссылка\x1b]8;;\x07, конец.";
    char *want_visible = visible(text);
    srand(7);
    for (int columns = 1; columns <= 64; ++columns) {
        for (int indent = 0; indent <= 2; indent += 2) {
            char name[64];
            (void)snprintf(name, sizeof(name), "properties %d/%d", columns, indent);
            char *whole = render(text, columns, indent);
            check_rows(name, whole, columns < indent + 1 ? indent + 1 : columns);
            char *seen = visible(whole);
            /* Rows of one column cannot hold a wide character: it shows as '?'. */
            if (columns - indent >= 2 && strcmp(seen, want_visible) != 0) {
                fprintf(stderr, "FAIL %s: visible text changed\n%s\n%s\n", name, seen, want_visible);
                ++failures;
            }
            /* Random byte-level chunking gives the same output. */
            size_t length = strlen(text);
            char *copy = strdup(text);
            const char *chunks[256];
            size_t count = 0, at = 0;
            while (at < length && count < 255) {
                size_t step = 1 + (size_t)(rand() % 9);
                if (at + step > length) step = length - at;
                chunks[count++] = copy + at;
                at += step;
            }
            /* Terminate each chunk in its own buffer. */
            char *pieces[256];
            for (size_t i = 0; i < count; ++i) {
                size_t end = i + 1 < count ? (size_t)(chunks[i + 1] - copy) : length;
                size_t start = (size_t)(chunks[i] - copy);
                pieces[i] = strndup(copy + start, end - start);
            }
            char *chunked = render_chunks((const char *const *)pieces, count, columns, indent);
            if (strcmp(chunked, whole) != 0) {
                fprintf(stderr, "FAIL %s: chunked stream differs\n%s\n---\n%s\n", name, chunked, whole);
                ++failures;
            }
            for (size_t i = 0; i < count; ++i) free(pieces[i]);
            free(copy);
            free(chunked);
            free(seen);
            free(whole);
        }
    }
    free(want_visible);
}

int main(void) {
    snapshots();
    properties();
    if (failures) {
        fprintf(stderr, "cli_text: %d failure(s)\n", failures);
        return 1;
    }
    puts("cli_text: snapshots and properties passed");
    return 0;
}
