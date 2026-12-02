/* Unified diff of two text buffers for change review (spec §13.2).
 *
 * Common prefix and suffix lines are trimmed first, then the middle is
 * aligned by longest common subsequence (bounded table); hunks carry three
 * lines of context like `diff -u`. Binary input (a NUL byte) or a middle
 * too large for the table yields NULL: the caller reports sizes instead.
 */
#include "sb_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SB_DIFF_MAX_BYTES (1024 * 1024)
#define SB_DIFF_MAX_CELLS (4u * 1024u * 1024u)
#define SB_DIFF_CONTEXT 3

typedef struct { const char *s; size_t len; } Line;
typedef struct { Line *v; size_t n; bool final_newline; } Lines;

static bool looks_binary(const char *data, size_t len) {
    return memchr(data, '\0', len < 8000 ? len : 8000) != NULL;
}

static int split_lines(const char *data, size_t len, Lines *out) {
    size_t cap = 16;
    out->v = malloc(cap * sizeof(*out->v));
    out->n = 0;
    out->final_newline = len == 0 || data[len - 1] == '\n';
    if (!out->v) return -1;
    size_t start = 0;
    for (size_t i = 0; i <= len; ++i) {
        if (i < len && data[i] != '\n') continue;
        if (i == len && start == len) break;
        if (out->n == cap) {
            cap *= 2;
            Line *grown = realloc(out->v, cap * sizeof(*out->v));
            if (!grown) return -1;
            out->v = grown;
        }
        out->v[out->n++] = (Line){data + start, i - start};
        start = i + 1;
    }
    return 0;
}

/* Lines i of a and j of b are equal when their text is, and both or neither
   are a final line without a newline. */
static bool line_eq(const Lines *la, size_t i, const Lines *lb, size_t j) {
    const Line *a = &la->v[i], *b = &lb->v[j];
    bool a_open = i == la->n - 1 && !la->final_newline, b_open = j == lb->n - 1 && !lb->final_newline;
    return a_open == b_open && a->len == b->len && memcmp(a->s, b->s, a->len) == 0;
}

typedef struct { char *s; size_t len, cap; } Buf;

static void buf_add(Buf *b, const char *s, size_t n) {
    if (!b->s && b->cap == SIZE_MAX) return;
    if (b->len + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 256;
        while (cap < b->len + n + 1) cap *= 2;
        char *grown = realloc(b->s, cap);
        if (!grown) { free(b->s); b->s = NULL; b->cap = SIZE_MAX; return; }
        b->s = grown; b->cap = cap;
    }
    memcpy(b->s + b->len, s, n);
    b->len += n;
    b->s[b->len] = '\0';
}

