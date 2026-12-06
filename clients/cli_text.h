#ifndef ASGEND_CLI_TEXT_H
#define ASGEND_CLI_TEXT_H

/* Line-mode text writer of asgend-cli (spec §16.2.4).
 *
 * Model text is written to a terminal row by row: word wrap at the terminal
 * width with a fixed indent on every row, display widths from libtui's own
 * table (independent of the C locale), UTF-8 sequences kept whole even when a
 * stream splits them between deltas, tabs expanded, and every control or
 * escape sequence from the model dropped so it cannot move the cursor or
 * leave the terminal in another colour. State persists between calls, so a
 * stream is fed delta by delta. */

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

#define CLI_TEXT_WORD_MAX 256

typedef struct {
    FILE *out;
    int columns;           /* row width, indent included (>= indent + 1) */
    int indent;            /* spaces at the start of every row */
    int column;            /* current display column; 0 = row not started */
    bool soft_wrapped;     /* the row was started by a wrap: drop leading spaces */
    bool breaking;         /* the current word is longer than a row */
    int spaces;            /* spaces held until the next word shows where it goes */
    unsigned char utf8[4]; /* incomplete UTF-8 sequence carried to the next call */
    size_t utf8_len;
    int escape;            /* escape-sequence parser state */
    char word[CLI_TEXT_WORD_MAX];
    size_t word_len;
    int word_width;
} CliText;

void cli_text_init(CliText *w, FILE *out, int columns, int indent);
/* Change the width (terminal resize); takes effect from the next character. */
void cli_text_set_columns(CliText *w, int columns);
void cli_text_write(CliText *w, const char *text, size_t length);
static inline void cli_text_puts(CliText *w, const char *text) {
    size_t n = 0;
    if (text) while (text[n]) ++n;
    cli_text_write(w, text, n);
}
/* Emit the word being collected (call before anything else is printed). */
void cli_text_flush(CliText *w);
/* Flush and end the row if anything is on it. */
void cli_text_end_line(CliText *w);
/* True when the row has text (or a pending word) on it. */
bool cli_text_line_open(const CliText *w);

#endif
