/* asgend-mcp-ui: snapshots of Connector interfaces for models (spec §9.2).
 *
 * A model — including an agent that writes a Connector — sees what a tab,
 * panel or status bar of a Connector looks like and checks the layout
 * without a person. Functions (MCP tools primitive; results are image and
 * text content blocks):
 *
 *   ui_list_surfaces    surfaces: Connector tabs and the status bar
 *   ui_capture          PNG of a surface or a region; tree attached by default
 *   ui_capture_sequence frames over time (only changed frames are returned)
 *   ui_capture_diff     before/after: highlighted changes, pixel/cell counts, changed rows
 *   ui_snapshot_tree    semantic tree and text dump (cheap, no image)
 *   ui_render_headless  render a Connector's tabs from its directory, without a client
 *   ui_interact         run a command / open a file, then capture (needs --allow-interact)
 *
 * Surfaces come from the daemon (ui.panels.list, ui.status.list); headless
 * renders run the Connector on `asgend-connector panels` (a mock host). The
 * offscreen renderer (src/ui_render) is deterministic; secrets are masked;
 * everything is deny-by-default (--allow), size and rate limited, audited,
 * and snapshots live only in memory.
 */
#include "mcp_server.h"
#include "ui_render.h"

#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SERVER_NAME "asgend-mcp-ui"
#define SERVER_VERSION "0.6.0"
#define MAX_ALLOW 32
#define SNAPSHOTS 32
#define DEFAULT_WIDTH 900

#define jstr mcp_str
#define get_str mcp_get_str

static const char *INSTRUCTIONS =
    "Snapshots of ASGEND Connector interfaces. List surfaces with ui_list_surfaces, look at one with ui_capture "
    "(image plus semantic tree), compare before/after a change with ui_capture_diff, read the tree alone with "
    "ui_snapshot_tree (cheap). While writing a Connector: asgend-connector check, then ui_render_headless on its "
    "directory, fix, render again and ui_capture_diff the two snapshot ids.";

/* ---------- configuration ---------- */

static struct {
    char allow[MAX_ALLOW][96];
    int allow_count;
    bool allow_interact;
    long max_pixels;
    long max_bytes;
    int rate_per_minute;
    int max_frames;
    char audit_path[PATH_MAX];
    char connector_tool[PATH_MAX];
} cfg = {.max_pixels = 4000000, .max_bytes = 1000000, .rate_per_minute = 60, .max_frames = 20};

static pthread_mutex_t state_mutex = PTHREAD_MUTEX_INITIALIZER;

static bool allowed(const char *owner) {
    for (int i = 0; owner && i < cfg.allow_count; ++i)
        if (!strcmp(cfg.allow[i], "*") || !strcmp(cfg.allow[i], owner) || fnmatch(cfg.allow[i], owner, 0) == 0) return true;
    return false;
}

/* ---------- rate limit and audit ---------- */

static time_t capture_times[1024];
static int capture_head;

static bool rate_take(int count, char *why, size_t why_size) {
    pthread_mutex_lock(&state_mutex);
    time_t now = time(NULL);
    int recent = 0;
    for (int i = 0; i < 1024; ++i) if (capture_times[i] && now - capture_times[i] < 60) ++recent;
    bool ok = recent + count <= cfg.rate_per_minute;
    if (ok) for (int i = 0; i < count; ++i) { capture_times[capture_head] = now; capture_head = (capture_head + 1) % 1024; }
    pthread_mutex_unlock(&state_mutex);
    if (!ok) (void)snprintf(why, why_size, "rate limit: at most %d snapshots per minute; wait and retry", cfg.rate_per_minute);
    return ok;
}

static void audit(const char *tool, const char *surface, const char *owner, int width, int height, size_t bytes, int masked, const char *outcome) {
    if (!cfg.audit_path[0]) return;
    json_object *row = json_object_new_object();
    char stamp[32];
    time_t t = time(NULL);
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(stamp, sizeof(stamp), "%Y-%m-%dT%H:%M:%SZ", &tm);
    json_object_object_add(row, "ts", jstr(stamp));
    json_object_object_add(row, "tool", jstr(tool));
    json_object_object_add(row, "surface", jstr(surface));
    json_object_object_add(row, "owner", jstr(owner));
    json_object_object_add(row, "width", json_object_new_int(width));
    json_object_object_add(row, "height", json_object_new_int(height));
    json_object_object_add(row, "bytes", json_object_new_int64((int64_t)bytes));
    json_object_object_add(row, "masked_cells", json_object_new_int(masked));
    json_object_object_add(row, "outcome", jstr(outcome));
    const char *line = json_object_to_json_string_ext(row, JSON_C_TO_STRING_PLAIN);
    pthread_mutex_lock(&state_mutex);
    int fd = open(cfg.audit_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd >= 0) {
        size_t n = strlen(line);
        if (write(fd, line, n) != (ssize_t)n || write(fd, "\n", 1) != 1) { /* best effort */ }
        close(fd);
    }
    pthread_mutex_unlock(&state_mutex);
    json_object_put(row);
}

/* ---------- base64 ---------- */

static char *base64_encode(const unsigned char *data, size_t n) {
    static const char table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    char *out = malloc(4 * ((n + 2) / 3) + 1), *p = out;
    if (!out) return NULL;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)data[i] << 16 | (i + 1 < n ? (uint32_t)data[i + 1] << 8 : 0) | (i + 2 < n ? data[i + 2] : 0);
        *p++ = table[v >> 18 & 63];
        *p++ = table[v >> 12 & 63];
        *p++ = i + 1 < n ? table[v >> 6 & 63] : '=';
        *p++ = i + 2 < n ? table[v & 63] : '=';
    }
    *p = '\0';
    return out;
}

static unsigned char *base64_decode(const char *text, size_t *length) {
    size_t n = strlen(text);
    unsigned char *out = malloc(n / 4 * 3 + 3);
    if (!out) return NULL;
    size_t used = 0;
    uint32_t acc = 0;
    int bits = 0;
    for (const char *p = text; *p; ++p) {
        int v = *p >= 'A' && *p <= 'Z' ? *p - 'A' : *p >= 'a' && *p <= 'z' ? *p - 'a' + 26 : *p >= '0' && *p <= '9' ? *p - '0' + 52 :
                *p == '+' ? 62 : *p == '/' ? 63 : -1;
        if (v < 0) continue;
        acc = acc << 6 | (uint32_t)v;
        bits += 6;
        if (bits >= 8) { bits -= 8; out[used++] = (unsigned char)(acc >> bits & 0xFF); }
    }
    *length = used;
    return out;
}

/* ---------- snapshots (memory only) ---------- */

typedef struct {
    bool used;
    char id[24];
    char surface[200];
    char owner[96];
    UiScreen *screen;     /* NULL for a Connector-supplied image */
    UiImage *image;       /* full-size image */
    char *text;
} Snapshot;

static Snapshot snapshots[SNAPSHOTS];
static unsigned long snapshot_serial;

static void snapshot_clear(Snapshot *s) {
    ui_screen_free(s->screen);
    ui_image_free(s->image);
    free(s->text);
    memset(s, 0, sizeof(*s));
}

