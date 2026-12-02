/* Offscreen renderer: determinism (golden hashes), HTML subset and sanitizing,
   masking, semantic tree against the text dump, PNG round trip, diff, scale,
   benchmark. Golden hashes are printed with ASGEND_UI_GOLDEN_PRINT=1. */
#include "ui_render.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <zlib.h>

static const char *HTML =
    "<h1>Report</h1><p>Plain <b>bold</b> and <i>italic</i>, <code>code</code>, a <a href=\"https://x\">link</a>.</p>"
    "<script>alert(1)</script><style>p{}</style>"
    "<ul><li>first</li><li>second &amp; third</li></ul><ol><li>one</li><li>two</li></ol>"
    "<table><tr><th>Name</th><th>Value</th></tr><tr><td>alpha</td><td>1</td></tr><tr><td>beta</td><td>22</td></tr></table>"
    "<pre>x = 1\n  y = 2</pre><hr><p>Пароль: <span data-secret>hunter2</span>, api_key=sk-abcdefghijklmnop1234</p>"
    "<input type=\"password\" value=\"topsecret\" aria-label=\"Password\"><img src=\"a.png\"><h3>Skip</h3>"
    "<p onclick=\"evil()\">Кириллица — работает…</p>";

static const char *golden(const char *name) {
    /* name -> expected sha256 of the pixels; update when the renderer changes on purpose. */
    static const char *const table[][2] = {
        {"text-dark", "f6bd4ca01aafa04fc6dacf760d56cc2aa612264a03cd03d1a39efb580cd9c824"},
        {"html-dark", "d7ca90359e943d7aa0e0ac8bcab8ec3e47f7005d5def0185c037d0ef17aaa013"},
        {"html-light", "224e7cc9b811ba0fa5e3db211d590fbc248a937066c1b054cb836c8c018b2bbf"},
        {"status-dark", "177490db1a9ab94c21f2d1e1417f2900f157d1f2963b8f885eb216f9a4841a0e"},
    };
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); ++i) if (!strcmp(table[i][0], name)) return table[i][1];
    return "";
}

static void check_golden(const char *name, const UiImage *img) {
    char hash[65];
    ui_image_hash(img, hash);
    if (getenv("ASGEND_UI_GOLDEN_PRINT")) { printf("golden %s %s\n", name, hash); return; }
    if (strcmp(hash, golden(name)) != 0) {
        fprintf(stderr, "golden mismatch for %s: %s (expected %s)\n", name, hash, golden(name));
        assert(!"golden mismatch");
    }
}

/* Decode our own PNG (RGB8, Sub filter) and compare with the pixels. */
static void png_round_trip(const UiImage *img) {
    size_t n = 0;
    unsigned char *png = ui_png_encode(img, &n);
    assert(png && n > 57 && !memcmp(png, "\x89PNG\r\n\x1a\n", 8));
    size_t pos = 8, zcap = 0, zlen = 0;
    unsigned char *z = NULL;
    while (pos + 12 <= n) {
        unsigned len = (unsigned)png[pos] << 24 | (unsigned)png[pos + 1] << 16 | (unsigned)png[pos + 2] << 8 | png[pos + 3];
        const unsigned char *type = png + pos + 4, *data = png + pos + 8;
        unsigned crc = (unsigned)data[len] << 24 | (unsigned)data[len + 1] << 16 | (unsigned)data[len + 2] << 8 | data[len + 3];
        assert(crc == (unsigned)crc32(crc32(0, type, 4), data, len));
        if (!memcmp(type, "IHDR", 4)) assert(data[8] == 8 && data[9] == 2);
        if (!memcmp(type, "IDAT", 4)) {
            if (zlen + len > zcap) { zcap = (zlen + len) * 2; z = realloc(z, zcap); }
            memcpy(z + zlen, data, len);
            zlen += len;
        }
        pos += 12 + len;
    }
    size_t stride = (size_t)img->width * 3;
    uLongf raw_len = (uLongf)((stride + 1) * img->height);
    unsigned char *raw = malloc(raw_len);
    assert(uncompress(raw, &raw_len, z, zlen) == Z_OK);
    for (int y = 0; y < img->height; ++y) {
        unsigned char *row = raw + (stride + 1) * (size_t)y;
        assert(row[0] == 1);
        for (size_t i = 0; i < stride; ++i) {
            if (i >= 3) row[1 + i] = (unsigned char)(row[1 + i] + row[1 + i - 3]);
            assert(row[1 + i] == img->rgb[stride * (size_t)y + i]);
        }
    }
    free(raw);
    free(z);
    char err[128] = "";
    UiImage *decoded = ui_png_decode(png, n, err, sizeof(err));
    assert(decoded && decoded->width == img->width && decoded->height == img->height);
    assert(!memcmp(decoded->rgb, img->rgb, (size_t)img->width * img->height * 3));
    ui_image_free(decoded);
    assert(!ui_png_decode((const unsigned char *)"not a png at all, really not one", 33, err, sizeof(err)) && strstr(err, "PNG"));
    free(png);
}