static void buf_fmt(Buf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void buf_fmt(Buf *b, const char *fmt, ...) {
    char tmp[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n > 0) buf_add(b, tmp, (size_t)n < sizeof(tmp) ? (size_t)n : sizeof(tmp) - 1);
}

/* One edit script operation: ' ' keep, '-' delete (a), '+' insert (b). */
typedef struct { char op; size_t ai, bi; } Op;

static void emit_line(Buf *out, char op, const Line *line, bool last_without_newline) {
    buf_add(out, &op, 1);
    buf_add(out, line->s, line->len);
    buf_add(out, "\n", 1);
    if (last_without_newline) buf_add(out, "\\ No newline at end of file\n", 28);
}

char *sb_text_diff(const char *a, size_t a_len, const char *b, size_t b_len,
                   const char *a_name, const char *b_name) {
    if (!a) a = "";
    if (!b) b = "";
    if (a_len > SB_DIFF_MAX_BYTES || b_len > SB_DIFF_MAX_BYTES || looks_binary(a, a_len) || looks_binary(b, b_len))
        return NULL;
    Lines la = {0}, lb = {0};
    Op *ops = NULL;
    uint32_t *table = NULL;
    char *result = NULL;
    if (split_lines(a, a_len, &la) != 0 || split_lines(b, b_len, &lb) != 0) goto done;
    size_t pre = 0;
    while (pre < la.n && pre < lb.n && line_eq(&la, pre, &lb, pre)) ++pre;
    size_t suf = 0;
    while (suf < la.n - pre && suf < lb.n - pre && line_eq(&la, la.n - 1 - suf, &lb, lb.n - 1 - suf)) ++suf;
    size_t m = la.n - pre - suf, n = lb.n - pre - suf;
    if ((m + 1) * (n + 1) > SB_DIFF_MAX_CELLS) goto done;
    table = calloc((m + 1) * (n + 1), sizeof(*table));
    ops = malloc((la.n + lb.n + 1) * sizeof(*ops));
    if (!table || !ops) goto done;
#define T(i, j) table[(size_t)(i) * (n + 1) + (size_t)(j)]
    for (size_t i = m; i-- > 0;)
        for (size_t j = n; j-- > 0;)
            T(i, j) = line_eq(&la, pre + i, &lb, pre + j) ? T(i + 1, j + 1) + 1
                     : (T(i + 1, j) >= T(i, j + 1) ? T(i + 1, j) : T(i, j + 1));
    size_t count = 0;
    for (size_t k = 0; k < pre; ++k) ops[count++] = (Op){' ', k, k};
    size_t i = 0, j = 0;
    while (i < m || j < n) {
        if (i < m && j < n && line_eq(&la, pre + i, &lb, pre + j)) { ops[count++] = (Op){' ', pre + i, pre + j}; ++i; ++j; }
        else if (j < n && (i == m || T(i, j + 1) > T(i + 1, j))) { ops[count++] = (Op){'+', 0, pre + j}; ++j; }
        else { ops[count++] = (Op){'-', pre + i, 0}; ++i; }
    }
#undef T
    for (size_t k = 0; k < suf; ++k) ops[count++] = (Op){' ', la.n - suf + k, lb.n - suf + k};

    Buf out = {0};
    buf_fmt(&out, "--- %s\n+++ %s\n", a_name ? a_name : "a", b_name ? b_name : "b");
    size_t k = 0;
    while (k < count) {
        while (k < count && ops[k].op == ' ') ++k;
        if (k == count) break;
        size_t start = k >= SB_DIFF_CONTEXT ? k - SB_DIFF_CONTEXT : 0;
        size_t end = k;   /* extend while changes are within 2*context of each other */
        for (;;) {
            while (end < count && ops[end].op != ' ') ++end;
            size_t gap = end;
            while (gap < count && ops[gap].op == ' ' && gap - end < 2 * SB_DIFF_CONTEXT) ++gap;
            if (gap < count && ops[gap].op != ' ') { end = gap; continue; }
            end = end + SB_DIFF_CONTEXT < count ? end + SB_DIFF_CONTEXT : count;
            break;
        }
        size_t a_start = 0, b_start = 0, a_count = 0, b_count = 0;
        for (size_t x = 0; x < start; ++x) { if (ops[x].op != '+') ++a_start; if (ops[x].op != '-') ++b_start; }
        for (size_t x = start; x < end; ++x) { if (ops[x].op != '+') ++a_count; if (ops[x].op != '-') ++b_count; }
        buf_fmt(&out, "@@ -%zu,%zu +%zu,%zu @@\n", a_count ? a_start + 1 : a_start, a_count,
                b_count ? b_start + 1 : b_start, b_count);
        for (size_t x = start; x < end; ++x) {
            const Op *op = &ops[x];
            if (op->op == '+') emit_line(&out, '+', &lb.v[op->bi], op->bi == lb.n - 1 && !lb.final_newline);
            else if (op->op == '-') emit_line(&out, '-', &la.v[op->ai], op->ai == la.n - 1 && !la.final_newline);
            else emit_line(&out, ' ', &la.v[op->ai], op->ai == la.n - 1 && !la.final_newline);
        }
        k = end;
    }
    result = out.s;
done:
    free(table);
    free(ops);
    free(la.v);
    free(lb.v);
    return result;
}