/* Takes ownership of screen and image. Returns the id (static buffer copy in out). */
static void snapshot_store(const char *surface, const char *owner, UiScreen *screen, UiImage *image, char out[24]) {
    pthread_mutex_lock(&state_mutex);
    Snapshot *slot = &snapshots[snapshot_serial % SNAPSHOTS];
    snapshot_clear(slot);
    slot->used = true;
    (void)snprintf(slot->id, sizeof(slot->id), "snap-%lu", ++snapshot_serial);
    (void)snprintf(slot->surface, sizeof(slot->surface), "%s", surface);
    (void)snprintf(slot->owner, sizeof(slot->owner), "%s", owner ? owner : "");
    slot->screen = screen;
    slot->image = image;
    slot->text = screen ? ui_screen_text(screen) : NULL;
    (void)snprintf(out, 24, "%s", slot->id);
    pthread_mutex_unlock(&state_mutex);
}

/* Copies of a snapshot's screen text and image (caller frees). */
static bool snapshot_get(const char *id, UiImage **image, char **text, UiScreen **screen_copy_cells, char *owner, size_t owner_size) {
    bool found = false;
    pthread_mutex_lock(&state_mutex);
    for (int i = 0; i < SNAPSHOTS && !found; ++i) {
        Snapshot *s = &snapshots[i];
        if (!s->used || strcmp(s->id, id) != 0) continue;
        found = true;
        *image = calloc(1, sizeof(UiImage));
        (*image)->width = s->image->width;
        (*image)->height = s->image->height;
        (*image)->rgb = malloc((size_t)s->image->width * s->image->height * 3);
        memcpy((*image)->rgb, s->image->rgb, (size_t)s->image->width * s->image->height * 3);
        *text = s->text ? strdup(s->text) : NULL;
        if (screen_copy_cells && s->screen) {
            UiScreen *c = calloc(1, sizeof(UiScreen));
            c->cols = s->screen->cols;
            c->rows = s->screen->rows;
            c->cells = malloc((size_t)c->cols * c->rows * sizeof(UiCell));
            memcpy(c->cells, s->screen->cells, (size_t)c->cols * c->rows * sizeof(UiCell));
            *screen_copy_cells = c;
        } else if (screen_copy_cells) *screen_copy_cells = NULL;
        (void)snprintf(owner, owner_size, "%s", s->owner);
    }
    pthread_mutex_unlock(&state_mutex);
    return found;
}

/* ---------- surfaces ---------- */

typedef struct {
    char id[200];
    char owner[96];
    char kind[16];        /* panel | status_bar */
    json_object *panel;   /* the panel object from the daemon (borrowed from list) */
    json_object *status;  /* status items (allowed only) */
} Surface;

/* The surfaces the caller may see. Returns the daemon's panel list (caller puts). */
static json_object *load_surfaces(Surface *out, int *count, int cap, char *why, size_t why_size) {
    *count = 0;
    json_object *request = json_object_new_object();
    json_object_object_add(request, "op", jstr("ui_panels"));
    json_object *panels = mcp_daemon_call(request, 15);
    if (!mcp_reply_ok(panels)) {
        (void)snprintf(why, why_size, "daemon: %s", get_str(panels, "error") ? get_str(panels, "error") : "no answer");
        json_object_put(panels);
        return NULL;
    }
    json_object *list = json_object_object_get(panels, "panels");
    for (size_t i = 0; i < json_object_array_length(list) && *count < cap; ++i) {
        json_object *p = json_object_array_get_idx(list, i);
        const char *owner = get_str(p, "connector");
        if (!allowed(owner)) continue;
        Surface *s = &out[(*count)++];
        memset(s, 0, sizeof(*s));
        (void)snprintf(s->id, sizeof(s->id), "panel:%s", get_str(p, "panel_id"));
        (void)snprintf(s->owner, sizeof(s->owner), "%s", owner);
        (void)snprintf(s->kind, sizeof(s->kind), "panel");
        s->panel = p;
    }
    request = json_object_new_object();
    json_object_object_add(request, "op", jstr("ui_status_items"));
    json_object *items = mcp_daemon_call(request, 15);
    json_object *visible = json_object_new_array();
    char status_owners[96] = "";   /* the Connectors whose items are shown */
    json_object *all = json_object_object_get(items, "items");
    for (size_t i = 0; i < (json_object_is_type(all, json_type_array) ? json_object_array_length(all) : 0); ++i) {
        json_object *item = json_object_array_get_idx(all, i);
        char owner[96];
        (void)snprintf(owner, sizeof(owner), "%s", get_str(item, "item_id") ? get_str(item, "item_id") : "");
        char *slash = strchr(owner, '/');
        if (slash) *slash = '\0';
        if (!allowed(owner)) continue;
        json_object_array_add(visible, json_object_get(item));
        if (!strstr(status_owners, owner) && strlen(status_owners) + strlen(owner) + 2 < sizeof(status_owners))
            (void)snprintf(status_owners + strlen(status_owners), sizeof(status_owners) - strlen(status_owners), "%s%s",
                           status_owners[0] ? "," : "", owner);
    }
    json_object_put(items);
    if (json_object_array_length(visible) && *count < cap) {
        Surface *s = &out[(*count)++];
        memset(s, 0, sizeof(*s));
        (void)snprintf(s->id, sizeof(s->id), "status-bar");
        (void)snprintf(s->owner, sizeof(s->owner), "%s", status_owners);
        (void)snprintf(s->kind, sizeof(s->kind), "status_bar");
        s->status = visible;
    } else json_object_put(visible);
    return panels;
}

static void free_surfaces(Surface *s, int count, json_object *panels) {
    for (int i = 0; i < count; ++i) json_object_put(s[i].status);
    json_object_put(panels);
}

/* ---------- rendering a surface ---------- */

typedef struct {
    int width, height;        /* viewport in px; height 0 = natural */
    double scale;
    bool light;
    bool focused;
    int region[4];            /* x, y, w, h in px; w = 0: whole */
    bool include_tree;
    bool from_connector;      /* ask the Connector (ui.surface) even for text/html */
} CaptureOptions;

static int parse_options(json_object *args, CaptureOptions *o, char *why, size_t why_size) {
    *o = (CaptureOptions){.width = DEFAULT_WIDTH, .scale = 1.0, .focused = true, .include_tree = true};
    json_object *v = NULL;
    json_object *viewport = json_object_object_get(args, "viewport");
    if (json_object_object_get_ex(viewport, "width", &v)) o->width = json_object_get_int(v);
    if (json_object_object_get_ex(viewport, "height", &v)) o->height = json_object_get_int(v);
    if (json_object_object_get_ex(args, "scale", &v)) o->scale = json_object_get_double(v);
    const char *theme = get_str(args, "theme"), *format = get_str(args, "format"), *state = get_str(args, "state");
    o->light = theme && !strcmp(theme, "light");
    if (format && strcmp(format, "png") != 0) {
        (void)snprintf(why, why_size, "format \"%s\" is not available: use \"png\" (scale it down with \"scale\")", format);
        return -1;
    }
    if (state && strcmp(state, "focused") != 0 && strcmp(state, "unfocused") != 0) {
        (void)snprintf(why, why_size, "state must be \"focused\" or \"unfocused\"");
        return -1;
    }
    o->focused = !state || !strcmp(state, "focused");
    json_object *region = json_object_object_get(args, "region");
    if (region) {
        const char *keys[] = {"x", "y", "w", "h"};
        for (int i = 0; i < 4; ++i) o->region[i] = json_object_get_int(json_object_object_get(region, keys[i]));
        if (o->region[2] <= 0 || o->region[3] <= 0) { (void)snprintf(why, why_size, "region needs positive w and h"); return -1; }
    }
    if (json_object_object_get_ex(args, "include_tree", &v)) o->include_tree = json_object_get_boolean(v);
    if (json_object_object_get_ex(args, "source", &v)) o->from_connector = !strcmp(json_object_get_string(v), "connector");
    if (o->width < 200 || o->width > 3600 || o->height < 0 || o->height > 7200) {
        (void)snprintf(why, why_size, "viewport width must be 200..3600 px and height 0..7200 px (0 = natural)");
        return -1;
    }
    if (o->scale < 0.25 || o->scale > 2.0) { (void)snprintf(why, why_size, "scale must be 0.25..2"); return -1; }
    return 0;
}

