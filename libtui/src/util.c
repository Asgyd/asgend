/* Clock, errors, output buffers, base64. */
#include "internal.h"

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

uint64_t tui_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

void tui_errf(char *err, size_t size, const char *fmt, ...) {
    if (!err || size == 0) return;
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(err, size, fmt, ap);
    va_end(ap);
}

void tui_out_reserve(TuiOut *out, size_t extra) {
    if (out->failed || out->length + extra + 1 <= out->capacity) return;
    size_t cap = out->capacity ? out->capacity : 4096;
    while (cap < out->length + extra + 1) cap *= 2;
    char *next = realloc(out->data, cap);
    if (!next) { out->failed = true; return; }
    out->data = next;
    out->capacity = cap;
}

void tui_out_put(TuiOut *out, const char *data, size_t length) {
    tui_out_reserve(out, length);
    if (out->failed) return;
    memcpy(out->data + out->length, data, length);
    out->length += length;
    out->data[out->length] = '\0';
}

void tui_out_str(TuiOut *out, const char *text) { tui_out_put(out, text, strlen(text)); }

void tui_out_fmt(TuiOut *out, const char *fmt, ...) {
    char small[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(small, sizeof(small), fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n < sizeof(small)) { tui_out_put(out, small, (size_t)n); return; }
    tui_out_reserve(out, (size_t)n);
    if (out->failed) return;
    va_start(ap, fmt);
    (void)vsnprintf(out->data + out->length, (size_t)n + 1, fmt, ap);
    va_end(ap);
    out->length += (size_t)n;
}

void tui_out_free(TuiOut *out) {
    free(out->data);
    memset(out, 0, sizeof(*out));
}

char *tui_base64(const unsigned char *data, size_t length, size_t *out_length) {
    static const char table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t n = 4 * ((length + 2) / 3);
    char *out = malloc(n + 1);
    if (!out) return NULL;
    size_t o = 0;
    for (size_t i = 0; i < length; i += 3) {
        uint32_t v = (uint32_t)data[i] << 16;
        if (i + 1 < length) v |= (uint32_t)data[i + 1] << 8;
        if (i + 2 < length) v |= data[i + 2];
        out[o++] = table[(v >> 18) & 63];
        out[o++] = table[(v >> 12) & 63];
        out[o++] = i + 1 < length ? table[(v >> 6) & 63] : '=';
        out[o++] = i + 2 < length ? table[v & 63] : '=';
    }
    out[o] = '\0';
    if (out_length) *out_length = o;
    return out;
}
