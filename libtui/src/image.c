/* Images: RGBA buffers, PNG (stored deflate), kitty / sixel / iTerm2 encoders. */
#include "internal.h"

#include <stdlib.h>
#include <string.h>

TuiImage *tui_image_new(int width, int height) {
    if (width <= 0 || height <= 0 || width > 16384 || height > 16384) return NULL;
    TuiImage *image = calloc(1, sizeof(*image));
    if (!image) return NULL;
    image->rgba = calloc((size_t)width * (size_t)height, 4);
    if (!image->rgba) { free(image); return NULL; }
    image->width = width;
    image->height = height;
    return image;
}

void tui_image_free(TuiImage *image) {
    if (!image) return;
    free(image->rgba);
    free(image);
}

long tui_image_compare(const TuiImage *a, const TuiImage *b, int tolerance, int *max_delta) {
    if (max_delta) *max_delta = 0;
    if (!a || !b) return -1;
    if (a->width != b->width || a->height != b->height) return -1;
    long differing = 0;
    int worst = 0;
    size_t n = (size_t)a->width * (size_t)a->height;
    for (size_t i = 0; i < n; ++i) {
        int delta = 0;
        for (int c = 0; c < 3; ++c) {
            int d = abs((int)a->rgba[i * 4 + (size_t)c] - (int)b->rgba[i * 4 + (size_t)c]);
            if (d > delta) delta = d;
        }
        if (delta > worst) worst = delta;
        if (delta > tolerance) ++differing;
    }
    if (max_delta) *max_delta = worst;
    return differing;
}

/* ---------------------------------------------------------------- PNG */

static uint32_t crc_table[256];
static pthread_once_t crc_once = PTHREAD_ONCE_INIT;

static void crc_init(void) {
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        crc_table[i] = c;
    }
}

static uint32_t crc32_update(uint32_t crc, const unsigned char *data, size_t n) {
    (void)pthread_once(&crc_once, crc_init);
    crc = ~crc;
    for (size_t i = 0; i < n; ++i) crc = crc_table[(crc ^ data[i]) & 0xff] ^ (crc >> 8);
    return ~crc;
}

static void put32(unsigned char *p, uint32_t v) {
    p[0] = (unsigned char)(v >> 24); p[1] = (unsigned char)(v >> 16);
    p[2] = (unsigned char)(v >> 8); p[3] = (unsigned char)v;
}

static void chunk(TuiOut *out, const char *type, const unsigned char *data, size_t n) {
    unsigned char head[8];
    put32(head, (uint32_t)n);
    memcpy(head + 4, type, 4);
    tui_out_put(out, (const char *)head, 8);
    if (n) tui_out_put(out, (const char *)data, n);
    uint32_t crc = crc32_update(0, head + 4, 4);
    crc = crc32_update(crc, data, n);
    unsigned char tail[4];
    put32(tail, crc);
    tui_out_put(out, (const char *)tail, 4);
}

unsigned char *tui_png_encode(const TuiImage *image, size_t *length) {
    if (!image) return NULL;
    size_t row = (size_t)image->width * 4 + 1;
    size_t raw_size = row * (size_t)image->height;
    unsigned char *raw = malloc(raw_size);
    if (!raw) return NULL;
    for (int y = 0; y < image->height; ++y) {
        raw[(size_t)y * row] = 0;
        memcpy(raw + (size_t)y * row + 1, image->rgba + (size_t)y * (size_t)image->width * 4, row - 1);
    }
    /* zlib stream of stored blocks */
    size_t blocks = (raw_size + 65534) / 65535;
    if (blocks == 0) blocks = 1;
    size_t z_size = 2 + raw_size + blocks * 5 + 4;
    unsigned char *z = malloc(z_size);
    if (!z) { free(raw); return NULL; }
    size_t o = 0;
    z[o++] = 0x78; z[o++] = 0x01;
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < raw_size; ++i) { a = (a + raw[i]) % 65521; b = (b + a) % 65521; }
    size_t pos = 0;
    do {
        size_t n = raw_size - pos > 65535 ? 65535 : raw_size - pos;
        z[o++] = pos + n >= raw_size ? 1 : 0;
        z[o++] = (unsigned char)(n & 0xff); z[o++] = (unsigned char)(n >> 8);
        z[o++] = (unsigned char)(~n & 0xff); z[o++] = (unsigned char)((~n >> 8) & 0xff);
        memcpy(z + o, raw + pos, n);
        o += n;
        pos += n;
    } while (pos < raw_size);
    put32(z + o, (b << 16) | a);
    o += 4;
    free(raw);

    TuiOut out = {0};
    tui_out_put(&out, "\x89PNG\r\n\x1a\n", 8);
    unsigned char ihdr[13];
    put32(ihdr, (uint32_t)image->width);
    put32(ihdr + 4, (uint32_t)image->height);
    ihdr[8] = 8; ihdr[9] = 6; ihdr[10] = 0; ihdr[11] = 0; ihdr[12] = 0;
    chunk(&out, "IHDR", ihdr, 13);
    chunk(&out, "IDAT", z, o);
    chunk(&out, "IEND", NULL, 0);
    free(z);
    if (out.failed) { tui_out_free(&out); return NULL; }
    if (length) *length = out.length;
    return (unsigned char *)out.data;
}