/* Ask the panel's Connector (ui.surface): an image (capture) or a description. */
static json_object *ask_connector(const char *panel_id, const char *mode, const CaptureOptions *o) {
    json_object *request = json_object_new_object();
    json_object_object_add(request, "op", jstr("ui_surface"));
    json_object_object_add(request, "panel_id", jstr(panel_id));
    json_object_object_add(request, "mode", jstr(mode));
    json_object_object_add(request, "width", json_object_new_int(o->width));
    json_object_object_add(request, "height", json_object_new_int(o->height ? o->height : 600));
    json_object_object_add(request, "theme", jstr(o->light ? "light" : "dark"));
    json_object *reply = mcp_daemon_call(request, 30);
    if (!mcp_reply_ok(reply)) { json_object_put(reply); return NULL; }
    json_object *out = json_object_get(json_object_object_get(reply, !strcmp(mode, "capture") ? "capture" : "description"));
    json_object_put(reply);
    return out;
}

/* Render a panel object ({panel_id, connector, title, kind, text/html/url, badge}). */
static UiScreen *render_panel_object(json_object *panel, const CaptureOptions *o, json_object *description) {
    int cols = o->width / ui_cell_width(), rows = o->height ? o->height / ui_cell_height() : 0;
    const char *kind = get_str(panel, "kind");
    UiPanel p = {.title = get_str(panel, "title"), .badge = get_str(panel, "badge"), .owner = get_str(panel, "connector"),
                 .focused = o->focused, .kind = kind, .url = get_str(panel, "url")};
    if (description) {
        p.kind = get_str(description, "kind");
        p.content = get_str(description, !strcmp(p.kind ? p.kind : "", "html") ? "html" : "text");
        if (get_str(description, "title")) p.title = get_str(description, "title");
    } else {
        p.content = get_str(panel, kind && !strcmp(kind, "html") ? "html" : "text");
    }
    return ui_render_panel(&p, cols, rows);
}

typedef struct {
    UiScreen *screen;     /* NULL when the image came from the Connector */
    UiImage *image;       /* full size */
    json_object *tree;    /* tree for the returned scale */
    const char *source;   /* "renderer" | "connector_capture" | "connector_description" */
} Rendered;

static int render_surface(const Surface *s, const CaptureOptions *o, Rendered *out, char *why, size_t why_size) {
    memset(out, 0, sizeof(*out));
    if (!strcmp(s->kind, "status_bar")) {
        out->screen = ui_render_status(s->status, o->width / ui_cell_width());
        out->source = "renderer";
    } else {
        const char *kind = get_str(s->panel, "kind");
        const char *panel_id = get_str(s->panel, "panel_id");
        json_object *description = NULL;
        if ((kind && !strcmp(kind, "url")) || o->from_connector) {
            json_object *capture = ask_connector(panel_id, "capture", o);
            const char *data = capture ? get_str(capture, "data") : NULL;
            if (data) {
                size_t n = 0;
                unsigned char *png = base64_decode(data, &n);
                char err[160] = "";
                out->image = png ? ui_png_decode(png, n, err, sizeof(err)) : NULL;
                free(png);
                if (!out->image) {
                    (void)snprintf(why, why_size, "the Connector's capture is not a usable PNG: %s", err);
                    json_object_put(capture);
                    return -1;
                }
                /* Masked nodes of the Connector's own tree are blacked out. */
                json_object *nodes = json_object_object_get(json_object_object_get(capture, "tree"), "nodes");
                int masked = 0;
                for (size_t i = 0; json_object_is_type(nodes, json_type_array) && i < json_object_array_length(nodes); ++i) {
                    json_object *n2 = json_object_array_get_idx(nodes, i);
                    if (!json_object_get_boolean(json_object_object_get(n2, "masked"))) continue;
                    ui_image_fill(out->image, json_object_get_int(json_object_object_get(n2, "x")), json_object_get_int(json_object_object_get(n2, "y")),
                                  json_object_get_int(json_object_object_get(n2, "w")), json_object_get_int(json_object_object_get(n2, "h")), 0x31, 0x32, 0x44);
                    ++masked;
                }
                out->tree = json_object_new_object();
                json_object_object_add(out->tree, "nodes", json_object_is_type(nodes, json_type_array) ? json_object_get(nodes) : json_object_new_array());
                json_object_object_add(out->tree, "masked_nodes", json_object_new_int(masked));
                json_object_object_add(out->tree, "note", jstr("image and tree supplied by the Connector (ui.surface.capture)"));
                out->source = "connector_capture";
                json_object_put(capture);
                return 0;
            }
            json_object_put(capture);
            description = ask_connector(panel_id, "describe", o);
        }
        out->screen = render_panel_object(s->panel, o, description);
        out->source = description ? "connector_description" : "renderer";
        json_object_put(description);
    }
    if (!out->screen) { (void)snprintf(why, why_size, "rendering failed"); return -1; }
    long pixels = (long)out->screen->cols * ui_cell_width() * out->screen->rows * ui_cell_height();
    if (pixels > cfg.max_pixels) {
        (void)snprintf(why, why_size, "the surface is %ld pixels, above the limit of %ld: use a smaller viewport, a region or a fixed height",
                       pixels, cfg.max_pixels);
        ui_screen_free(out->screen);
        out->screen = NULL;
        return -1;
    }
    out->image = ui_rasterize(out->screen, o->light ? UI_THEME_LIGHT : UI_THEME_DARK);
    out->tree = ui_screen_tree(out->screen, o->scale);
    return 0;
}

/* Region, scale, then shrink until the PNG fits max_bytes. */
static unsigned char *encode_for_model(const UiImage *full, const CaptureOptions *o, double *scale_used, int *w, int *h, size_t *bytes,
                                       char *why, size_t why_size) {
    UiImage *base = NULL;
    if (o->region[2]) {
        base = ui_image_crop(full, o->region[0], o->region[1], o->region[2], o->region[3]);
        if (!base) { (void)snprintf(why, why_size, "the region is outside the surface (%dx%d)", full->width, full->height); return NULL; }
    }
    const UiImage *src = base ? base : full;
    double scale = o->scale;
    for (int attempt = 0; attempt < 12; ++attempt) {
        UiImage *scaled = scale == 1.0 ? NULL : ui_image_scale(src, scale);
        const UiImage *img = scaled ? scaled : src;
        unsigned char *png = ui_png_encode(img, bytes);
        *w = img->width;
        *h = img->height;
        ui_image_free(scaled);
        if (png && ((long)*bytes <= cfg.max_bytes || scale <= 0.1)) {
            *scale_used = scale;
            ui_image_free(base);
            return png;
        }
        free(png);
        scale *= 0.75;   /* automatic reduction under the size limit */
    }
    ui_image_free(base);
    (void)snprintf(why, why_size, "cannot fit the image under %ld bytes", cfg.max_bytes);
    return NULL;
}

