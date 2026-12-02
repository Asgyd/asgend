/* Asynchronous application loop: a render thread (draw -> diff -> present)
 * and an input thread (backend pump -> event queue). The model is guarded by
 * a recursive lock; producers (token streams) only lock, mutate and
 * invalidate, so they never wait for the terminal. */
#include "internal.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define SAMPLES 2048

struct TuiApp {
    TuiBackend *backend;
    TuiDrawFn draw;
    void *user;
    pthread_mutex_t model;
    pthread_mutex_t state;
    pthread_cond_t render_cond, event_cond, presented_cond;
    pthread_t render_thread, input_thread;
    bool started, running, suspended, rendering;
    bool invalidated, full_requested;
    uint64_t generation, presented_generation;
    uint64_t animation_deadline;
    uint64_t last_frame_ns;
    uint64_t min_interval_ns;
    uint64_t pending_input_ns;
    TuiBuffer buffers[2];
    TuiBuffer *front, *back;
    TuiSpan *spans;
    size_t span_capacity;
    TuiCursor cursor;
    int cols, rows;
    /* events */
    TuiEvent *queue;
    size_t queue_head, queue_count, queue_capacity;
    /* stats */
    TuiStats stats;
    double frame_ms[SAMPLES];
    double input_ms[SAMPLES];
    size_t frame_samples, input_samples;
    uint64_t frame_times[256];
    size_t frame_time_count;
};

static void timespec_after(struct timespec *ts, uint64_t ns_from_now) {
    clock_gettime(CLOCK_REALTIME, ts);
    uint64_t total = (uint64_t)ts->tv_nsec + ns_from_now;
    ts->tv_sec += (time_t)(total / 1000000000ull);
    ts->tv_nsec = (long)(total % 1000000000ull);
}

TuiApp *tui_app_new(TuiBackend *backend, TuiDrawFn draw, void *user) {
    if (!backend || !draw) return NULL;
    TuiApp *app = calloc(1, sizeof(*app));
    if (!app) return NULL;
    app->backend = backend;
    app->draw = draw;
    app->user = user;
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&app->model, &attr);
    pthread_mutexattr_destroy(&attr);
    pthread_mutex_init(&app->state, NULL);
    pthread_condattr_t cattr;
    pthread_condattr_init(&cattr);
    pthread_cond_init(&app->render_cond, &cattr);
    pthread_cond_init(&app->event_cond, &cattr);
    pthread_cond_init(&app->presented_cond, &cattr);
    pthread_condattr_destroy(&cattr);
    tui_backend_size(backend, &app->cols, &app->rows);
    if (tui_buffer_init(&app->buffers[0], app->cols, app->rows) != 0 ||
        tui_buffer_init(&app->buffers[1], app->cols, app->rows) != 0) {
        tui_app_free(app);
        return NULL;
    }
    app->front = &app->buffers[0];
    app->back = &app->buffers[1];
    app->full_requested = true;
    app->invalidated = true;
    const char *name = tui_backend_caps(backend)->name;
    tui_app_set_fps(app, !strcmp(name, "gpu") ? 240 : 60);
    return app;
}

void tui_app_set_fps(TuiApp *app, int fps) {
    if (fps < 1) fps = 1;
    if (fps > 1000) fps = 1000;
    pthread_mutex_lock(&app->state);
    app->min_interval_ns = 1000000000ull / (uint64_t)fps;
    pthread_mutex_unlock(&app->state);
}

/* ---------------------------------------------------------------- events */

static void queue_push_locked(TuiApp *app, const TuiEvent *event) {
    if (app->queue_count == app->queue_capacity) {
        size_t cap = app->queue_capacity ? app->queue_capacity * 2 : 256;
        if (cap > 65536) {   /* drop the oldest: the UI must not stall */
            TuiEvent *old = &app->queue[app->queue_head];
            tui_event_free(old);
            app->queue_head = (app->queue_head + 1) % app->queue_capacity;
            --app->queue_count;
        } else {
            TuiEvent *next = malloc(cap * sizeof(*next));
            if (!next) return;
            for (size_t i = 0; i < app->queue_count; ++i)
                next[i] = app->queue[(app->queue_head + i) % app->queue_capacity];
            free(app->queue);
            app->queue = next;
            app->queue_head = 0;
            app->queue_capacity = cap;
        }
    }
    app->queue[(app->queue_head + app->queue_count) % app->queue_capacity] = *event;
    ++app->queue_count;
}