static json_object *find_role(json_object *tree, const char *role, int nth) {
    json_object *nodes = json_object_object_get(tree, "nodes");
    for (size_t i = 0; i < json_object_array_length(nodes); ++i) {
        json_object *n = json_object_array_get_idx(nodes, i);
        if (!strcmp(json_object_get_string(json_object_object_get(n, "role")), role) && nth-- == 0) return n;
    }
    return NULL;
}

int main(void) {
    /* text panel */
    UiPanel text_panel = {.title = "Notes", .kind = "text", .content = "line one\nline two is longer\n\ttab", .owner = "example.notes", .focused = true};
    UiScreen *s = ui_render_panel(&text_panel, 40, 0);
    char *dump = ui_screen_text(s);
    assert(strstr(dump, " Notes ") && strstr(dump, "line one") && strstr(dump, "example.notes"));
    UiImage *img = ui_rasterize(s, UI_THEME_DARK);
    assert(img->width == 40 * ui_cell_width() && img->height == s->rows * ui_cell_height());
    check_golden("text-dark", img);
    png_round_trip(img);
    /* determinism */
    UiScreen *again = ui_render_panel(&text_panel, 40, 0);
    UiImage *img2 = ui_rasterize(again, UI_THEME_DARK);
    UiDiff d;
    UiImage *diff = ui_image_diff(img, img2, &d);
    assert(d.changed_pixels == 0 && d.w == 0 && ui_screen_diff_cells(s, again) == 0);
    ui_image_free(diff); ui_image_free(img2); ui_screen_free(again); free(dump); ui_image_free(img); ui_screen_free(s);

    /* HTML panel */
    UiPanel html_panel = {.title = "Report", .badge = "3", .kind = "html", .content = HTML, .owner = "example.report", .focused = true};
    s = ui_render_panel(&html_panel, 60, 0);
    dump = ui_screen_text(s);
    assert(!strstr(dump, "alert") && !strstr(dump, "p{}") && !strstr(dump, "evil"));
    assert(s->removed == 2);
    assert(!strstr(dump, "hunter2") && !strstr(dump, "topsecret") && !strstr(dump, "abcdefghijklmnop"));
    assert(strstr(dump, "api_key=\xe2\x80\xa2"));       /* the name stays, the value is masked */
    assert(strstr(dump, "Кириллица — работает…"));
    assert(strstr(dump, "\xe2\x80\xa2 first") && strstr(dump, "1. one") && strstr(dump, "second & third"));
    assert(strstr(dump, "Name") && strstr(dump, "\xe2\x94\x82") && strstr(dump, "[image: ?]"));
    assert(s->masked >= 7 + 9 + 16);
    json_object *tree = ui_screen_tree(s, 1.0);
    json_object *h1 = find_role(tree, "heading", 0), *link = find_role(tree, "link", 0), *table = find_role(tree, "table", 0);
    assert(h1 && !strcmp(json_object_get_string(json_object_object_get(h1, "text")), "Report"));
    assert(json_object_get_int(json_object_object_get(h1, "level")) == 1);
    assert(link && !strcmp(json_object_get_string(json_object_object_get(link, "href")), "https://x"));
    assert(table && json_object_get_int(json_object_object_get(table, "rows")) == 3 && json_object_get_int(json_object_object_get(table, "columns")) == 2);
    json_object *input = find_role(tree, "input", 0);
    assert(input && json_object_get_boolean(json_object_object_get(input, "masked")));
    /* Every node's text is where its rectangle says (first row, first chars). */
    json_object *nodes = json_object_object_get(tree, "nodes");
    int checked = 0;
    for (size_t i = 0; i < json_object_array_length(nodes); ++i) {
        json_object *n = json_object_array_get_idx(nodes, i);
        const char *role = json_object_get_string(json_object_object_get(n, "role"));
        const char *t = json_object_get_string(json_object_object_get(n, "text"));
        if (!t || !*t || !strcmp(role, "listitem")) continue;
        int x = json_object_get_int(json_object_object_get(n, "x")), y = json_object_get_int(json_object_object_get(n, "y"));
        const char *line = dump;
        for (int r = 0; r < y; ++r) line = strchr(line, '\n') + 1;
        /* skip x cells (UTF-8) */
        const char *p = line;
        for (int c = 0; c < x && *p && *p != '\n'; ++c) { ++p; while ((*p & 0xC0) == 0x80) ++p; }
        char first[8] = "";
        size_t k = 0;
        for (const char *q = t; *q && k < 3; ++q, ++k) first[k] = *q;
        first[k] = '\0';
        if (strncmp(p, first, strlen(first)) != 0) fprintf(stderr, "node %s '%s' not at %d,%d: '%.20s'\n", role, t, x, y, p);
        assert(strncmp(p, first, strlen(first)) == 0);
        ++checked;
    }
    assert(checked >= 15);
    json_object *issues = json_object_object_get(tree, "issues");
    const char *issues_text = json_object_to_json_string(issues);
    assert(strstr(issues_text, "image_without_alt") && strstr(issues_text, "heading_order") && strstr(issues_text, "removed_elements"));
    json_object_put(tree);
    img = ui_rasterize(s, UI_THEME_DARK);
    check_golden("html-dark", img);
    UiImage *light = ui_rasterize(s, UI_THEME_LIGHT);
    check_golden("html-light", light);
    png_round_trip(light);
    /* diff: change one word */
    html_panel.content = "<h1>Report</h1><p>Changed</p>";
    UiScreen *s2 = ui_render_panel(&html_panel, 60, 0);
    UiImage *img3 = ui_rasterize(s2, UI_THEME_DARK);
    diff = ui_image_diff(img, img3, &d);
    assert(d.changed_pixels > 0 && d.y > 0 && d.w > 0);
    assert(ui_screen_diff_cells(s, s2) > 0);
    /* scale and crop */
    UiImage *half = ui_image_scale(img, 0.5);
    assert(half->width == (img->width + 1) / 2 || half->width == img->width / 2);
    UiImage *crop = ui_image_crop(img, 10, 10, 50, 40);
    assert(crop->width == 50 && crop->height == 40 && !memcmp(crop->rgb, img->rgb + ((size_t)10 * img->width + 10) * 3, 150));
    ui_image_free(half); ui_image_free(crop); ui_image_free(diff); ui_image_free(img3); ui_screen_free(s2);
    ui_image_free(light); ui_image_free(img); free(dump); ui_screen_free(s);

    /* fixed viewport clips and reports it */
    html_panel.content = HTML;
    s = ui_render_panel(&html_panel, 60, 8);
    assert(s->rows == 8);
    tree = ui_screen_tree(s, 2.0);
    assert(strstr(json_object_to_json_string(json_object_object_get(tree, "issues")), "clipped"));
    json_object_put(tree);
    ui_screen_free(s);

    /* status bar */
    json_object *items = json_tokener_parse("[{\"item_id\":\"a/x\",\"text\":\"ready\",\"tone\":\"success\"},"
                                            "{\"item_id\":\"b/y\",\"text\":\"token=abcdef123456\",\"tone\":\"warning\"}]");
    s = ui_render_status(items, 50);
    dump = ui_screen_text(s);
    assert(strstr(dump, "ready") && strstr(dump, "token=\xe2\x80\xa2") && !strstr(dump, "abcdef"));
    img = ui_rasterize(s, UI_THEME_DARK);
    check_golden("status-dark", img);
    ui_image_free(img); free(dump); ui_screen_free(s); json_object_put(items);

    /* benchmark: render + rasterize + PNG of the HTML panel at 100 columns */
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    size_t bytes = 0;
    const int rounds = 50;
    for (int i = 0; i < rounds; ++i) {
        UiScreen *bs = ui_render_panel(&html_panel, 100, 0);
        UiImage *bi = ui_rasterize(bs, UI_THEME_DARK);
        unsigned char *png = ui_png_encode(bi, &bytes);
        free(png); ui_image_free(bi); ui_screen_free(bs);
    }
    clock_gettime(CLOCK_MONOTONIC, &b);
    double ms = ((double)(b.tv_sec - a.tv_sec) * 1e3 + (double)(b.tv_nsec - a.tv_nsec) / 1e6) / rounds;
    printf("benchmark: HTML panel 100 columns -> PNG %.2f ms, %zu bytes\n", ms, bytes);
    puts("ui_render tests passed");
    return 0;
}