/* ---------- results ---------- */

static json_object *error_result(const char *message) {
    json_object *e = json_object_new_object();
    json_object_object_add(e, "ok", json_object_new_boolean(false));
    json_object_object_add(e, "error", jstr(message));
    return mcp_call_result(e, true);
}

static void add_image(json_object *content, const unsigned char *png, size_t n) {
    char *data = base64_encode(png, n);
    json_object *block = json_object_new_object();
    json_object_object_add(block, "type", jstr("image"));
    json_object_object_add(block, "data", jstr(data));
    json_object_object_add(block, "mimeType", jstr("image/png"));
    json_object_array_add(content, block);
    free(data);
}

/* {content: [image?, text], structuredContent, isError:false} */
static json_object *ok_result(json_object *summary, json_object *images) {
    json_object *result = mcp_call_result(summary, false);
    json_object *content = json_object_object_get(result, "content");
    if (images) {
        json_object *merged = json_object_new_array();
        for (size_t i = 0; i < json_object_array_length(images); ++i) json_object_array_add(merged, json_object_get(json_object_array_get_idx(images, i)));
        json_object_array_add(merged, json_object_get(json_object_array_get_idx(content, 0)));
        json_object_object_add(result, "content", merged);
        json_object_put(images);
    }
    return result;
}

/* Capture one surface: summary (caller owns) and an image block appended to images. */
static json_object *capture_one(const Surface *s, const CaptureOptions *o, const char *tool, json_object *images, char *why, size_t why_size) {
    Rendered r;
    if (render_surface(s, o, &r, why, why_size) != 0) { audit(tool, s->id, s->owner, 0, 0, 0, 0, why); return NULL; }
    double scale = 1;
    int w = 0, h = 0;
    size_t bytes = 0;
    unsigned char *png = encode_for_model(r.image, o, &scale, &w, &h, &bytes, why, why_size);
    if (!png) { ui_screen_free(r.screen); ui_image_free(r.image); json_object_put(r.tree); return NULL; }
    add_image(images, png, bytes);
    free(png);
    json_object *summary = json_object_new_object();
    char id[24];
    int masked = r.screen ? r.screen->masked : 0;
    json_object_object_add(summary, "surface_id", jstr(s->id));
    json_object_object_add(summary, "owner", jstr(s->owner));
    json_object_object_add(summary, "source", jstr(r.source));
    json_object_object_add(summary, "width", json_object_new_int(w));
    json_object_object_add(summary, "height", json_object_new_int(h));
    json_object_object_add(summary, "scale", json_object_new_double(scale));
    json_object_object_add(summary, "bytes", json_object_new_int64((int64_t)bytes));
    json_object_object_add(summary, "masked_cells", json_object_new_int(masked));
    if (scale < o->scale) json_object_object_add(summary, "downscaled", json_object_new_boolean(true));
    if (r.screen) {
        json_object_object_add(summary, "cols", json_object_new_int(r.screen->cols));
        json_object_object_add(summary, "rows", json_object_new_int(r.screen->rows));
    }
    if (r.tree && scale != o->scale && r.screen) { json_object_put(r.tree); r.tree = ui_screen_tree(r.screen, scale); }
    if (o->include_tree && r.tree) json_object_object_add(summary, "tree", json_object_get(r.tree));
    else if (r.tree) json_object_object_add(summary, "issues", json_object_get(json_object_object_get(r.tree, "issues")));
    json_object_put(r.tree);
    audit(tool, s->id, s->owner, w, h, bytes, masked, "ok");
    snapshot_store(s->id, s->owner, r.screen, r.image, id);
    json_object_object_add(summary, "snapshot_id", jstr(id));
    return summary;
}

static int find_surface(Surface *list, int count, const char *id) {
    for (int i = 0; id && i < count; ++i) if (!strcmp(list[i].id, id)) return i;
    return -1;
}

/* ---------- functions ---------- */

static json_object *fn_list(json_object *args) {
    Surface list[64];
    int count = 0;
    char why[300] = "";
    json_object *panels = load_surfaces(list, &count, 64, why, sizeof(why));
    if (!panels) return error_result(why);
    const char *only = get_str(args, "connector");
    json_object *out = json_object_new_array();
    CaptureOptions o;
    (void)parse_options(args, &o, why, sizeof(why));
    for (int i = 0; i < count; ++i) {
        if (only && strcmp(list[i].owner, only) != 0) continue;
        json_object *e = json_object_new_object();
        json_object_object_add(e, "surface_id", jstr(list[i].id));
        json_object_object_add(e, "kind", jstr(list[i].kind));
        json_object_object_add(e, "owner", jstr(list[i].owner));
        if (list[i].panel) {
            json_object_object_add(e, "title", jstr(get_str(list[i].panel, "title")));
            json_object_object_add(e, "panel_kind", jstr(get_str(list[i].panel, "kind")));
        }
        UiScreen *screen = list[i].panel ? render_panel_object(list[i].panel, &o, NULL) : ui_render_status(list[i].status, o.width / ui_cell_width());
        if (screen) {
            json_object *size = json_object_new_object();
            json_object_object_add(size, "cols", json_object_new_int(screen->cols));
            json_object_object_add(size, "rows", json_object_new_int(screen->rows));
            json_object_object_add(size, "width", json_object_new_int(screen->cols * ui_cell_width()));
            json_object_object_add(size, "height", json_object_new_int(screen->rows * ui_cell_height()));
            json_object_object_add(e, "size", size);
            ui_screen_free(screen);
        }
        json_object_object_add(e, "visible", json_object_new_boolean(true));
        json_object_array_add(out, e);
    }
    free_surfaces(list, count, panels);
    json_object *summary = json_object_new_object();
    json_object_object_add(summary, "surfaces", out);
    if (!cfg.allow_count) json_object_object_add(summary, "note", jstr("no Connector is allowed: start asgend-mcp-ui with --allow <connector id or pattern>"));
    return ok_result(summary, NULL);
}