static void emit_event(void *ctx, TuiEvent *event) {
    TuiApp *app = ctx;
    pthread_mutex_lock(&app->state);
    if (event->type == TUI_EV_RESIZE) {
        app->full_requested = true;
        app->invalidated = true;
        pthread_cond_signal(&app->render_cond);
    }
    if (event->type == TUI_EV_KEY || event->type == TUI_EV_MOUSE || event->type == TUI_EV_PASTE) {
        if (!app->pending_input_ns) app->pending_input_ns = event->time_ns ? event->time_ns : tui_now_ns();
    }
    queue_push_locked(app, event);
    event->text = NULL;
    pthread_cond_broadcast(&app->event_cond);
    pthread_mutex_unlock(&app->state);
}

void tui_app_post(TuiApp *app, const TuiEvent *event) {
    TuiEvent copy = *event;
    if (event->text) copy.text = strdup(event->text);
    if (!copy.time_ns) copy.time_ns = tui_now_ns();
    emit_event(app, &copy);
}

int tui_app_wait_event(TuiApp *app, TuiEvent *event, int timeout_ms) {
    memset(event, 0, sizeof(*event));
    pthread_mutex_lock(&app->state);
    if (app->queue_count == 0 && timeout_ms != 0) {
        if (timeout_ms < 0) {
            while (app->queue_count == 0 && app->running) pthread_cond_wait(&app->event_cond, &app->state);
        } else {
            struct timespec ts;
            timespec_after(&ts, (uint64_t)timeout_ms * 1000000ull);
            while (app->queue_count == 0) {
                if (pthread_cond_timedwait(&app->event_cond, &app->state, &ts) == ETIMEDOUT) break;
            }
        }
    }
    int got = 0;
    if (app->queue_count > 0) {
        *event = app->queue[app->queue_head];
        app->queue_head = (app->queue_head + 1) % app->queue_capacity;
        --app->queue_count;
        got = 1;
    }
    pthread_mutex_unlock(&app->state);
    return got;
}

/* ---------------------------------------------------------------- render */

static double percentile(const double *samples, size_t count, double p) {
    if (count == 0) return 0;
    double *copy = malloc(count * sizeof(*copy));
    if (!copy) return 0;
    memcpy(copy, samples, count * sizeof(*copy));
    /* insertion sort is fine for <= 2048 samples on demand */
    for (size_t i = 1; i < count; ++i) {
        double v = copy[i];
        size_t j = i;
        while (j > 0 && copy[j - 1] > v) { copy[j] = copy[j - 1]; --j; }
        copy[j] = v;
    }
    size_t index = (size_t)(p * (double)(count - 1) + 0.5);
    double v = copy[index < count ? index : count - 1];
    free(copy);
    return v;
}