/* ---------------------------------------------------------------- kitty */

char *tui_kitty_encode(const TuiImage *image, unsigned id, int cols, int rows, size_t *length) {
    if (!image) return NULL;
    size_t b64_len = 0;
    char *b64 = tui_base64(image->rgba, (size_t)image->width * (size_t)image->height * 4, &b64_len);
    if (!b64) return NULL;
    TuiOut out = {0};
    const size_t chunk_size = 4096;
    for (size_t pos = 0; pos < b64_len || pos == 0; pos += chunk_size) {
        size_t n = b64_len - pos > chunk_size ? chunk_size : b64_len - pos;
        bool more = pos + n < b64_len;
        if (pos == 0)
            tui_out_fmt(&out, "\x1b_Ga=T,f=32,s=%d,v=%d,c=%d,r=%d,i=%u,C=1,q=2,m=%d;", image->width,
                        image->height, cols, rows, id, more ? 1 : 0);
        else
            tui_out_fmt(&out, "\x1b_Gm=%d;", more ? 1 : 0);
        tui_out_put(&out, b64 + pos, n);
        tui_out_str(&out, "\x1b\\");
        if (!more) break;
    }
    free(b64);
    if (out.failed) { tui_out_free(&out); return NULL; }
    if (length) *length = out.length;
    return out.data;
}

/* ---------------------------------------------------------------- iTerm2 */

char *tui_iterm2_encode(const TuiImage *image, int cols, int rows, size_t *length) {
    size_t png_len = 0;
    unsigned char *png = tui_png_encode(image, &png_len);
    if (!png) return NULL;
    size_t b64_len = 0;
    char *b64 = tui_base64(png, png_len, &b64_len);
    free(png);
    if (!b64) return NULL;
    TuiOut out = {0};
    tui_out_fmt(&out, "\x1b]1337;File=inline=1;size=%zu;width=%d;height=%d;preserveAspectRatio=1:", png_len,
                cols, rows);
    tui_out_put(&out, b64, b64_len);
    tui_out_str(&out, "\x07");
    free(b64);
    if (out.failed) { tui_out_free(&out); return NULL; }
    if (length) *length = out.length;
    return out.data;
}

/* ---------------------------------------------------------------- sixel */

/* Palette: 6 x 7 x 6 RGB levels (252 colors); deterministic, no dithering. */
static int sixel_index(const uint8_t *px) {
    int r = (px[0] * 5 + 127) / 255, g = (px[1] * 6 + 127) / 255, b = (px[2] * 5 + 127) / 255;
    return (r * 7 + g) * 6 + b;
}

char *tui_sixel_encode(const TuiImage *image, size_t *length) {
    if (!image) return NULL;
    int w = image->width, h = image->height;
    TuiOut out = {0};
    tui_out_fmt(&out, "\x1bP0;1;0q\"1;1;%d;%d", w, h);
    bool used[252] = {false};
    for (size_t i = 0; i < (size_t)w * (size_t)h; ++i)
        if (image->rgba[i * 4 + 3] >= 128) used[sixel_index(image->rgba + i * 4)] = true;
    for (int c = 0; c < 252; ++c) {
        if (!used[c]) continue;
        int r = c / 42, g = (c / 6) % 7, b = c % 6;
        tui_out_fmt(&out, "#%d;2;%d;%d;%d", c, r * 100 / 5, g * 100 / 6, b * 100 / 5);
    }
    unsigned char *bits = malloc((size_t)w);
    if (!bits) { tui_out_free(&out); return NULL; }
    for (int band = 0; band < h; band += 6) {
        bool band_used[252] = {false};
        for (int y = band; y < band + 6 && y < h; ++y)
            for (int x = 0; x < w; ++x) {
                const uint8_t *px = image->rgba + ((size_t)y * (size_t)w + (size_t)x) * 4;
                if (px[3] >= 128) band_used[sixel_index(px)] = true;
            }
        bool first = true;
        for (int c = 0; c < 252; ++c) {
            if (!band_used[c]) continue;
            for (int x = 0; x < w; ++x) {
                unsigned v = 0;
                for (int k = 0; k < 6 && band + k < h; ++k) {
                    const uint8_t *px = image->rgba + ((size_t)(band + k) * (size_t)w + (size_t)x) * 4;
                    if (px[3] >= 128 && sixel_index(px) == c) v |= 1u << k;
                }
                bits[x] = (unsigned char)(63 + v);
            }
            if (!first) tui_out_str(&out, "$");
            first = false;
            tui_out_fmt(&out, "#%d", c);
            for (int x = 0; x < w;) {
                int run = 1;
                while (x + run < w && bits[x + run] == bits[x]) ++run;
                if (run > 3) tui_out_fmt(&out, "!%d%c", run, bits[x]);
                else for (int k = 0; k < run; ++k) tui_out_put(&out, (const char *)&bits[x], 1);
                x += run;
            }
        }
        tui_out_str(&out, "-");
    }
    free(bits);
    tui_out_str(&out, "\x1b\\");
    if (out.failed) { tui_out_free(&out); return NULL; }
    if (length) *length = out.length;
    return out.data;
}