static json_object *fn_capture(json_object *args, bool sequence) {
    CaptureOptions o;
    char why[400] = "";
    if (parse_options(args, &o, why, sizeof(why)) != 0) return error_result(why);
    int frames = 1, interval = 500;
    json_object *v = NULL;
    if (sequence) {
        frames = json_object_object_get_ex(args, "frames", &v) ? json_object_get_int(v) : 5;
        interval = json_object_object_get_ex(args, "interval_ms", &v) ? json_object_get_int(v) : 500;
        if (frames < 1 || frames > cfg.max_frames) { (void)snprintf(why, sizeof(why), "frames must be 1..%d", cfg.max_frames); return error_result(why); }
        if (interval < 50 || interval > 10000) return error_result("interval_ms must be 50..10000");
    }
    if (!rate_take(frames, why, sizeof(why))) return error_result(why);
    json_object *images = json_object_new_array(), *summaries = json_object_new_array();
    UiImage *previous = NULL;
    int changed_frames = 0;
    for (int f = 0; f < frames; ++f) {
        if (f) { struct timespec t = {interval / 1000, (long)(interval % 1000) * 1000000L}; nanosleep(&t, NULL); }
        Surface list[64];
        int count = 0;
        json_object *panels = load_surfaces(list, &count, 64, why, sizeof(why));
        if (!panels) { json_object_put(images); json_object_put(summaries); ui_image_free(previous); return error_result(why); }
        int index = find_surface(list, count, get_str(args, "surface_id"));
        if (index < 0) {
            free_surfaces(list, count, panels);
            json_object_put(images); json_object_put(summaries); ui_image_free(previous);
            return error_result("unknown or not allowed surface_id: call ui_list_surfaces");
        }
        json_object *frame_images = json_object_new_array();
        json_object *summary = capture_one(&list[index], &o, sequence ? "ui_capture_sequence" : "ui_capture", frame_images, why, sizeof(why));
        free_surfaces(list, count, panels);
        if (!summary) { json_object_put(frame_images); json_object_put(images); json_object_put(summaries); ui_image_free(previous); return error_result(why); }
        /* sequences return only frames that differ from the previous one */
        UiImage *current = NULL;
        char *text = NULL, owner[96];
        (void)snapshot_get(get_str(summary, "snapshot_id"), &current, &text, NULL, owner, sizeof(owner));
        free(text);
        bool changed = true;
        if (previous && current) {
            UiDiff d;
            ui_image_free(ui_image_diff(previous, current, &d));
            changed = d.changed_pixels > 0;
        }
        ui_image_free(previous);
        previous = current;
        json_object_object_add(summary, "frame", json_object_new_int(f));
        json_object_object_add(summary, "changed", json_object_new_boolean(changed));
        if (changed || !sequence) {
            json_object_array_add(images, json_object_get(json_object_array_get_idx(frame_images, 0)));
            ++changed_frames;
        } else json_object_object_del(summary, "tree");
        json_object_put(frame_images);
        json_object_array_add(summaries, summary);
    }
    ui_image_free(previous);
    if (!sequence) {
        json_object *summary = json_object_get(json_object_array_get_idx(summaries, 0));
        json_object_put(summaries);
        return ok_result(summary, images);
    }
    json_object *out = json_object_new_object();
    json_object_object_add(out, "frames", summaries);
    json_object_object_add(out, "images_returned", json_object_new_int(changed_frames));
    return ok_result(out, images);
}

static json_object *fn_diff(json_object *args) {
    const char *before = get_str(args, "before"), *after = get_str(args, "after");
    if (!before || !after) return error_result("before (a snapshot_id) and after (a snapshot_id or a surface_id) are required");
    char why[400] = "", owner_a[96], owner_b[96], after_id[24];
    UiImage *a = NULL, *b = NULL;
    char *text_a = NULL, *text_b = NULL;
    UiScreen *sa = NULL, *sb = NULL;
    if (!snapshot_get(before, &a, &text_a, &sa, owner_a, sizeof(owner_a))) return error_result("unknown before snapshot_id (snapshots live in memory; capture again)");
    if (strncmp(after, "snap-", 5) != 0) {
        /* capture the surface now */
        json_object *capture_args = NULL;
        (void)json_object_deep_copy(args, &capture_args, NULL);
        json_object_object_add(capture_args, "surface_id", jstr(after));
        json_object_object_add(capture_args, "include_tree", json_object_new_boolean(false));
        json_object *captured = fn_capture(capture_args, false);
        json_object_put(capture_args);
        if (json_object_get_boolean(json_object_object_get(captured, "isError"))) { ui_image_free(a); free(text_a); free(sa ? sa->cells : NULL); free(sa); return captured; }
        /* copy the id out before `captured` (which owns the string) is freed */
        const char *captured_id = get_str(json_object_object_get(captured, "structuredContent"), "snapshot_id");
        (void)snprintf(after_id, sizeof(after_id), "%s", captured_id ? captured_id : "");
        after = after_id;
        json_object_put(captured);
        if (!snapshot_get(after_id, &b, &text_b, &sb, owner_b, sizeof(owner_b))) { ui_image_free(a); free(text_a); return error_result("capture failed"); }
    } else if (!snapshot_get(after, &b, &text_b, &sb, owner_b, sizeof(owner_b))) {
        ui_image_free(a); free(text_a); free(sa ? sa->cells : NULL); free(sa);
        return error_result("unknown after snapshot_id");
    }
    UiDiff d;
    UiImage *diff = ui_image_diff(a, b, &d);
    int changed_cells = sa && sb ? ui_screen_diff_cells(sa, sb) : -1;
    /* changed rows of the text dump */
    json_object *rows = json_object_new_array();
    if (text_a && text_b && sa && sb) {
        /* rows where any cell differs (text or style), with both texts */
        char *pa = text_a, *pb = text_b;
        int max_rows = sa->rows > sb->rows ? sa->rows : sb->rows;
        for (int row = 0; row < max_rows && json_object_array_length(rows) < 40; ++row) {
            char *ea = *pa ? strchr(pa, '\n') : NULL, *eb = *pb ? strchr(pb, '\n') : NULL;
            size_t la = ea ? (size_t)(ea - pa) : strlen(pa), lb = eb ? (size_t)(eb - pb) : strlen(pb);
            bool cells_differ = row >= sa->rows || row >= sb->rows;
            for (int x = 0; !cells_differ && x < sa->cols && x < sb->cols; ++x) {
                const UiCell *ca = &sa->cells[row * sa->cols + x], *cb = &sb->cells[row * sb->cols + x];
                cells_differ = ca->cp != cb->cp || ca->fg != cb->fg || ca->bg != cb->bg || ca->attrs != cb->attrs;
            }
            if (cells_differ) {
                bool text_differs = la != lb || memcmp(pa, pb, la) != 0;
                json_object *r = json_object_new_object();
                json_object_object_add(r, "row", json_object_new_int(row));
                json_object_object_add(r, "change", jstr(text_differs ? "text" : "style"));
                json_object_object_add(r, "before", json_object_new_string_len(pa, (int)la));
                json_object_object_add(r, "after", json_object_new_string_len(pb, (int)lb));
                json_object_array_add(rows, r);
            }
            pa += la + (ea ? 1 : 0);
            pb += lb + (eb ? 1 : 0);
        }
    } else if (text_a && text_b) {
        char *pa = text_a, *pb = text_b;
        for (int row = 0; (*pa || *pb) && json_object_array_length(rows) < 40; ++row) {
            char *ea = strchr(pa, '\n'), *eb = strchr(pb, '\n');
            size_t la = ea ? (size_t)(ea - pa) : strlen(pa), lb = eb ? (size_t)(eb - pb) : strlen(pb);
            if (la != lb || memcmp(pa, pb, la) != 0) {
                json_object *r = json_object_new_object();
                json_object_object_add(r, "row", json_object_new_int(row));
                json_object_object_add(r, "before", json_object_new_string_len(pa, (int)la));
                json_object_object_add(r, "after", json_object_new_string_len(pb, (int)lb));
                json_object_array_add(rows, r);
            }
            pa += la + (ea ? 1 : 0);
            pb += lb + (eb ? 1 : 0);
        }
    }
    CaptureOptions o;
    (void)parse_options(args, &o, why, sizeof(why));
    double scale = 1;
    int w = 0, h = 0;
    size_t bytes = 0;
    unsigned char *png = diff ? encode_for_model(diff, &o, &scale, &w, &h, &bytes, why, sizeof(why)) : NULL;
    json_object *images = json_object_new_array();
    if (png) add_image(images, png, bytes);
    free(png);
    json_object *summary = json_object_new_object();
    json_object_object_add(summary, "before", jstr(before));
    json_object_object_add(summary, "after", jstr(after));
    json_object_object_add(summary, "changed_pixels", json_object_new_int64(d.changed_pixels));
    json_object_object_add(summary, "changed_cells", json_object_new_int(changed_cells));
    json_object_object_add(summary, "identical", json_object_new_boolean(d.changed_pixels == 0));
    if (d.w) {
        json_object *box = json_object_new_object();
        json_object_object_add(box, "x", json_object_new_int(d.x));
        json_object_object_add(box, "y", json_object_new_int(d.y));
        json_object_object_add(box, "w", json_object_new_int(d.w));
        json_object_object_add(box, "h", json_object_new_int(d.h));
        json_object_object_add(summary, "changed_box", box);
    }
    json_object_object_add(summary, "changed_rows", rows);
    json_object_object_add(summary, "image", jstr("changed pixels in red over the dimmed 'after' snapshot"));
    audit("ui_capture_diff", before, owner_a, w, h, bytes, 0, "ok");
    ui_image_free(a); ui_image_free(b); ui_image_free(diff);
    free(text_a); free(text_b);
    if (sa) { free(sa->cells); free(sa); }
    if (sb) { free(sb->cells); free(sb); }
    return ok_result(summary, images);
}