static void render_frame(TuiApp *app, bool full, uint64_t input_ns) {
    uint64_t start = tui_now_ns();
    int cols = 0, rows = 0;
    tui_backend_size(app->backend, &cols, &rows);
    if (cols != app->back->cols || rows != app->back->rows) {
        if (tui_buffer_resize(app->back, cols, rows, tui_role(TUI_BASE)) != 0) return;
        pthread_mutex_lock(&app->state);
        (void)tui_buffer_resize(app->front, cols, rows, tui_role(TUI_BASE));
        app->cols = cols;
        app->rows = rows;
        pthread_mutex_unlock(&app->state);
        full = true;
    }
    uint64_t next = 0;
    TuiCursor cursor = {0, 0, false, true};
    pthread_mutex_lock(&app->model);
    tui_buffer_clear(app->back, tui_role(TUI_TEXT), tui_role(TUI_BASE));
    app->draw(app->user, app->back, &cursor, start, &next);
    pthread_mutex_unlock(&app->model);
    size_t count = 0;
    if (!full) {
        count = tui_buffer_diff(app->front, app->back, 3, app->spans, app->span_capacity);
        if (count > app->span_capacity) {
            size_t cap = count + 64;
            TuiSpan *spans = realloc(app->spans, cap * sizeof(*spans));
            if (spans) {
                app->spans = spans;
                app->span_capacity = cap;
                count = tui_buffer_diff(app->front, app->back, 3, app->spans, app->span_capacity);
            } else {
                full = true;
            }
        }
    }
    bool cursor_changed = cursor.visible != app->cursor.visible || cursor.x != app->cursor.x ||
                          cursor.y != app->cursor.y || cursor.block != app->cursor.block;
    size_t changed_cells = 0;
    for (size_t i = 0; i < count; ++i) changed_cells += (size_t)(app->spans[i].x1 - app->spans[i].x0);
    if (full) changed_cells = (size_t)cols * (size_t)rows;
    if (full || count > 0 || cursor_changed) {
        uint64_t bytes_before = tui_backend_bytes(app->backend);
        if (full) {
            /* full redraw: every row is one span */
            if (app->span_capacity < (size_t)rows) {
                TuiSpan *spans = realloc(app->spans, (size_t)rows * sizeof(*spans));
                if (spans) { app->spans = spans; app->span_capacity = (size_t)rows; }
            }
            count = 0;
            for (int y = 0; y < rows && (size_t)y < app->span_capacity; ++y) app->spans[count++] = (TuiSpan){y, 0, cols};
        }
        (void)tui_backend_present(app->backend, app->front, app->back, app->spans, count, &cursor, full);
        app->stats.bytes += tui_backend_bytes(app->backend) - bytes_before;
        app->stats.cells += changed_cells;
        app->stats.frames++;
        if (full) app->stats.full_redraws++;
        uint64_t end = tui_now_ns();
        app->frame_ms[app->frame_samples++ % SAMPLES] = (double)(end - start) / 1e6;
        if (input_ns && end > input_ns) app->input_ms[app->input_samples++ % SAMPLES] = (double)(end - input_ns) / 1e6;
        app->frame_times[app->frame_time_count++ % 256] = end;
        app->last_frame_ns = end;
    } else {
        app->stats.skipped++;
    }
    app->cursor = cursor;
    pthread_mutex_lock(&app->state);
    TuiBuffer *t = app->front;
    app->front = app->back;
    app->back = t;
    app->animation_deadline = next;
    pthread_mutex_unlock(&app->state);
}

static void *render_main(void *opaque) {
    TuiApp *app = opaque;
    pthread_mutex_lock(&app->state);
    while (app->running) {
        uint64_t now = tui_now_ns();
        bool animate = app->animation_deadline && now >= app->animation_deadline;
        if (app->suspended || (!app->invalidated && !app->full_requested && !animate)) {
            if (app->animation_deadline && !app->suspended) {
                uint64_t wait = app->animation_deadline > now ? app->animation_deadline - now : 0;
                struct timespec ts;
                timespec_after(&ts, wait);
                (void)pthread_cond_timedwait(&app->render_cond, &app->state, &ts);
            } else {
                pthread_cond_wait(&app->render_cond, &app->state);
            }
            continue;
        }
        /* frame pacing: coalesce invalidations into at most fps frames */
        if (app->last_frame_ns && now < app->last_frame_ns + app->min_interval_ns && !app->full_requested) {
            struct timespec ts;
            timespec_after(&ts, app->last_frame_ns + app->min_interval_ns - now);
            (void)pthread_cond_timedwait(&app->render_cond, &app->state, &ts);
            continue;
        }
        bool full = app->full_requested;
        uint64_t generation = app->generation;
        uint64_t input_ns = app->pending_input_ns;
        app->full_requested = false;
        app->invalidated = false;
        app->pending_input_ns = 0;
        app->rendering = true;
        pthread_mutex_unlock(&app->state);
        render_frame(app, full, input_ns);
        pthread_mutex_lock(&app->state);
        app->rendering = false;
        if (generation > app->presented_generation) app->presented_generation = generation;
        pthread_cond_broadcast(&app->presented_cond);
    }
    pthread_mutex_unlock(&app->state);
    return NULL;
}

static void *input_main(void *opaque) {
    TuiApp *app = opaque;
    for (;;) {
        pthread_mutex_lock(&app->state);
        bool running = app->running, suspended = app->suspended;
        pthread_mutex_unlock(&app->state);
        if (!running) break;
        if (suspended) {
            struct timespec pause = {0, 20000000L};
            nanosleep(&pause, NULL);
            continue;
        }
        if (tui_backend_pump(app->backend, 100, emit_event, app) < 0) {
            struct timespec pause = {0, 50000000L};
            nanosleep(&pause, NULL);
        }
    }
    return NULL;
}

int tui_app_start(TuiApp *app) {
    if (app->started) return 0;
    app->running = true;
    if (pthread_create(&app->render_thread, NULL, render_main, app) != 0) {
        app->running = false;
        return -1;
    }
    if (pthread_create(&app->input_thread, NULL, input_main, app) != 0) {
        pthread_mutex_lock(&app->state);
        app->running = false;
        pthread_cond_broadcast(&app->render_cond);
        pthread_mutex_unlock(&app->state);
        pthread_join(app->render_thread, NULL);
        return -1;
    }
    app->started = true;
    return 0;
}

void tui_app_stop(TuiApp *app) {
    if (!app || !app->started) return;
    pthread_mutex_lock(&app->state);
    app->running = false;
    pthread_cond_broadcast(&app->render_cond);
    pthread_cond_broadcast(&app->event_cond);
    pthread_cond_broadcast(&app->presented_cond);
    pthread_mutex_unlock(&app->state);
    tui_backend_wake(app->backend);
    pthread_join(app->render_thread, NULL);
    pthread_join(app->input_thread, NULL);
    app->started = false;
}

void tui_app_free(TuiApp *app) {
    if (!app) return;
    tui_app_stop(app);
    for (size_t i = 0; i < app->queue_count; ++i)
        tui_event_free(&app->queue[(app->queue_head + i) % app->queue_capacity]);
    free(app->queue);
    free(app->spans);
    tui_buffer_free(&app->buffers[0]);
    tui_buffer_free(&app->buffers[1]);
    pthread_mutex_destroy(&app->model);
    pthread_mutex_destroy(&app->state);
    pthread_cond_destroy(&app->render_cond);
    pthread_cond_destroy(&app->event_cond);
    pthread_cond_destroy(&app->presented_cond);
    free(app);
}

void tui_app_lock(TuiApp *app) { pthread_mutex_lock(&app->model); }
void tui_app_unlock(TuiApp *app) { pthread_mutex_unlock(&app->model); }

void tui_app_invalidate(TuiApp *app) {
    pthread_mutex_lock(&app->state);
    app->invalidated = true;
    ++app->generation;
    pthread_cond_signal(&app->render_cond);
    pthread_mutex_unlock(&app->state);
}

void tui_app_redraw_full(TuiApp *app) {
    pthread_mutex_lock(&app->state);
    app->full_requested = true;
    ++app->generation;
    pthread_cond_signal(&app->render_cond);
    pthread_mutex_unlock(&app->state);
}

void tui_app_flush(TuiApp *app, int timeout_ms) {
    pthread_mutex_lock(&app->state);
    uint64_t target = ++app->generation;
    app->invalidated = true;
    pthread_cond_signal(&app->render_cond);
    if (!app->started || app->suspended) {
        pthread_mutex_unlock(&app->state);
        return;
    }
    struct timespec ts;
    timespec_after(&ts, (uint64_t)(timeout_ms > 0 ? timeout_ms : 1000) * 1000000ull);
    while (app->presented_generation < target && app->running) {
        if (pthread_cond_timedwait(&app->presented_cond, &app->state, &ts) == ETIMEDOUT) break;
    }
    pthread_mutex_unlock(&app->state);
}