static json_object *fn_tree(json_object *args) {
    CaptureOptions o;
    char why[400] = "";
    if (parse_options(args, &o, why, sizeof(why)) != 0) return error_result(why);
    Surface list[64];
    int count = 0;
    json_object *panels = load_surfaces(list, &count, 64, why, sizeof(why));
    if (!panels) return error_result(why);
    int index = find_surface(list, count, get_str(args, "surface_id"));
    if (index < 0) { free_surfaces(list, count, panels); return error_result("unknown or not allowed surface_id: call ui_list_surfaces"); }
    UiScreen *screen = list[index].panel ? render_panel_object(list[index].panel, &o, NULL) : ui_render_status(list[index].status, o.width / ui_cell_width());
    json_object *summary = json_object_new_object();
    json_object_object_add(summary, "surface_id", jstr(list[index].id));
    json_object_object_add(summary, "tree", ui_screen_tree(screen, 1.0));
    char *text = ui_screen_text(screen);
    json_object_object_add(summary, "text", jstr(text));
    audit("ui_snapshot_tree", list[index].id, list[index].owner, 0, 0, strlen(text), screen->masked, "ok");
    free(text);
    ui_screen_free(screen);
    free_surfaces(list, count, panels);
    return ok_result(summary, NULL);
}

/* Run `asgend-connector panels <dir> [--open FILE]`; returns its JSON. */
static json_object *run_panels_tool(const char *dir, const char *open_file, char *why, size_t why_size) {
    int out_pipe[2];
    if (pipe(out_pipe) != 0) { (void)snprintf(why, why_size, "pipe failed"); return NULL; }
    pid_t pid = fork();
    if (pid == 0) {
        dup2(out_pipe[1], 1);
        close(out_pipe[0]);
        int null_fd = open("/dev/null", O_WRONLY);
        if (null_fd >= 0) dup2(null_fd, 2);
        if (open_file) execlp(cfg.connector_tool, cfg.connector_tool, "panels", dir, "--open", open_file, (char *)NULL);
        else execlp(cfg.connector_tool, cfg.connector_tool, "panels", dir, (char *)NULL);
        _exit(127);
    }
    close(out_pipe[1]);
    char *data = NULL;
    size_t used = 0, cap = 0;
    char chunk[65536];
    ssize_t got;
    while ((got = read(out_pipe[0], chunk, sizeof(chunk))) > 0) {
        if (used + (size_t)got + 1 > cap) { cap = (used + (size_t)got + 1) * 2; char *grown = realloc(data, cap); if (!grown) break; data = grown; }
        memcpy(data + used, chunk, (size_t)got);
        used += (size_t)got;
        data[used] = '\0';
    }
    close(out_pipe[0]);
    int status = 0;
    (void)waitpid(pid, &status, 0);
    json_object *doc = data ? json_tokener_parse(data) : NULL;
    free(data);
    if (!json_object_is_type(doc, json_type_object)) {
        json_object_put(doc);
        (void)snprintf(why, why_size, WIFEXITED(status) && WEXITSTATUS(status) == 127 ? "asgend-connector is not installed (--connector-tool)" :
                       "asgend-connector panels gave no result for this directory");
        return NULL;
    }
    return doc;
}

static json_object *fn_headless(json_object *args) {
    const char *dir = get_str(args, "connector_dir"), *open_file = get_str(args, "open_file"), *only = get_str(args, "panel_id");
    if (!dir) return error_result("connector_dir is required: the directory with connector.json");
    CaptureOptions o;
    char why[400] = "";
    if (parse_options(args, &o, why, sizeof(why)) != 0) return error_result(why);
    char real_dir[PATH_MAX], real_file[PATH_MAX];
    if (!realpath(dir, real_dir)) return error_result("connector_dir does not exist");
    if (open_file && !realpath(open_file, real_file)) return error_result("open_file does not exist");
    json_object *doc = run_panels_tool(real_dir, open_file ? real_file : NULL, why, sizeof(why));
    if (!doc) return error_result(why);
    const char *connector = get_str(doc, "connector");
    if (!allowed(connector)) {
        /* format first: `connector` points into `doc` */
        (void)snprintf(why, sizeof(why), "Connector %s is not allowed: start asgend-mcp-ui with --allow %s", connector ? connector : "?", connector ? connector : "<id>");
        json_object_put(doc);
        return error_result(why);
    }
    json_object *panels = json_object_object_get(doc, "panels");
    size_t n = json_object_is_type(panels, json_type_array) ? json_object_array_length(panels) : 0;
    if (!json_object_get_boolean(json_object_object_get(doc, "ok")) || !n) {
        json_object *summary = json_object_new_object();
        json_object_object_add(summary, "ok", json_object_new_boolean(false));
        json_object_object_add(summary, "connector", jstr(connector));
        json_object_object_add(summary, "error", jstr(n ? "the Connector failed on the mock host" : "the Connector registered no panel"));
        json_object_object_add(summary, "errors", json_object_get(json_object_object_get(doc, "errors")));
        json_object_object_add(summary, "checks", json_object_get(json_object_object_get(doc, "checks")));
        json_object_put(doc);
        return mcp_call_result(summary, true);
    }
    int frames = 0;
    for (size_t i = 0; i < n; ++i) if (!only || !strcmp(get_str(json_object_array_get_idx(panels, i), "panel_id"), only)) ++frames;
    if (!frames) { json_object_put(doc); return error_result("no panel with this panel_id"); }
    if (frames > 4) frames = 4;
    if (!rate_take(frames, why, sizeof(why))) { json_object_put(doc); return error_result(why); }
    json_object *images = json_object_new_array(), *rendered = json_object_new_array();
    for (size_t i = 0; i < n && (int)json_object_array_length(rendered) < 4; ++i) {
        json_object *panel = json_object_array_get_idx(panels, i);
        if (only && strcmp(get_str(panel, "panel_id"), only) != 0) continue;
        char gid[200];
        (void)snprintf(gid, sizeof(gid), "%s/%s", connector, get_str(panel, "panel_id"));
        json_object_object_add(panel, "connector", jstr(connector));
        json_object *description = json_object_object_get(panel, "description");
        bool use_description = description && (o.from_connector || !strcmp(get_str(panel, "kind") ? get_str(panel, "kind") : "", "url"));
        UiScreen *screen = render_panel_object(panel, &o, use_description ? description : NULL);
        if (!screen) continue;
        long pixels = (long)screen->cols * ui_cell_width() * screen->rows * ui_cell_height();
        if (pixels > cfg.max_pixels) { ui_screen_free(screen); continue; }
        UiImage *image = ui_rasterize(screen, o.light ? UI_THEME_LIGHT : UI_THEME_DARK);
        double scale = 1;
        int w = 0, h = 0;
        size_t bytes = 0;
        unsigned char *png = encode_for_model(image, &o, &scale, &w, &h, &bytes, why, sizeof(why));
        if (png) add_image(images, png, bytes);
        free(png);
        json_object *summary = json_object_new_object();
        char surface[220], id[24];
        (void)snprintf(surface, sizeof(surface), "headless:%s", gid);
        json_object_object_add(summary, "surface_id", jstr(surface));
        json_object_object_add(summary, "source", jstr(use_description ? "connector_description" : "renderer"));
        json_object_object_add(summary, "width", json_object_new_int(w));
        json_object_object_add(summary, "height", json_object_new_int(h));
        json_object_object_add(summary, "scale", json_object_new_double(scale));
        json_object_object_add(summary, "masked_cells", json_object_new_int(screen->masked));
        if (o.include_tree) json_object_object_add(summary, "tree", ui_screen_tree(screen, scale));
        audit("ui_render_headless", surface, connector, w, h, bytes, screen->masked, "ok");
        snapshot_store(surface, connector, screen, image, id);
        json_object_object_add(summary, "snapshot_id", jstr(id));
        json_object_array_add(rendered, summary);
    }
    json_object *out = json_object_new_object();
    json_object_object_add(out, "ok", json_object_new_boolean(true));
    json_object_object_add(out, "connector", jstr(connector));
    json_object_object_add(out, "panels", rendered);
    json_object_object_add(out, "status_items", json_object_get(json_object_object_get(doc, "status_items")));
    json_object_put(doc);
    return ok_result(out, images);
}