void tui_app_size(TuiApp *app, int *cols, int *rows) {
    pthread_mutex_lock(&app->state);
    *cols = app->cols;
    *rows = app->rows;
    pthread_mutex_unlock(&app->state);
    if (!app->started) tui_backend_size(app->backend, cols, rows);
}

void tui_app_suspend(TuiApp *app) {
    pthread_mutex_lock(&app->state);
    app->suspended = true;
    while (app->rendering) {
        struct timespec ts;
        timespec_after(&ts, 50000000ull);
        (void)pthread_cond_timedwait(&app->presented_cond, &app->state, &ts);
    }
    pthread_mutex_unlock(&app->state);
    tui_backend_wake(app->backend);
    tui_backend_suspend(app->backend);
}

void tui_app_resume(TuiApp *app) {
    tui_backend_resume(app->backend);
    pthread_mutex_lock(&app->state);
    app->suspended = false;
    app->full_requested = true;
    pthread_cond_signal(&app->render_cond);
    pthread_mutex_unlock(&app->state);
}

TuiStats tui_app_stats(TuiApp *app) {
    pthread_mutex_lock(&app->state);
    TuiStats stats = app->stats;
    size_t frames = app->frame_samples < SAMPLES ? app->frame_samples : SAMPLES;
    size_t inputs = app->input_samples < SAMPLES ? app->input_samples : SAMPLES;
    stats.frame_ms_p50 = percentile(app->frame_ms, frames, 0.50);
    stats.frame_ms_p95 = percentile(app->frame_ms, frames, 0.95);
    stats.frame_ms_p99 = percentile(app->frame_ms, frames, 0.99);
    stats.frame_ms_max = percentile(app->frame_ms, frames, 1.0);
    stats.input_ms_p50 = percentile(app->input_ms, inputs, 0.50);
    stats.input_ms_p95 = percentile(app->input_ms, inputs, 0.95);
    stats.input_ms_p99 = percentile(app->input_ms, inputs, 0.99);
    uint64_t now = tui_now_ns();
    size_t n = app->frame_time_count < 256 ? app->frame_time_count : 256;
    unsigned recent = 0;
    for (size_t i = 0; i < n; ++i)
        if (now - app->frame_times[i] <= 1000000000ull) ++recent;
    stats.fps = recent;
    pthread_mutex_unlock(&app->state);
    return stats;
}

void tui_app_reset_stats(TuiApp *app) {
    pthread_mutex_lock(&app->state);
    memset(&app->stats, 0, sizeof(app->stats));
    app->frame_samples = app->input_samples = app->frame_time_count = 0;
    pthread_mutex_unlock(&app->state);
}

TuiBackend *tui_app_backend(TuiApp *app) { return app->backend; }

char *tui_app_screen_text(TuiApp *app) {
    pthread_mutex_lock(&app->state);
    const TuiBuffer *b = app->front;
    TuiOut out = {0};
    for (int y = 0; y < b->rows; ++y) {
        const TuiCell *row = &b->cells[(size_t)y * (size_t)b->cols];
        int end = b->cols;
        while (end > 0 && (row[end - 1].cp == ' ' || row[end - 1].cp == 0)) --end;
        for (int x = 0; x < end; ++x) {
            if (row[x].width == 0) continue;
            char utf8[4];
            size_t n = tui_utf8_encode(row[x].cp ? row[x].cp : ' ', utf8);
            tui_out_put(&out, utf8, n);
        }
        tui_out_str(&out, "\n");
    }
    pthread_mutex_unlock(&app->state);
    if (out.failed) { tui_out_free(&out); return NULL; }
    if (!out.data) return calloc(1, 1);
    return out.data;
}