static json_object *fn_interact(json_object *args) {
    if (!cfg.allow_interact) return error_result("ui_interact is disabled: start asgend-mcp-ui with --allow-interact");
    const char *surface_id = get_str(args, "surface_id"), *action = get_str(args, "action");
    if (!surface_id || !action) return error_result("surface_id and action (command | open_file) are required");
    Surface list[64];
    int count = 0;
    char why[400] = "";
    json_object *panels = load_surfaces(list, &count, 64, why, sizeof(why));
    if (!panels) return error_result(why);
    int index = find_surface(list, count, surface_id);
    char owner[96] = "";
    if (index >= 0) (void)snprintf(owner, sizeof(owner), "%s", list[index].owner);
    free_surfaces(list, count, panels);
    if (index < 0) return error_result("unknown or not allowed surface_id: call ui_list_surfaces");
    json_object *request = json_object_new_object();
    if (!strcmp(action, "command")) {
        const char *command = get_str(args, "command");
        if (!command) { json_object_put(request); return error_result("command is required for action command"); }
        json_object_object_add(request, "op", jstr("ui_command_execute"));
        json_object_object_add(request, "command", jstr(command));
        json_object_object_add(request, "args", jstr(get_str(args, "args") ? get_str(args, "args") : ""));
    } else if (!strcmp(action, "open_file")) {
        const char *path = get_str(args, "path");
        if (!path || path[0] != '/') { json_object_put(request); return error_result("path (absolute) is required for action open_file"); }
        json_object_object_add(request, "op", jstr("ui_file_open"));
        json_object_object_add(request, "path", jstr(path));
    } else { json_object_put(request); return error_result("action must be command or open_file"); }
    json_object *reply = mcp_daemon_call(request, 60);
    audit("ui_interact", surface_id, owner, 0, 0, 0, 0, mcp_reply_ok(reply) ? action : "failed");
    if (!mcp_reply_ok(reply)) {
        (void)snprintf(why, sizeof(why), "the action failed: %s", get_str(reply, "error") ? get_str(reply, "error") : "no answer");
        json_object_put(reply);
        return error_result(why);
    }
    json_object *captured = fn_capture(args, false);
    if (!json_object_get_boolean(json_object_object_get(captured, "isError"))) {
        json_object *summary = json_object_object_get(captured, "structuredContent");
        json_object *action_result = json_object_new_object();
        if (get_str(reply, "text")) json_object_object_add(action_result, "text", jstr(get_str(reply, "text")));
        json_object_object_add(action_result, "action", jstr(action));
        json_object_object_add(summary, "action_result", action_result);
        /* keep the text block in sync with structuredContent */
        json_object *content = json_object_object_get(captured, "content");
        json_object *text_block = json_object_array_get_idx(content, json_object_array_length(content) - 1);
        json_object_object_add(text_block, "text", jstr(json_object_to_json_string_ext(summary, JSON_C_TO_STRING_PLAIN)));
    }
    json_object_put(reply);
    return captured;
}

/* ---------- MCP functions table ---------- */

#define CAPTURE_PROPS \
    "\"viewport\":{\"type\":\"object\",\"properties\":{\"width\":{\"type\":\"integer\",\"minimum\":200,\"maximum\":3600},\"height\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":7200}}}," \
    "\"theme\":{\"type\":\"string\",\"enum\":[\"dark\",\"light\"]}," \
    "\"scale\":{\"type\":\"number\",\"minimum\":0.25,\"maximum\":2}," \
    "\"format\":{\"type\":\"string\",\"enum\":[\"png\"]}," \
    "\"state\":{\"type\":\"string\",\"enum\":[\"focused\",\"unfocused\"]}," \
    "\"region\":{\"type\":\"object\",\"properties\":{\"x\":{\"type\":\"integer\"},\"y\":{\"type\":\"integer\"},\"w\":{\"type\":\"integer\"},\"h\":{\"type\":\"integer\"}},\"required\":[\"x\",\"y\",\"w\",\"h\"]}," \
    "\"include_tree\":{\"type\":\"boolean\"}," \
    "\"source\":{\"type\":\"string\",\"enum\":[\"renderer\",\"connector\"],\"description\":\"connector: ask the Connector (ui.surface) even for text/html tabs\"}"

static const struct { const char *name, *description, *schema; bool read_only; } FUNCTIONS[] = {
    {"ui_list_surfaces", "List the surfaces you may capture: Connector tabs (panel:<connector>/<panel>) and the status bar, with owner, size and visibility.",
     "{\"type\":\"object\",\"properties\":{\"connector\":{\"type\":\"string\"}," CAPTURE_PROPS "}}", true},
    {"ui_capture", "Snapshot of a surface as PNG (plus its semantic tree by default). Options: viewport size, region, scale, theme, focused/unfocused tab.",
     "{\"type\":\"object\",\"properties\":{\"surface_id\":{\"type\":\"string\"}," CAPTURE_PROPS "},\"required\":[\"surface_id\"]}", true},
    {"ui_capture_sequence", "Several snapshots over time (animations, streamed content); only frames that changed are returned as images.",
     "{\"type\":\"object\",\"properties\":{\"surface_id\":{\"type\":\"string\"},\"frames\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":20},"
     "\"interval_ms\":{\"type\":\"integer\",\"minimum\":50,\"maximum\":10000}," CAPTURE_PROPS "},\"required\":[\"surface_id\"]}", true},
    {"ui_capture_diff", "Compare two snapshots (before/after a change): highlighted image, changed pixels and cells, the changed text rows. "
     "after may be a snapshot_id or a surface_id (captured now).",
     "{\"type\":\"object\",\"properties\":{\"before\":{\"type\":\"string\"},\"after\":{\"type\":\"string\"}," CAPTURE_PROPS "},\"required\":[\"before\",\"after\"]}", true},
    {"ui_snapshot_tree", "Semantic tree (roles, texts, states, coordinates, accessibility issues) and the text of a surface, without an image: the cheap way to check a layout.",
     "{\"type\":\"object\",\"properties\":{\"surface_id\":{\"type\":\"string\"}," CAPTURE_PROPS "},\"required\":[\"surface_id\"]}", true},
    {"ui_render_headless", "Render the tabs of a Connector from its directory, without a client or the daemon (the Connector runs on a mock host). "
     "open_file: a file the Connector's handler opens first. Returns images, trees and snapshot ids for ui_capture_diff.",
     "{\"type\":\"object\",\"properties\":{\"connector_dir\":{\"type\":\"string\"},\"open_file\":{\"type\":\"string\"},\"panel_id\":{\"type\":\"string\"}," CAPTURE_PROPS "},"
     "\"required\":[\"connector_dir\"]}", true},
    {"ui_interact", "Run a Connector command or open a file in its handler, then capture the surface. Disabled unless the server runs with --allow-interact.",
     "{\"type\":\"object\",\"properties\":{\"surface_id\":{\"type\":\"string\"},\"action\":{\"type\":\"string\",\"enum\":[\"command\",\"open_file\"]},"
     "\"command\":{\"type\":\"string\"},\"args\":{\"type\":\"string\"},\"path\":{\"type\":\"string\"}," CAPTURE_PROPS "},\"required\":[\"surface_id\",\"action\"]}", false},
};
#define FUNCTION_COUNT (sizeof(FUNCTIONS) / sizeof(FUNCTIONS[0]))

static json_object *functions_list(void) {
    json_object *tools = json_object_new_array();
    for (size_t i = 0; i < FUNCTION_COUNT; ++i) {
        json_object *t = json_object_new_object(), *annotations = json_object_new_object();
        json_object_object_add(t, "name", jstr(FUNCTIONS[i].name));
        json_object_object_add(t, "description", jstr(FUNCTIONS[i].description));
        json_object_object_add(t, "inputSchema", json_tokener_parse(FUNCTIONS[i].schema));
        json_object_object_add(annotations, "readOnlyHint", json_object_new_boolean(FUNCTIONS[i].read_only));
        json_object_object_add(annotations, "openWorldHint", json_object_new_boolean(false));
        json_object_object_add(t, "annotations", annotations);
        json_object_array_add(tools, t);
    }
    return tools;
}

static json_object *functions_call(json_object *params, int *rpc_error, const char **rpc_message) {
    const char *name = get_str(params, "name");
    json_object *args = json_object_object_get(params, "arguments");
    if (args && !json_object_is_type(args, json_type_object)) { *rpc_error = MCP_INVALID_PARAMS; *rpc_message = "arguments must be an object"; return NULL; }
    json_object *empty = args ? NULL : json_object_new_object();
    if (!args) args = empty;
    json_object *result = NULL;
    if (!name) { *rpc_error = MCP_INVALID_PARAMS; *rpc_message = "unknown function"; }
    else if (!strcmp(name, "ui_list_surfaces")) result = fn_list(args);
    else if (!strcmp(name, "ui_capture")) result = fn_capture(args, false);
    else if (!strcmp(name, "ui_capture_sequence")) result = fn_capture(args, true);
    else if (!strcmp(name, "ui_capture_diff")) result = fn_diff(args);
    else if (!strcmp(name, "ui_snapshot_tree")) result = fn_tree(args);
    else if (!strcmp(name, "ui_render_headless")) result = fn_headless(args);
    else if (!strcmp(name, "ui_interact")) result = fn_interact(args);
    else { *rpc_error = MCP_INVALID_PARAMS; *rpc_message = "unknown function"; }
    json_object_put(empty);
    return result;
}

/* ---------- main ---------- */

static int options(const char *flag, const char *value, int *index) {
    if (!strcmp(flag, "--allow-interact")) { cfg.allow_interact = true; return 0; }
    if (!value) return -1;
    if (!strcmp(flag, "--allow")) {
        if (cfg.allow_count >= MAX_ALLOW) return -1;
        (void)snprintf(cfg.allow[cfg.allow_count++], sizeof(cfg.allow[0]), "%s", value);
    } else if (!strcmp(flag, "--max-pixels")) cfg.max_pixels = atol(value);
    else if (!strcmp(flag, "--max-bytes")) cfg.max_bytes = atol(value);
    else if (!strcmp(flag, "--rate")) cfg.rate_per_minute = atoi(value);
    else if (!strcmp(flag, "--max-frames")) cfg.max_frames = atoi(value);
    else if (!strcmp(flag, "--audit")) (void)snprintf(cfg.audit_path, sizeof(cfg.audit_path), "%s", value);
    else if (!strcmp(flag, "--connector-tool")) (void)snprintf(cfg.connector_tool, sizeof(cfg.connector_tool), "%s", value);
    else return -1;
    ++*index;
    return 0;
}

static void ready(void) {
    if (cfg.max_pixels < 10000) cfg.max_pixels = 10000;
    if (cfg.max_bytes < 1000) cfg.max_bytes = 1000;
    if (cfg.rate_per_minute < 1) cfg.rate_per_minute = 1;
    if (cfg.max_frames < 1 || cfg.max_frames > 100) cfg.max_frames = 20;
    if (!cfg.audit_path[0]) {
        const char *home = getenv("HOME");
        char dir[PATH_MAX];
        if (home && snprintf(dir, sizeof(dir), "%s/.config/asgend", home) < (int)sizeof(dir) && mkdir(dir, 0700) == 0) { /* created */ }
        if (home) (void)snprintf(cfg.audit_path, sizeof(cfg.audit_path), "%s/.config/asgend/mcp-ui-audit.jsonl", home);
    }
    if (!cfg.connector_tool[0]) {
        /* next to this executable, else on PATH */
        char self[PATH_MAX];
        ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
        if (n > 0) {
            self[n] = '\0';
            char *slash = strrchr(self, '/');
            if (slash) {
                *slash = '\0';
                (void)snprintf(cfg.connector_tool, sizeof(cfg.connector_tool), "%.4000s/asgend-connector", self);
                if (access(cfg.connector_tool, X_OK) != 0) cfg.connector_tool[0] = '\0';
            }
        }
        if (!cfg.connector_tool[0]) (void)snprintf(cfg.connector_tool, sizeof(cfg.connector_tool), "asgend-connector");
    }
    if (!cfg.allow_count) fprintf(stderr, "asgend-mcp-ui: no --allow given: every surface is hidden (deny by default)\n");
}

int main(int argc, char **argv) {
    McpServerSpec server = {
        .name = SERVER_NAME, .title = "ASGEND UI snapshots", .version = SERVER_VERSION, .instructions = INSTRUCTIONS,
        .functions_list = functions_list, .functions_call = functions_call, .on_ready = ready,
    };
    mcp_server_init(&server);
    return mcp_server_main(argc, argv,
        " [--allow CONNECTOR|PATTERN]... [--allow-interact] [--max-pixels N] [--max-bytes N] [--rate N] [--max-frames N]"
        " [--audit FILE] [--connector-tool PATH]", options);
}
