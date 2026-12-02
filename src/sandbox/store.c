/* Checkpoint store, action journal, rollbacks and change review (spec §13.2).
 * See include/asgend_sandbox.h for the model.
 *
 * Layout of a state directory:
 *   state.json                  counters, head, base, source
 *   objects/ab/<sha256>         file contents (read-only), shared by checkpoints
 *   checkpoints/cp-NNNNNN.json  tree manifest + metadata
 *   checkpoints/cp-NNNNNN.meta  metadata only (listing)
 *   actions/act-NNNNNN.json     one action: kind, before/after checkpoints, touched paths
 *   journal.jsonl, audit.jsonl  append-only logs
 *
 * All file-system access inside a guarded root goes through directory file
 * descriptors with O_NOFOLLOW, so a symlink planted in the workspace never
 * redirects a restore outside it.
 */
#include "sb_internal.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <openssl/evp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define SB_IO_CHUNK (256 * 1024)
#define SB_RACY_NS INT64_C(2000000000)
#define SB_TEXT_LIMIT (1024 * 1024)
#define SB_LIST_LIMIT 200

/* ------------------------------------------------------------------ basics */

void sb_err(char *err, size_t err_size, const char *fmt, ...) {
    if (!err || !err_size) return;
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(err, err_size, fmt, ap);
    va_end(ap);
}

int64_t sb_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

int64_t sb_mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

void sb_iso_time(char out[32]) {
    time_t now = time(NULL);
    struct tm tm;
    gmtime_r(&now, &tm);
    (void)strftime(out, 32, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

void sb_lock(SbStore *store) {
    pthread_mutex_lock(&store->mutex);
    if (store->lock_depth++ == 0) {
        while (flock(store->lock_fd, LOCK_EX) != 0 && errno == EINTR) {}
    }
}

void sb_unlock(SbStore *store) {
    if (--store->lock_depth == 0) (void)flock(store->lock_fd, LOCK_UN);
    pthread_mutex_unlock(&store->mutex);
}

static int write_all(int fd, const void *data, size_t len) {
    const char *p = data;
    while (len) {
        ssize_t n = write(fd, p, len);
        if (n < 0) { if (errno == EINTR) continue; return -1; }
        p += n; len -= (size_t)n;
    }
    return 0;
}

static void append_line(const char *path, json_object *record) {
    const char *text = json_object_to_json_string_ext(record, JSON_C_TO_STRING_PLAIN);
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd < 0) return;
    size_t len = strlen(text);
    char *line = malloc(len + 2);
    if (line) {
        memcpy(line, text, len);
        line[len] = '\n';
        (void)write_all(fd, line, len + 1);
        free(line);
    }
    close(fd);
}

void sb_journal(SbStore *store, const char *file, json_object *record) {
    char ts[32], path[PATH_MAX + 32];
    sb_iso_time(ts);
    json_object_object_add(record, "ts", json_object_new_string(ts));
    (void)snprintf(path, sizeof(path), "%s/%s", store->state, file);
    append_line(path, record);
    json_object_put(record);
}

void sb_audit(SbStore *store, const char *actor, const char *decision, const char *kind,
              const char *subject, const char *reason) {
    json_object *record = json_object_new_object();
    json_object_object_add(record, "actor", json_object_new_string(actor ? actor : ""));
    json_object_object_add(record, "decision", json_object_new_string(decision));
    json_object_object_add(record, "kind", json_object_new_string(kind));
    json_object_object_add(record, "subject", json_object_new_string(subject ? subject : ""));
    if (reason) json_object_object_add(record, "reason", json_object_new_string(reason));
    sb_journal(store, "audit.jsonl", record);
}

static int write_json_atomic(const char *path, json_object *value) {
    char tmp[PATH_MAX + 16];
    (void)snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    const char *text = json_object_to_json_string_ext(value, JSON_C_TO_STRING_PLAIN);
    int rc = write_all(fd, text, strlen(text));
    if (close(fd) != 0) rc = -1;
    if (rc == 0) rc = rename(tmp, path);
    if (rc != 0) (void)unlink(tmp);
    return rc;
}

static bool id_valid(const char *id, const char *prefix) {
    size_t plen = strlen(prefix);
    if (!id || strncmp(id, prefix, plen) != 0 || strlen(id) != plen + 6) return false;
    for (const char *p = id + plen; *p; ++p) if (*p < '0' || *p > '9') return false;
    return true;
}

static const char *jstr(json_object *obj, const char *key) {
    json_object *v = NULL;
    return obj && json_object_object_get_ex(obj, key, &v) && json_object_is_type(v, json_type_string)
        ? json_object_get_string(v) : NULL;
}

static int64_t jint(json_object *obj, const char *key) {
    json_object *v = NULL;
    return obj && json_object_object_get_ex(obj, key, &v) ? json_object_get_int64(v) : 0;
}

/* ------------------------------------------------------------------ trees */

static void tree_free(SbTree *t) {
    for (size_t i = 0; i < t->n; ++i) { free(t->v[i].path); free(t->v[i].target); }
    free(t->v);
    memset(t, 0, sizeof(*t));
}

static SbEntry *tree_add(SbTree *t) {
    if (t->n == t->cap) {
        size_t cap = t->cap ? t->cap * 2 : 64;
        SbEntry *grown = realloc(t->v, cap * sizeof(*grown));
        if (!grown) return NULL;
        t->v = grown;
        t->cap = cap;
    }
    SbEntry *e = &t->v[t->n++];
    memset(e, 0, sizeof(*e));
    return e;
}

static int entry_cmp(const void *a, const void *b) {
    return strcmp(((const SbEntry *)a)->path, ((const SbEntry *)b)->path);
}

static void tree_sort(SbTree *t) {
    if (t->n > 1) qsort(t->v, t->n, sizeof(*t->v), entry_cmp);
}

static const SbEntry *tree_find(const SbTree *t, const char *path) {
    if (!t || !t->n) return NULL;
    SbEntry key = {.path = (char *)path};
    return bsearch(&key, t->v, t->n, sizeof(*t->v), entry_cmp);
}

static bool entry_same(const SbEntry *a, const SbEntry *b) {
    if (!a || !b) return a == b;
    if (a->type != b->type) return false;
    if (a->type == 'l') return strcmp(a->target ? a->target : "", b->target ? b->target : "") == 0;
    if (a->mode != b->mode) return false;
    return a->type != 'f' || strcmp(a->sha, b->sha) == 0;
}

static bool trees_equal(const SbTree *a, const SbTree *b) {
    if (a->n != b->n) return false;
    for (size_t i = 0; i < a->n; ++i)
        if (strcmp(a->v[i].path, b->v[i].path) != 0 || !entry_same(&a->v[i], &b->v[i])) return false;
    return true;
}

static int entry_copy(SbEntry *dst, const SbEntry *src) {
    *dst = *src;
    dst->path = strdup(src->path);
    dst->target = src->target ? strdup(src->target) : NULL;
    return dst->path && (!src->target || dst->target) ? 0 : -1;
}

static json_object *tree_to_json(const SbTree *t) {
    json_object *arr = json_object_new_array_ext((int)t->n);
    for (size_t i = 0; i < t->n; ++i) {
        const SbEntry *e = &t->v[i];
        json_object *row = json_object_new_array_ext(8);
        char type[2] = {e->type, 0};
        json_object_array_add(row, json_object_new_string(e->path));
        json_object_array_add(row, json_object_new_string(type));
        json_object_array_add(row, json_object_new_int((int)e->mode));
        json_object_array_add(row, json_object_new_int64(e->size));
        json_object_array_add(row, json_object_new_string(e->type == 'l' ? (e->target ? e->target : "") : e->sha));
        json_object_array_add(row, json_object_new_int64(e->mtime_ns));
        json_object_array_add(row, json_object_new_int64(e->ctime_ns));
        json_object_array_add(row, json_object_new_int64((int64_t)e->ino));
        json_object_array_add(arr, row);
    }
    return arr;
}

static int tree_from_json(json_object *arr, SbTree *t) {
    if (!arr || !json_object_is_type(arr, json_type_array)) return -1;
    size_t n = json_object_array_length(arr);
    for (size_t i = 0; i < n; ++i) {
        json_object *row = json_object_array_get_idx(arr, i);
        if (!json_object_is_type(row, json_type_array) || json_object_array_length(row) < 8) return -1;
        SbEntry *e = tree_add(t);
        if (!e) return -1;
        const char *type = json_object_get_string(json_object_array_get_idx(row, 1));
        const char *ref = json_object_get_string(json_object_array_get_idx(row, 4));
        e->path = strdup(json_object_get_string(json_object_array_get_idx(row, 0)));
        e->type = type ? type[0] : 'f';
        e->mode = (uint32_t)json_object_get_int(json_object_array_get_idx(row, 2));
        e->size = json_object_get_int64(json_object_array_get_idx(row, 3));
        if (e->type == 'l') e->target = strdup(ref ? ref : "");
        else if (ref) (void)snprintf(e->sha, sizeof(e->sha), "%s", ref);
        e->mtime_ns = json_object_get_int64(json_object_array_get_idx(row, 5));
        e->ctime_ns = json_object_get_int64(json_object_array_get_idx(row, 6));
        e->ino = (uint64_t)json_object_get_int64(json_object_array_get_idx(row, 7));
        if (!e->path) return -1;
    }
    tree_sort(t);
    return 0;
}

/* ------------------------------------------------------------------ objects */

static void object_path(const SbStore *s, const char *sha, char *out, size_t n) {
    (void)snprintf(out, n, "%s/objects/%.2s/%s", s->state, sha, sha);
}

static bool object_exists(const SbStore *s, const char *sha) {
    char path[PATH_MAX + 96];
    object_path(s, sha, path, sizeof(path));
    return access(path, F_OK) == 0;
}

/* Copy in to out: a reflink clone when allowed and possible, else in-kernel copy, else read/write. */
static int copy_fd(int in, int out, bool try_clone) {
    if (try_clone && ioctl(out, FICLONE, in) == 0) return 0;
    if (lseek(in, 0, SEEK_SET) < 0 || ftruncate(out, 0) != 0 || lseek(out, 0, SEEK_SET) < 0) return -1;
    for (;;) {
        ssize_t n = copy_file_range(in, NULL, out, NULL, SB_IO_CHUNK * 16, 0);
        if (n == 0) return 0;
        if (n > 0) continue;
        if (errno == EINTR) continue;
        if (errno != EXDEV && errno != EINVAL && errno != ENOSYS && errno != EOPNOTSUPP) return -1;
        break;
    }
    char *buf = malloc(SB_IO_CHUNK);
    if (!buf) return -1;
    int rc = 0;
    for (;;) {
        ssize_t n = read(in, buf, SB_IO_CHUNK);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { rc = n < 0 ? -1 : 0; break; }
        if (write_all(out, buf, (size_t)n) != 0) { rc = -1; break; }
    }
    free(buf);
    return rc;
}

static int hash_fd(int fd, char sha[65]) {
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    char *buf = malloc(SB_IO_CHUNK);
    int rc = -1;
    if (!ctx || !buf || EVP_DigestInit_ex(ctx, EVP_sha256(), NULL) != 1) goto done;
    for (;;) {
        ssize_t n = read(fd, buf, SB_IO_CHUNK);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) goto done;
        if (n == 0) break;
        EVP_DigestUpdate(ctx, buf, (size_t)n);
    }
    unsigned char md[32];
    unsigned int len = 0;
    EVP_DigestFinal_ex(ctx, md, &len);
    for (unsigned i = 0; i < 32; ++i) (void)snprintf(sha + i * 2, 3, "%02x", md[i]);
    rc = 0;
done:
    free(buf);
    EVP_MD_CTX_free(ctx);
    return rc;
}

/* Store the open file as an object named by its hash (already known). */
static int object_store(SbStore *s, int fd, const char *sha, int64_t *new_bytes, int64_t size) {
    if (object_exists(s, sha)) return 0;
    char dir[PATH_MAX + 32], tmp[PATH_MAX + 48], path[PATH_MAX + 96];
    (void)snprintf(dir, sizeof(dir), "%s/objects/%.2s", s->state, sha);
    if (mkdir(dir, 0700) != 0 && errno != EEXIST) return -1;
    (void)snprintf(tmp, sizeof(tmp), "%s/objects/tmp.XXXXXX", s->state);
    int out = mkstemp(tmp);
    if (out < 0) return -1;
    int rc = copy_fd(fd, out, s->reflink);
    if (rc == 0) rc = fchmod(out, 0400);
    if (close(out) != 0) rc = -1;
    object_path(s, sha, path, sizeof(path));
    if (rc == 0) rc = rename(tmp, path);
    if (rc != 0) (void)unlink(tmp);
    else if (new_bytes) *new_bytes += size;
    return rc;
}

static char *read_fd_limited(int fd, size_t limit, size_t *len, bool *too_big) {
    struct stat st;
    *too_big = false;
    if (fstat(fd, &st) != 0) return NULL;
    if ((size_t)st.st_size > limit) { *too_big = true; return NULL; }
    char *data = malloc((size_t)st.st_size + 1);
    if (!data) return NULL;
    size_t got = 0;
    while (got < (size_t)st.st_size) {
        ssize_t n = read(fd, data + got, (size_t)st.st_size - got);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        got += (size_t)n;
    }
    data[got] = '\0';
    *len = got;
    return data;
}

static char *object_read(const SbStore *s, const char *sha, size_t *len, bool *too_big) {
    char path[PATH_MAX + 96];
    object_path(s, sha, path, sizeof(path));
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return NULL;
    char *data = read_fd_limited(fd, SB_TEXT_LIMIT, len, too_big);
    close(fd);
    return data;
}

/* ------------------------------------------------------------------ guarded paths */

/* Open the directory holding `rel`'s last component, never following symlinks.
   create: make missing directories (0700). *leaf points into rel. */
static int open_parent(int rootfd, const char *rel, bool create, const char **leaf) {
    int fd = dup(rootfd);
    if (fd < 0) return -1;
    const char *p = rel;
    for (;;) {
        const char *slash = strchr(p, '/');
        if (!slash) { *leaf = p; return fd; }
        size_t len = (size_t)(slash - p);
        char name[NAME_MAX + 1];
        if (len == 0 || len > NAME_MAX) { close(fd); errno = EINVAL; return -1; }
        memcpy(name, p, len);
        name[len] = '\0';
        if (!strcmp(name, ".") || !strcmp(name, "..")) { close(fd); errno = EINVAL; return -1; }
        int next = openat(fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (next < 0 && errno == ENOENT && create) {
            if (mkdirat(fd, name, 0700) != 0 && errno != EEXIST) { int e = errno; close(fd); errno = e; return -1; }
            next = openat(fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        }
        int e = errno;
        close(fd);
        if (next < 0) { errno = e; return -1; }
        fd = next;
        p = slash + 1;
    }
}

static int rm_rf_at(int parent, const char *name) {
    int fd = openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return unlinkat(parent, name, 0) == 0 || errno == ENOENT ? 0 : -1;
    DIR *d = fdopendir(fd);
    if (!d) { close(fd); return -1; }
    struct dirent *de;
    int rc = 0;
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        struct stat st;
        if (fstatat(dirfd(d), de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) continue;
        if (S_ISDIR(st.st_mode)) { if (fchmodat(dirfd(d), de->d_name, 0700, 0) != 0) { /* removal reports it */ } if (rm_rf_at(dirfd(d), de->d_name) != 0) rc = -1; }
        else if (unlinkat(dirfd(d), de->d_name, 0) != 0 && errno != ENOENT) rc = -1;
    }
    closedir(d);
    if (unlinkat(parent, name, AT_REMOVEDIR) != 0 && errno != ENOENT) rc = -1;
    return rc;
}

/* ------------------------------------------------------------------ scanning */

typedef struct {
    SbStore *s;
    const SbTree *cache;
    int64_t trust_before_ns;
    bool store;
    int64_t new_objects, new_bytes;
    SbTree *out;
    char *err;
    size_t err_size;
} ScanCtx;

static int fill_regular(ScanCtx *c, int dirfd, const char *name, const struct stat *st, SbEntry *e) {
    e->type = 'f';
    e->mode = st->st_mode & 07777;
    e->size = st->st_size;
    e->mtime_ns = (int64_t)st->st_mtim.tv_sec * 1000000000 + st->st_mtim.tv_nsec;
    e->ctime_ns = (int64_t)st->st_ctim.tv_sec * 1000000000 + st->st_ctim.tv_nsec;
    e->ino = st->st_ino;
    const SbEntry *cached = c->cache ? tree_find(c->cache, e->path) : NULL;
    if (cached && cached->type == 'f' && cached->size == e->size && cached->mtime_ns == e->mtime_ns &&
        cached->ctime_ns == e->ctime_ns && cached->ino == e->ino &&
        e->mtime_ns < c->trust_before_ns && e->ctime_ns < c->trust_before_ns &&
        (!c->store || object_exists(c->s, cached->sha))) {
        memcpy(e->sha, cached->sha, sizeof(e->sha));
        return 0;
    }
    int fd = openat(dirfd, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) { sb_err(c->err, c->err_size, "cannot read %s: %s", e->path, strerror(errno)); return -1; }
    int rc = hash_fd(fd, e->sha);
    if (rc == 0 && c->store) {
        bool existed = object_exists(c->s, e->sha);
        rc = object_store(c->s, fd, e->sha, &c->new_bytes, e->size);
        if (rc == 0 && !existed) c->new_objects++;
    }
    if (rc != 0) sb_err(c->err, c->err_size, "cannot snapshot %s: %s", e->path, strerror(errno));
    close(fd);
    return rc;
}

static int scan_dir(ScanCtx *c, int dirfd, const char *prefix) {
    int fd2 = dup(dirfd);
    DIR *d = fd2 >= 0 ? fdopendir(fd2) : NULL;
    if (!d) { if (fd2 >= 0) close(fd2); sb_err(c->err, c->err_size, "cannot list %s: %s", *prefix ? prefix : ".", strerror(errno)); return -1; }
    struct dirent *de;
    int rc = 0;
    while (rc == 0 && (de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        struct stat st;
        if (fstatat(dirfd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) continue;
        if (!S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode) && !S_ISLNK(st.st_mode)) { c->out->skipped++; continue; }
        size_t plen = strlen(prefix), nlen = strlen(de->d_name);
        char *rel = malloc(plen + nlen + 2);
        if (!rel) { rc = -1; break; }
        if (plen) { memcpy(rel, prefix, plen); rel[plen] = '/'; memcpy(rel + plen + 1, de->d_name, nlen + 1); }
        else memcpy(rel, de->d_name, nlen + 1);
        SbEntry *e = tree_add(c->out);
        if (!e) { free(rel); rc = -1; break; }
        e->path = rel;
        if (S_ISDIR(st.st_mode)) {
            e->type = 'd';
            e->mode = st.st_mode & 07777;
            e->mtime_ns = (int64_t)st.st_mtim.tv_sec * 1000000000 + st.st_mtim.tv_nsec;
            int sub = openat(dirfd, de->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (sub < 0) { sb_err(c->err, c->err_size, "cannot open %s: %s", rel, strerror(errno)); rc = -1; break; }
            rc = scan_dir(c, sub, rel);   /* e may move: rel stays valid (owned by the tree) */
            close(sub);
        } else if (S_ISLNK(st.st_mode)) {
            char target[PATH_MAX];
            ssize_t n = readlinkat(dirfd, de->d_name, target, sizeof(target) - 1);
            if (n < 0) { rc = -1; break; }
            target[n] = '\0';
            e->type = 'l';
            e->mode = 0777;
            e->size = n;
            e->target = strdup(target);
        } else {
            rc = fill_regular(c, dirfd, de->d_name, &st, e);
        }
    }
    closedir(d);
    return rc;
}

static int scan_root(SbStore *s, const char *root, const SbTree *cache, bool store, SbTree *out,
                     int64_t *new_objects, int64_t *new_bytes, char *err, size_t err_size) {
    memset(out, 0, sizeof(*out));
    int rootfd = open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (rootfd < 0) { sb_err(err, err_size, "cannot open %s: %s", root, strerror(errno)); return -1; }
    ScanCtx c = {.s = s, .cache = cache, .store = store, .out = out, .err = err, .err_size = err_size,
                 .trust_before_ns = cache ? cache->scanned_ns - SB_RACY_NS : 0};
    out->scanned_ns = sb_now_ns();
    int rc = scan_dir(&c, rootfd, "");
    close(rootfd);
    tree_sort(out);
    if (new_objects) *new_objects = c.new_objects;
    if (new_bytes) *new_bytes = c.new_bytes;
    if (rc != 0) tree_free(out);
    return rc;
}

/* One path (no store): exists=false when absent. */
static int stat_one(int rootfd, const char *rel, SbEntry *e, bool *exists) {
    memset(e, 0, sizeof(*e));
    *exists = false;
    const char *leaf;
    int dfd = open_parent(rootfd, rel, false, &leaf);
    if (dfd < 0) return errno == ENOENT || errno == ENOTDIR ? 0 : -1;
    struct stat st;
    int rc = 0;
    if (fstatat(dfd, leaf, &st, AT_SYMLINK_NOFOLLOW) != 0) { rc = errno == ENOENT ? 0 : -1; close(dfd); return rc; }
    e->path = strdup(rel);
    *exists = true;
    if (S_ISDIR(st.st_mode)) { e->type = 'd'; e->mode = st.st_mode & 07777; }
    else if (S_ISLNK(st.st_mode)) {
        char target[PATH_MAX];
        ssize_t n = readlinkat(dfd, leaf, target, sizeof(target) - 1);
        target[n > 0 ? n : 0] = '\0';
        e->type = 'l'; e->mode = 0777; e->target = strdup(target);
    } else if (S_ISREG(st.st_mode)) {
        e->type = 'f'; e->mode = st.st_mode & 07777; e->size = st.st_size;
        int fd = openat(dfd, leaf, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        rc = fd >= 0 ? hash_fd(fd, e->sha) : -1;
        if (fd >= 0) close(fd);
    } else { e->type = '?'; }
    close(dfd);
    return rc;
}

/* ------------------------------------------------------------------ state */

static json_object *state_load(SbStore *s) {
    char path[PATH_MAX + 16];
    (void)snprintf(path, sizeof(path), "%s/state.json", s->state);
    json_object *state = json_object_from_file(path);
    if (!state || !json_object_is_type(state, json_type_object)) {
        if (state) json_object_put(state);
        state = json_object_new_object();
    }
    return state;
}

static int state_save(SbStore *s, json_object *state) {
    char path[PATH_MAX + 16];
    (void)snprintf(path, sizeof(path), "%s/state.json", s->state);
    return write_json_atomic(path, state);
}

static void state_set(json_object *state, const char *key, const char *value) {
    if (value) json_object_object_add(state, key, json_object_new_string(value));
    else json_object_object_del(state, key);
}

static int next_id(json_object *state, const char *counter, const char *prefix, char id[SB_ID_MAX]) {
    int64_t n = jint(state, counter) + 1;
    if (n > 999999) return -1;
    json_object_object_add(state, counter, json_object_new_int64(n));
    (void)snprintf(id, SB_ID_MAX, "%s%06lld", prefix, (long long)n);
    return 0;
}

static void checkpoint_path(const SbStore *s, const char *id, const char *ext, char *out, size_t n) {
    (void)snprintf(out, n, "%s/checkpoints/%s.%s", s->state, id, ext);
}

static int checkpoint_load(SbStore *s, const char *id, SbTree *tree, json_object **meta, char *err, size_t err_size) {
    memset(tree, 0, sizeof(*tree));
    if (!id_valid(id, "cp-")) { sb_err(err, err_size, "invalid checkpoint id"); return -1; }
    char path[PATH_MAX + 64];
    checkpoint_path(s, id, "json", path, sizeof(path));
    json_object *doc = json_object_from_file(path);
    if (!doc) { sb_err(err, err_size, "checkpoint %s not found", id); return -1; }
    json_object *entries = NULL;
    json_object_object_get_ex(doc, "entries", &entries);
    if (tree_from_json(entries, tree) != 0) {
        json_object_put(doc); tree_free(tree);
        sb_err(err, err_size, "checkpoint %s is damaged", id);
        return -1;
    }
    tree->scanned_ns = jint(doc, "scanned_ns");
    if (meta) { json_object_object_del(doc, "entries"); *meta = doc; }
    else json_object_put(doc);
    return 0;
}

static json_object *tree_stats(const SbTree *t) {
    int64_t files = 0, dirs = 0, links = 0, bytes = 0;
    for (size_t i = 0; i < t->n; ++i) {
        if (t->v[i].type == 'f') { files++; bytes += t->v[i].size; }
        else if (t->v[i].type == 'd') dirs++;
        else links++;
    }
    json_object *o = json_object_new_object();
    json_object_object_add(o, "files", json_object_new_int64(files));
    json_object_object_add(o, "dirs", json_object_new_int64(dirs));
    json_object_object_add(o, "links", json_object_new_int64(links));
    json_object_object_add(o, "bytes", json_object_new_int64(bytes));
    json_object_object_add(o, "skipped", json_object_new_int(t->skipped));
    return o;
}

static int checkpoint_write(SbStore *s, json_object *state, const SbTree *tree, const char *label, const char *actor,
                            bool pinned, char id[SB_ID_MAX], char *err, size_t err_size) {
    if (next_id(state, "next_checkpoint", "cp-", id) != 0) { sb_err(err, err_size, "checkpoint counter exhausted"); return -1; }
    char created[32];
    sb_iso_time(created);
    json_object *meta = json_object_new_object();
    json_object_object_add(meta, "id", json_object_new_string(id));
    json_object_object_add(meta, "label", json_object_new_string(label ? label : ""));
    json_object_object_add(meta, "actor", json_object_new_string(actor ? actor : ""));
    json_object_object_add(meta, "created_at", json_object_new_string(created));
    json_object_object_add(meta, "parent", json_object_new_string(jstr(state, "head") ? jstr(state, "head") : ""));
    json_object_object_add(meta, "pinned", json_object_new_boolean(pinned));
    json_object_object_add(meta, "scanned_ns", json_object_new_int64(tree->scanned_ns));
    json_object_object_add(meta, "stats", tree_stats(tree));
    if (s->context) json_object_object_add(meta, "context", json_object_get(s->context));
    char path[PATH_MAX + 64];
    checkpoint_path(s, id, "meta", path, sizeof(path));
    int rc = write_json_atomic(path, meta);
    json_object *doc = json_object_get(meta);
    json_object_object_add(doc, "entries", tree_to_json(tree));
    checkpoint_path(s, id, "json", path, sizeof(path));
    if (rc == 0) rc = write_json_atomic(path, doc);
    json_object_object_del(doc, "entries");
    json_object_put(doc);
    json_object_put(meta);
    if (rc != 0) { sb_err(err, err_size, "cannot write checkpoint: %s", strerror(errno)); return -1; }
    state_set(state, "head", id);
    return state_save(s, state);
}

static void checkpoint_set_pinned(SbStore *s, const char *id, bool pinned) {
    const char *exts[] = {"meta", "json"};
    for (size_t i = 0; i < 2; ++i) {
        char path[PATH_MAX + 64];
        checkpoint_path(s, id, exts[i], path, sizeof(path));
        json_object *doc = json_object_from_file(path);
        if (!doc) continue;
        json_object_object_add(doc, "pinned", json_object_new_boolean(pinned));
        (void)write_json_atomic(path, doc);
        json_object_put(doc);
    }
}

/* ------------------------------------------------------------------ open/close */

static int mkdir_p(const char *path, mode_t mode) {
    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof(tmp), "%s", path) >= (int)sizeof(tmp)) { errno = ENAMETOOLONG; return -1; }
    for (char *p = tmp + 1; *p; ++p) {
        if (*p != '/') continue;
        *p = '\0';
        if (mkdir(tmp, mode) != 0 && errno != EEXIST) return -1;
        *p = '/';
    }
    return mkdir(tmp, mode) != 0 && errno != EEXIST ? -1 : 0;
}

static bool path_within(const char *child, const char *parent) {
    size_t n = strlen(parent);
    return strncmp(child, parent, n) == 0 && (child[n] == '/' || child[n] == '\0');
}

static bool probe_reflink(const char *dir) {
    char a[PATH_MAX + 32], b[PATH_MAX + 32];
    (void)snprintf(a, sizeof(a), "%s/.probe-a.XXXXXX", dir);
    (void)snprintf(b, sizeof(b), "%s/.probe-b.XXXXXX", dir);
    int fa = mkstemp(a), fb = fa >= 0 ? mkstemp(b) : -1;
    bool ok = false;
    if (fa >= 0 && fb >= 0 && write_all(fa, "asgend", 6) == 0) ok = ioctl(fb, FICLONE, fa) == 0;
    if (fa >= 0) { close(fa); (void)unlink(a); }
    if (fb >= 0) { close(fb); (void)unlink(b); }
    return ok;
}

SbStore *sb_open(const char *workspace, const char *state_dir, char *err, size_t err_size) {
    if (!workspace || !*workspace || !state_dir || !*state_dir) { sb_err(err, err_size, "workspace and state directory are required"); return NULL; }
    if (mkdir_p(workspace, 0700) != 0 || mkdir_p(state_dir, 0700) != 0) {
        sb_err(err, err_size, "cannot create sandbox directories: %s", strerror(errno));
        return NULL;
    }
    SbStore *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->lock_fd = -1;
    if (!realpath(workspace, s->workspace) || !realpath(state_dir, s->state)) {
        sb_err(err, err_size, "cannot resolve sandbox directories: %s", strerror(errno));
        free(s);
        return NULL;
    }
    if (path_within(s->state, s->workspace) || path_within(s->workspace, s->state)) {
        sb_err(err, err_size, "the state directory must be outside the workspace and vice versa");
        free(s);
        return NULL;
    }
    const char *subdirs[] = {"objects", "checkpoints", "actions", "tmp"};
    for (size_t i = 0; i < 4; ++i) {
        char path[PATH_MAX + 16];
        (void)snprintf(path, sizeof(path), "%s/%s", s->state, subdirs[i]);
        if (mkdir(path, 0700) != 0 && errno != EEXIST) { sb_err(err, err_size, "cannot create %s: %s", path, strerror(errno)); free(s); return NULL; }
    }
    char lock[PATH_MAX + 8];
    (void)snprintf(lock, sizeof(lock), "%s/lock", s->state);
    s->lock_fd = open(lock, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (s->lock_fd < 0) { sb_err(err, err_size, "cannot open the store lock: %s", strerror(errno)); free(s); return NULL; }
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&s->mutex, &attr);
    pthread_mutexattr_destroy(&attr);
    struct stat ws, st;
    char objects[PATH_MAX + 16];
    (void)snprintf(objects, sizeof(objects), "%s/objects", s->state);
    s->reflink = stat(s->workspace, &ws) == 0 && stat(s->state, &st) == 0 && ws.st_dev == st.st_dev && probe_reflink(objects);
    s->retention = 0;
    return s;
}

void sb_close(SbStore *store) {
    if (!store) return;
    if (store->lock_fd >= 0) close(store->lock_fd);
    pthread_mutex_destroy(&store->mutex);
    if (store->context) json_object_put(store->context);
    free(store);
}

const char *sb_backend(const SbStore *store) { return store->reflink ? "reflink" : "objects"; }
void sb_set_retention(SbStore *store, int max_checkpoints) { store->retention = max_checkpoints > 0 ? max_checkpoints : 0; }

void sb_set_context(SbStore *store, json_object *context) {
    if (store->context) json_object_put(store->context);
    store->context = context ? json_object_get(context) : NULL;
}

/* ------------------------------------------------------------------ checkpoints */

static json_object *gc_locked(SbStore *s, bool force);

/* Snapshot the workspace; with reuse, return the head when nothing changed. */
static int checkpoint_locked(SbStore *s, const char *label, const char *actor, bool reuse, bool pinned,
                             char id[SB_ID_MAX], SbTree *keep, json_object **info, char *err, size_t err_size) {
    int64_t t0 = sb_mono_ms();
    json_object *state = state_load(s);
    const char *head = jstr(state, "head");
    SbTree cache = {0}, tree = {0};
    bool have_cache = head && checkpoint_load(s, head, &cache, NULL, NULL, 0) == 0;
    int64_t new_objects = 0, new_bytes = 0;
    int rc = scan_root(s, s->workspace, have_cache ? &cache : NULL, true, &tree, &new_objects, &new_bytes, err, err_size);
    bool reused = false;
    if (rc == 0 && reuse && have_cache && trees_equal(&cache, &tree)) {
        (void)snprintf(id, SB_ID_MAX, "%s", head);
        reused = true;
    } else if (rc == 0) {
        rc = checkpoint_write(s, state, &tree, label, actor, pinned, id, err, err_size);
        if (rc == 0) {
            json_object *record = json_object_new_object();
            json_object_object_add(record, "event", json_object_new_string("checkpoint"));
            json_object_object_add(record, "id", json_object_new_string(id));
            json_object_object_add(record, "label", json_object_new_string(label ? label : ""));
            json_object_object_add(record, "actor", json_object_new_string(actor ? actor : ""));
            json_object_object_add(record, "files", json_object_new_int64((int64_t)tree.n));
            json_object_object_add(record, "new_objects", json_object_new_int64(new_objects));
            sb_journal(s, "journal.jsonl", record);
        }
    }
    if (rc == 0 && info) {
        *info = json_object_new_object();
        json_object_object_add(*info, "id", json_object_new_string(id));
        json_object_object_add(*info, "label", json_object_new_string(label ? label : ""));
        json_object_object_add(*info, "reused", json_object_new_boolean(reused));
        json_object_object_add(*info, "stats", tree_stats(&tree));
        json_object_object_add(*info, "new_objects", json_object_new_int64(new_objects));
        json_object_object_add(*info, "new_bytes", json_object_new_int64(new_bytes));
        json_object_object_add(*info, "ms", json_object_new_int64(sb_mono_ms() - t0));
    }
    if (rc == 0 && keep) *keep = tree;
    else tree_free(&tree);
    tree_free(&cache);
    json_object_put(state);
    if (rc == 0 && !reused && s->retention > 0) { json_object *g = gc_locked(s, false); if (g) json_object_put(g); }
    return rc;
}

int sb_checkpoint(SbStore *store, const char *label, const char *actor, char id[SB_ID_MAX],
                  json_object **info, char *err, size_t err_size) {
    sb_lock(store);
    int rc = checkpoint_locked(store, label, actor, false, false, id, NULL, info, err, err_size);
    sb_unlock(store);
    return rc;
}

/* ------------------------------------------------------------------ diff */

typedef struct {
    const SbEntry *a, *b;   /* from, to (NULL: absent) */
    const char *path;
    const char *change;     /* added | deleted | modified | type | mode */
} SbChange;

static size_t tree_diff(const SbTree *a, const SbTree *b, SbChange **out) {
    size_t cap = 16, n = 0, i = 0, j = 0;
    SbChange *v = malloc(cap * sizeof(*v));
    while (v && (i < a->n || j < b->n)) {
        int cmp = i == a->n ? 1 : j == b->n ? -1 : strcmp(a->v[i].path, b->v[j].path);
        SbChange c = {0};
        if (cmp < 0) { c = (SbChange){&a->v[i], NULL, a->v[i].path, "deleted"}; ++i; }
        else if (cmp > 0) { c = (SbChange){NULL, &b->v[j], b->v[j].path, "added"}; ++j; }
        else {
            const SbEntry *x = &a->v[i++], *y = &b->v[j++];
            if (entry_same(x, y)) continue;
            const char *kind = x->type != y->type ? "type"
                : (x->type == 'f' && strcmp(x->sha, y->sha) != 0) || x->type == 'l' ? "modified" : "mode";
            c = (SbChange){x, y, x->path, kind};
        }
        if (n == cap) {
            cap *= 2;
            SbChange *grown = realloc(v, cap * sizeof(*v));
            if (!grown) { free(v); v = NULL; break; }
            v = grown;
        }
        v[n++] = c;
    }
    *out = v;
    return v ? n : 0;
}

static const char *kind_name(char type) {
    return type == 'd' ? "directory" : type == 'l' ? "symlink" : "file";
}

static char *workspace_read(const SbStore *s, const char *rel, size_t *len, bool *too_big) {
    int rootfd = open(s->workspace, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (rootfd < 0) return NULL;
    const char *leaf;
    int dfd = open_parent(rootfd, rel, false, &leaf);
    close(rootfd);
    if (dfd < 0) return NULL;
    int fd = openat(dfd, leaf, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    close(dfd);
    if (fd < 0) return NULL;
    char *data = read_fd_limited(fd, SB_TEXT_LIMIT, len, too_big);
    close(fd);
    return data;
}

/* b_live: the "to" side is the workspace itself (not stored objects). */
static json_object *changes_json(SbStore *s, const SbChange *changes, size_t n, bool with_text, bool b_live) {
    json_object *arr = json_object_new_array();
    for (size_t i = 0; i < n; ++i) {
        const SbChange *c = &changes[i];
        json_object *o = json_object_new_object();
        const SbEntry *e = c->b ? c->b : c->a;
        json_object_object_add(o, "path", json_object_new_string(c->path));
        json_object_object_add(o, "change", json_object_new_string(c->change));
        json_object_object_add(o, "kind", json_object_new_string(kind_name(e->type)));
        if (c->a && c->a->type == 'f') json_object_object_add(o, "size_before", json_object_new_int64(c->a->size));
        if (c->b && c->b->type == 'f') json_object_object_add(o, "size_after", json_object_new_int64(c->b->size));
        if (!strcmp(c->change, "mode") || (c->a && c->b && c->a->mode != c->b->mode && c->a->type == c->b->type)) {
            char before[8], after[8];
            (void)snprintf(before, sizeof(before), "%04o", c->a->mode);
            (void)snprintf(after, sizeof(after), "%04o", c->b->mode);
            json_object_object_add(o, "mode_before", json_object_new_string(before));
            json_object_object_add(o, "mode_after", json_object_new_string(after));
        }
        if (with_text && ((c->a && c->a->type == 'f') || (c->b && c->b->type == 'f')) && strcmp(c->change, "mode") != 0) {
            size_t alen = 0, blen = 0;
            bool abig = false, bbig = false;
            char *ad = c->a && c->a->type == 'f' ? object_read(s, c->a->sha, &alen, &abig) : NULL;
            char *bd = NULL;
            if (c->b && c->b->type == 'f')
                bd = b_live ? workspace_read(s, c->path, &blen, &bbig) : object_read(s, c->b->sha, &blen, &bbig);
            char aname[PATH_MAX + 8] = "/dev/null", bname[PATH_MAX + 8] = "/dev/null";
            if (c->a) (void)snprintf(aname, sizeof(aname), "a/%s", c->path);
            if (c->b) (void)snprintf(bname, sizeof(bname), "b/%s", c->path);
            char *text = abig || bbig ? NULL : sb_text_diff(ad ? ad : "", alen, bd ? bd : "", blen, aname, bname);
            if (text) json_object_object_add(o, "diff", json_object_new_string(text));
            else json_object_object_add(o, "binary", json_object_new_boolean(true));
            free(text); free(ad); free(bd);
        }
        json_object_array_add(arr, o);
    }
    return arr;
}

json_object *sb_diff(SbStore *store, const char *from, const char *to, bool with_text, char *err, size_t err_size) {
    sb_lock(store);
    SbTree a = {0}, b = {0}, cache = {0};
    json_object *result = NULL;
    if (checkpoint_load(store, from, &a, NULL, err, err_size) != 0) goto done;
    if (to && *to) {
        if (checkpoint_load(store, to, &b, NULL, err, err_size) != 0) goto done;
    } else {
        json_object *state = state_load(store);
        const char *head = jstr(state, "head");
        bool cached = head && checkpoint_load(store, head, &cache, NULL, NULL, 0) == 0;
        int rc = scan_root(store, store->workspace, cached ? &cache : NULL, false, &b, NULL, NULL, err, err_size);
        json_object_put(state);
        if (rc != 0) goto done;
    }
    SbChange *changes = NULL;
    size_t n = tree_diff(&a, &b, &changes);
    result = json_object_new_object();
    json_object_object_add(result, "from", json_object_new_string(from));
    json_object_object_add(result, "to", json_object_new_string(to && *to ? to : "workspace"));
    json_object_object_add(result, "changes", changes_json(store, changes, n, with_text, !(to && *to)));
    int64_t added = 0, deleted = 0, modified = 0;
    for (size_t i = 0; i < n; ++i) {
        if (!strcmp(changes[i].change, "added")) added++;
        else if (!strcmp(changes[i].change, "deleted")) deleted++;
        else modified++;
    }
    json_object *stats = json_object_new_object();
    json_object_object_add(stats, "added", json_object_new_int64(added));
    json_object_object_add(stats, "deleted", json_object_new_int64(deleted));
    json_object_object_add(stats, "modified", json_object_new_int64(modified));
    json_object_object_add(result, "stats", stats);
    free(changes);
done:
    tree_free(&a); tree_free(&b); tree_free(&cache);
    sb_unlock(store);
    return result;
}

/* ------------------------------------------------------------------ restore plans */

static int cmp_change_desc(const void *x, const void *y) {
    return strcmp(((const SbChange *)y)->path, ((const SbChange *)x)->path);
}
static int cmp_change_asc(const void *x, const void *y) {
    return strcmp(((const SbChange *)x)->path, ((const SbChange *)y)->path);
}

static unsigned restore_counter;

static int restore_file(SbStore *s, int dfd, const char *leaf, const SbEntry *want) {
    char obj[PATH_MAX + 96];
    object_path(s, want->sha, obj, sizeof(obj));
    int src = open(obj, O_RDONLY | O_CLOEXEC);
    if (src < 0) return -1;
    char tmp[64];
    (void)snprintf(tmp, sizeof(tmp), ".sb-restore-%d-%u", (int)getpid(), __atomic_add_fetch(&restore_counter, 1, __ATOMIC_RELAXED));
    int out = openat(dfd, tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (out < 0) { close(src); return -1; }
    int rc = copy_fd(src, out, s->reflink);
    if (rc == 0) rc = fchmod(out, want->mode & 07777);
    if (close(out) != 0) rc = -1;
    close(src);
    if (rc == 0) rc = renameat(dfd, tmp, dfd, leaf);
    if (rc != 0) (void)unlinkat(dfd, tmp, 0);
    return rc;
}

/* Directories made writable for the owner while a plan runs (a read-only
   directory must still receive its restored children); restored afterwards. */
typedef struct { char *path; mode_t mode; } Unlocked;
typedef struct { Unlocked *v; size_t n, cap; } UnlockList;

static void parent_of(const char *path, char *out, size_t size) {
    const char *slash = strrchr(path, '/');
    size_t len = slash ? (size_t)(slash - path) : 0;
    if (len >= size) len = size - 1;
    memcpy(out, path, len);
    out[len] = '\0';
}

static void ensure_writable(int dfd, const char *path, UnlockList *list) {
    struct stat st;
    if (fstat(dfd, &st) != 0 || (st.st_mode & S_IWUSR && st.st_mode & S_IXUSR) || geteuid() == 0) return;
    char parent[PATH_MAX];
    parent_of(path, parent, sizeof(parent));
    for (size_t i = 0; i < list->n; ++i) if (!strcmp(list->v[i].path, parent)) return;
    if (fchmod(dfd, (st.st_mode & 07777) | S_IRWXU) != 0) return;
    if (list->n == list->cap) {
        size_t cap = list->cap ? list->cap * 2 : 8;
        Unlocked *g = realloc(list->v, cap * sizeof(*g));
        if (!g) return;
        list->v = g; list->cap = cap;
    }
    list->v[list->n].path = strdup(parent);
    list->v[list->n++].mode = st.st_mode & 07777;
}

static void restore_unlocked(int rootfd, UnlockList *list, const SbChange *changes, size_t n) {
    for (size_t i = list->n; i-- > 0;) {
        const char *path = list->v[i].path;
        bool planned = false;   /* the plan's directory-mode pass already set it */
        for (size_t k = 0; k < n && !planned; ++k) planned = changes[k].b && changes[k].b->type == 'd' && !strcmp(changes[k].path, path);
        if (!planned) {
            if (!*path) (void)fchmod(rootfd, list->v[i].mode);
            else {
                const char *leaf;
                int dfd = open_parent(rootfd, path, false, &leaf);
                if (dfd >= 0) { if (fchmodat(dfd, leaf, list->v[i].mode, 0) != 0) { /* best effort */ } close(dfd); }
            }
        }
        free(list->v[i].path);
    }
    free(list->v);
}

/* Bring every change's path from c->a (current) to c->b (wanted; NULL removes it) under rootfd.
   Object contents come from the store. Records failures in `failed`. */
static int apply_plan(SbStore *s, int rootfd, SbChange *changes, size_t n, json_object *failed) {
    int errors = 0;
    UnlockList unlocked = {0};
    qsort(changes, n, sizeof(*changes), cmp_change_desc);
    for (size_t i = 0; i < n; ++i) {        /* removals, deepest first */
        const SbChange *c = &changes[i];
        if (!c->a || (c->b && c->a->type == c->b->type)) continue;
        const char *leaf;
        int dfd = open_parent(rootfd, c->path, false, &leaf);
        if (dfd < 0) continue;              /* parent already gone */
        ensure_writable(dfd, c->path, &unlocked);
        int rc = c->a->type == 'd' ? rm_rf_at(dfd, leaf) : unlinkat(dfd, leaf, 0);
        if (rc != 0 && errno != ENOENT) { errors++; json_object_array_add(failed, json_object_new_string(c->path)); }
        close(dfd);
    }
    qsort(changes, n, sizeof(*changes), cmp_change_asc);
    for (size_t i = 0; i < n; ++i) {        /* creations and updates, parents first */
        const SbChange *c = &changes[i];
        const SbEntry *want = c->b;
        if (!want) continue;
        const char *leaf;
        int dfd = open_parent(rootfd, c->path, true, &leaf);
        int rc = dfd < 0 ? -1 : 0;
        bool same_type = c->a && c->a->type == want->type;
        if (rc == 0) ensure_writable(dfd, c->path, &unlocked);
        if (rc == 0 && want->type == 'd') {
            if (!same_type && mkdirat(dfd, leaf, 0700) != 0 && errno != EEXIST) rc = -1;
            else if (same_type && geteuid() != 0 && fchmodat(dfd, leaf, (want->mode & 07777) | S_IRWXU, 0) != 0) rc = -1;
        } else if (rc == 0 && want->type == 'f') {
            if (same_type && !strcmp(c->a->sha, want->sha)) rc = fchmodat(dfd, leaf, want->mode & 07777, 0);
            else rc = restore_file(s, dfd, leaf, want);
        } else if (rc == 0 && want->type == 'l') {
            if (same_type) (void)unlinkat(dfd, leaf, 0);
            rc = symlinkat(want->target ? want->target : "", dfd, leaf);
        }
        if (rc != 0) { errors++; json_object_array_add(failed, json_object_new_string(c->path)); }
        if (dfd >= 0) close(dfd);
    }
    qsort(changes, n, sizeof(*changes), cmp_change_desc);
    for (size_t i = 0; i < n; ++i) {        /* directory modes last: a read-only directory must be filled first */
        const SbChange *c = &changes[i];
        if (!c->b || c->b->type != 'd') continue;
        const char *leaf;
        int dfd = open_parent(rootfd, c->path, false, &leaf);
        if (dfd < 0) continue;
        if (fchmodat(dfd, leaf, c->b->mode & 07777, 0) != 0) { errors++; json_object_array_add(failed, json_object_new_string(c->path)); }
        close(dfd);
    }
    restore_unlocked(rootfd, &unlocked, changes, n);
    qsort(changes, n, sizeof(*changes), cmp_change_asc);
    return errors ? -1 : 0;
}

static json_object *paths_json(const SbChange *changes, size_t n) {
    json_object *arr = json_object_new_array();
    for (size_t i = 0; i < n; ++i) {
        json_object *o = json_object_new_object();
        json_object_object_add(o, "path", json_object_new_string(changes[i].path));
        json_object_object_add(o, "change", json_object_new_string(changes[i].change));
        json_object_array_add(arr, o);
    }
    return arr;
}

/* ------------------------------------------------------------------ actions */

static void action_path(const SbStore *s, const char *id, char *out, size_t n) {
    (void)snprintf(out, n, "%s/actions/%s.json", s->state, id);
}

static json_object *action_load(SbStore *s, const char *id, char *err, size_t err_size) {
    if (!id_valid(id, "act-")) { sb_err(err, err_size, "invalid action id"); return NULL; }
    char path[PATH_MAX + 64];
    action_path(s, id, path, sizeof(path));
    json_object *a = json_object_from_file(path);
    if (!a) sb_err(err, err_size, "action %s not found", id);
    return a;
}

static int action_save(SbStore *s, json_object *action) {
    char path[PATH_MAX + 64];
    action_path(s, jstr(action, "id"), path, sizeof(path));
    return write_json_atomic(path, action);
}

static int action_begin_locked(SbStore *s, const char *kind, const char *summary, const char *actor,
                               char action_id[SB_ID_MAX], char before[SB_ID_MAX], char *err, size_t err_size) {
    char label[160];
    (void)snprintf(label, sizeof(label), "before %s", kind);
    if (checkpoint_locked(s, label, actor, true, false, before, NULL, NULL, err, err_size) != 0) return -1;
    json_object *state = state_load(s);
    int rc = next_id(state, "next_action", "act-", action_id);
    if (rc == 0) rc = state_save(s, state);
    json_object_put(state);
    if (rc != 0) { sb_err(err, err_size, "cannot allocate an action id"); return -1; }
    char started[32];
    sb_iso_time(started);
    json_object *action = json_object_new_object();
    json_object_object_add(action, "id", json_object_new_string(action_id));
    json_object_object_add(action, "kind", json_object_new_string(kind));
    json_object_object_add(action, "summary", json_object_new_string(summary ? summary : ""));
    json_object_object_add(action, "actor", json_object_new_string(actor ? actor : ""));
    json_object_object_add(action, "status", json_object_new_string("running"));
    json_object_object_add(action, "before", json_object_new_string(before));
    json_object_object_add(action, "started_at", json_object_new_string(started));
    rc = action_save(s, action);
    json_object *record = json_object_new_object();
    json_object_object_add(record, "event", json_object_new_string("action_begin"));
    json_object_object_add(record, "id", json_object_new_string(action_id));
    json_object_object_add(record, "kind", json_object_new_string(kind));
    json_object_object_add(record, "summary", json_object_new_string(summary ? summary : ""));
    json_object_object_add(record, "actor", json_object_new_string(actor ? actor : ""));
    json_object_object_add(record, "before", json_object_new_string(before));
    sb_journal(s, "journal.jsonl", record);
    json_object_put(action);
    if (rc != 0) sb_err(err, err_size, "cannot record the action: %s", strerror(errno));
    return rc;
}

int sb_action_begin(SbStore *store, const char *kind, const char *summary, const char *actor,
                    char action_id[SB_ID_MAX], char *err, size_t err_size) {
    char before[SB_ID_MAX];
    sb_lock(store);
    int rc = action_begin_locked(store, kind && *kind ? kind : "action", summary, actor, action_id, before, err, err_size);
    sb_unlock(store);
    return rc;
}

/* Finish an action whose after-state is the workspace now (after == NULL) or a known checkpoint. */
static int action_end_locked(SbStore *s, const char *action_id, int status, json_object *detail, const char *after_known,
                             json_object **touched_out, char *err, size_t err_size) {
    json_object *action = action_load(s, action_id, err, err_size);
    if (!action) return -1;
    char after[SB_ID_MAX];
    int rc = 0;
    if (after_known) (void)snprintf(after, sizeof(after), "%s", after_known);
    else {
        char label[160];
        (void)snprintf(label, sizeof(label), "after %s", jstr(action, "kind") ? jstr(action, "kind") : "action");
        rc = checkpoint_locked(s, label, jstr(action, "actor"), true, false, after, NULL, NULL, err, err_size);
    }
    SbTree before_tree = {0}, after_tree = {0};
    SbChange *changes = NULL;
    size_t n = 0;
    if (rc == 0 && checkpoint_load(s, jstr(action, "before"), &before_tree, NULL, err, err_size) == 0 &&
        checkpoint_load(s, after, &after_tree, NULL, err, err_size) == 0) {
        n = tree_diff(&before_tree, &after_tree, &changes);
    } else rc = -1;
    if (rc == 0) {
        char finished[32];
        sb_iso_time(finished);
        json_object *touched = paths_json(changes, n);
        json_object_object_add(action, "after", json_object_new_string(after));
        json_object_object_add(action, "status", json_object_new_string(status == 0 ? "done" : "failed"));
        json_object_object_add(action, "exit_status", json_object_new_int(status));
        json_object_object_add(action, "finished_at", json_object_new_string(finished));
        json_object_object_add(action, "touched", touched);
        if (detail) json_object_object_add(action, "detail", json_object_get(detail));
        rc = action_save(s, action);
        json_object *record = json_object_new_object();
        json_object_object_add(record, "event", json_object_new_string("action_end"));
        json_object_object_add(record, "id", json_object_new_string(action_id));
        json_object_object_add(record, "after", json_object_new_string(after));
        json_object_object_add(record, "status", json_object_new_int(status));
        json_object_object_add(record, "touched", json_object_new_int64((int64_t)n));
        sb_journal(s, "journal.jsonl", record);
        if (touched_out) *touched_out = json_object_get(touched);
    }
    free(changes);
    tree_free(&before_tree);
    tree_free(&after_tree);
    json_object_put(action);
    return rc;
}

int sb_action_end(SbStore *store, const char *action_id, int status, json_object *detail,
                  json_object **touched, char *err, size_t err_size) {
    sb_lock(store);
    int rc = action_end_locked(store, action_id, status, detail, NULL, touched, err, err_size);
    sb_unlock(store);
    return rc;
}

/* ------------------------------------------------------------------ rollback */

int sb_rollback(SbStore *store, const char *id, const char *actor, json_object **report, char *err, size_t err_size) {
    int64_t t0 = sb_mono_ms();
    sb_lock(store);
    SbTree target = {0}, current = {0}, check = {0};
    json_object *meta = NULL, *failed = json_object_new_array();
    SbChange *changes = NULL;
    int rc = -1;
    char action_id[SB_ID_MAX] = "", safety[SB_ID_MAX] = "";
    if (checkpoint_load(store, id, &target, &meta, err, err_size) != 0) goto done;
    char summary[96];
    (void)snprintf(summary, sizeof(summary), "rollback to %s", id);
    if (action_begin_locked(store, "rollback", summary, actor, action_id, safety, err, err_size) != 0) goto done;
    if (checkpoint_load(store, safety, &current, NULL, err, err_size) != 0) goto done;
    size_t n = tree_diff(&current, &target, &changes);
    int rootfd = open(store->workspace, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (rootfd < 0) { sb_err(err, err_size, "cannot open the workspace: %s", strerror(errno)); goto done; }
    int plan = apply_plan(store, rootfd, changes, n, failed);
    close(rootfd);
    json_object *state = state_load(store);
    int scan = scan_root(store, store->workspace, &target, false, &check, NULL, NULL, err, err_size);
    bool identical = scan == 0 && trees_equal(&check, &target);
    if (identical) { state_set(state, "head", id); (void)state_save(store, state); }
    json_object_put(state);
    rc = action_end_locked(store, action_id, plan == 0 && identical ? 0 : 1, NULL, identical ? id : NULL, NULL, err, err_size);
    if (rc == 0 && (plan != 0 || !identical)) {
        sb_err(err, err_size, "rollback to %s incomplete: %zu path(s) failed", id, json_object_array_length(failed));
        rc = -1;
    }
    if (report) {
        *report = json_object_new_object();
        json_object_object_add(*report, "checkpoint", json_object_new_string(id));
        json_object_object_add(*report, "action", json_object_new_string(action_id));
        json_object_object_add(*report, "safety_checkpoint", json_object_new_string(safety));
        json_object_object_add(*report, "changes", paths_json(changes, n));
        json_object_object_add(*report, "failed", json_object_get(failed));
        json_object_object_add(*report, "identical", json_object_new_boolean(identical));
        json_object *context = NULL;
        if (meta && json_object_object_get_ex(meta, "context", &context))
            json_object_object_add(*report, "context", json_object_get(context));
        json_object_object_add(*report, "ms", json_object_new_int64(sb_mono_ms() - t0));
    }
done:
    free(changes);
    tree_free(&target); tree_free(&current); tree_free(&check);
    if (meta) json_object_put(meta);
    json_object_put(failed);
    sb_unlock(store);
    return rc;
}

/* ------------------------------------------------------------------ single action revert */

static bool path_selected(const char *path, json_object *paths) {
    if (!paths) return true;
    size_t n = json_object_array_length(paths);
    for (size_t i = 0; i < n; ++i) {
        const char *p = json_object_get_string(json_object_array_get_idx(paths, i));
        if (!p) continue;
        size_t len = strlen(p);
        while (len && p[len - 1] == '/') --len;
        if (len == 0 || (strncmp(path, p, len) == 0 && (path[len] == '\0' || path[len] == '/'))) return true;
    }
    return false;
}

int sb_action_revert(SbStore *store, const char *action_id, bool force, const char *actor,
                     json_object **report, char *err, size_t err_size) {
    sb_lock(store);
    json_object *action = action_load(store, action_id, err, err_size);
    SbTree before = {0}, after = {0}, current = {0};
    SbChange *plan = NULL;
    json_object *conflicts = json_object_new_array(), *reverted = json_object_new_array(), *failed = json_object_new_array();
    int rc = -1;
    char rev_id[SB_ID_MAX] = "", safety[SB_ID_MAX] = "";
    if (!action) goto done;
    const char *status = jstr(action, "status");
    if (!status || !strcmp(status, "running") || !jstr(action, "after")) { sb_err(err, err_size, "action %s has not finished", action_id); goto done; }
    if (jstr(action, "reverted_by")) { sb_err(err, err_size, "action %s was already reverted by %s", action_id, jstr(action, "reverted_by")); goto done; }
    if (checkpoint_load(store, jstr(action, "before"), &before, NULL, err, err_size) != 0 ||
        checkpoint_load(store, jstr(action, "after"), &after, NULL, err, err_size) != 0) goto done;
    SbTree cache = {0};
    json_object *state = state_load(store);
    bool cached = jstr(state, "head") && checkpoint_load(store, jstr(state, "head"), &cache, NULL, NULL, 0) == 0;
    int scanned = scan_root(store, store->workspace, cached ? &cache : NULL, false, &current, NULL, NULL, err, err_size);
    tree_free(&cache);
    json_object_put(state);
    if (scanned != 0) goto done;
    json_object *touched = NULL;
    json_object_object_get_ex(action, "touched", &touched);
    size_t count = touched ? json_object_array_length(touched) : 0, n = 0;
    plan = calloc(count + 1, sizeof(*plan));
    if (!plan) goto done;
    for (size_t i = 0; i < count; ++i) {
        const char *path = jstr(json_object_array_get_idx(touched, i), "path");
        if (!path) continue;
        const SbEntry *b = tree_find(&before, path), *a = tree_find(&after, path), *c = tree_find(&current, path);
        if (!entry_same(a, c)) {
            json_object *conflict = json_object_new_object();
            json_object_object_add(conflict, "path", json_object_new_string(path));
            json_object_object_add(conflict, "reason", json_object_new_string("changed after the action"));
            json_object_array_add(conflicts, conflict);
            if (!force) continue;
        }
        if (entry_same(b, c)) continue;
        if (!b && c && c->type == 'd') {   /* a directory the action created must hold nothing newer */
            size_t len = strlen(path);
            for (size_t k = 0; k < current.n; ++k) {
                const char *p = current.v[k].path;
                if (strncmp(p, path, len) || p[len] != '/' || tree_find(&after, p)) continue;
                json_object *conflict = json_object_new_object();
                json_object_object_add(conflict, "path", json_object_new_string(p));
                json_object_object_add(conflict, "reason", json_object_new_string("created later inside a directory the action created"));
                json_object_array_add(conflicts, conflict);
                break;
            }
        }
        plan[n++] = (SbChange){c, b, path, b ? (c ? "restore" : "recreate") : "remove"};
    }
    if (json_object_array_length(conflicts) && !force) {
        sb_err(err, err_size, "action %s cannot be reverted: %zu conflicting path(s)", action_id, json_object_array_length(conflicts));
        goto report;
    }
    char summary[96];
    (void)snprintf(summary, sizeof(summary), "revert %s", action_id);
    if (action_begin_locked(store, "revert", summary, actor, rev_id, safety, err, err_size) != 0) goto report;
    int rootfd = open(store->workspace, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    int applied = rootfd >= 0 ? apply_plan(store, rootfd, plan, n, failed) : -1;
    if (rootfd >= 0) close(rootfd);
    for (size_t i = 0; i < n; ++i) json_object_array_add(reverted, json_object_new_string(plan[i].path));
    rc = action_end_locked(store, rev_id, applied == 0 ? 0 : 1, NULL, NULL, NULL, err, err_size);
    if (rc == 0) {
        json_object_object_add(action, "reverted_by", json_object_new_string(rev_id));
        (void)action_save(store, action);
        if (applied != 0) { sb_err(err, err_size, "revert of %s incomplete", action_id); rc = -1; }
    }
report:
    if (report) {
        *report = json_object_new_object();
        json_object_object_add(*report, "action", json_object_new_string(action_id));
        json_object_object_add(*report, "revert_action", json_object_new_string(rev_id));
        json_object_object_add(*report, "safety_checkpoint", json_object_new_string(safety));
        json_object_object_add(*report, "reverted", json_object_get(reverted));
        json_object_object_add(*report, "conflicts", json_object_get(conflicts));
        json_object_object_add(*report, "failed", json_object_get(failed));
    }
done:
    free(plan);
    tree_free(&before); tree_free(&after); tree_free(&current);
    if (action) json_object_put(action);
    json_object_put(conflicts); json_object_put(reverted); json_object_put(failed);
    sb_unlock(store);
    return rc;
}

/* ------------------------------------------------------------------ import / review / apply / reject */

static int copy_tree(int src_dir, int dst_dir, int64_t *files, bool clone) {
    int fd2 = dup(src_dir);
    DIR *d = fd2 >= 0 ? fdopendir(fd2) : NULL;
    if (!d) { if (fd2 >= 0) close(fd2); return -1; }
    struct dirent *de;
    int rc = 0;
    while (rc == 0 && (de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        struct stat st;
        if (fstatat(src_dir, de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            if (mkdirat(dst_dir, de->d_name, 0700) != 0 && errno != EEXIST) { rc = -1; break; }
            int s2 = openat(src_dir, de->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            int d2 = openat(dst_dir, de->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (s2 >= 0 && d2 >= 0) rc = copy_tree(s2, d2, files, clone);
            else rc = -1;
            if (s2 >= 0) close(s2);
            if (d2 >= 0) { if (rc == 0) (void)fchmod(d2, st.st_mode & 07777); close(d2); }
        } else if (S_ISLNK(st.st_mode)) {
            char target[PATH_MAX];
            ssize_t n = readlinkat(src_dir, de->d_name, target, sizeof(target) - 1);
            if (n < 0) { rc = -1; break; }
            target[n] = '\0';
            if (symlinkat(target, dst_dir, de->d_name) != 0) rc = -1;
        } else if (S_ISREG(st.st_mode)) {
            int in = openat(src_dir, de->d_name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
            int out = in >= 0 ? openat(dst_dir, de->d_name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600) : -1;
            if (in < 0 || out < 0 || copy_fd(in, out, clone) != 0 || fchmod(out, st.st_mode & 07777) != 0) rc = -1;
            if (in >= 0) close(in);
            if (out >= 0) close(out);
            if (rc == 0) (*files)++;
        }
    }
    closedir(d);
    return rc;
}

int sb_import(SbStore *store, const char *source, const char *actor, json_object **report, char *err, size_t err_size) {
    char real[PATH_MAX];
    if (!source || !realpath(source, real)) { sb_err(err, err_size, "cannot resolve the source: %s", strerror(errno)); return -1; }
    if (path_within(real, store->workspace) || path_within(store->workspace, real) || path_within(store->state, real)) {
        sb_err(err, err_size, "the source must not contain or be inside the sandbox");
        return -1;
    }
    sb_lock(store);
    int rc = -1;
    int64_t files = 0;
    int ws = open(store->workspace, O_RDONLY | O_DIRECTORY | O_CLOEXEC), src = open(real, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (ws < 0 || src < 0) { sb_err(err, err_size, "cannot open the source or the workspace: %s", strerror(errno)); goto done; }
    DIR *probe = fdopendir(dup(ws));
    bool empty = true;
    for (struct dirent *de; probe && (de = readdir(probe));)
        if (strcmp(de->d_name, ".") && strcmp(de->d_name, "..")) { empty = false; break; }
    if (probe) closedir(probe);
    if (!empty) { sb_err(err, err_size, "the workspace is not empty"); goto done; }
    struct stat st;
    bool clone = fstat(src, &st) == 0 && store->reflink;
    if (copy_tree(src, ws, &files, clone) != 0) { sb_err(err, err_size, "copy failed: %s", strerror(errno)); goto done; }
    char id[SB_ID_MAX];
    json_object *info = NULL;
    if (checkpoint_locked(store, "base", actor, false, true, id, NULL, &info, err, err_size) != 0) goto done;
    json_object *state = state_load(store);
    const char *old_base = jstr(state, "base");
    if (old_base) checkpoint_set_pinned(store, old_base, false);
    state_set(state, "base", id);
    state_set(state, "source", real);
    rc = state_save(store, state);
    json_object_put(state);
    json_object *record = json_object_new_object();
    json_object_object_add(record, "event", json_object_new_string("import"));
    json_object_object_add(record, "source", json_object_new_string(real));
    json_object_object_add(record, "base", json_object_new_string(id));
    json_object_object_add(record, "actor", json_object_new_string(actor ? actor : ""));
    sb_journal(store, "journal.jsonl", record);
    if (report) {
        *report = json_object_new_object();
        json_object_object_add(*report, "source", json_object_new_string(real));
        json_object_object_add(*report, "base", json_object_new_string(id));
        json_object_object_add(*report, "files", json_object_new_int64(files));
        json_object_object_add(*report, "checkpoint", json_object_get(info));
    }
    json_object_put(info);
done:
    if (ws >= 0) close(ws);
    if (src >= 0) close(src);
    sb_unlock(store);
    return rc;
}

json_object *sb_review(SbStore *store, char *err, size_t err_size) {
    sb_lock(store);
    json_object *state = state_load(store);
    json_object *result = NULL;
    const char *base = jstr(state, "base");
    if (!base) sb_err(err, err_size, "nothing was imported: no base to review against");
    else {
        result = sb_diff(store, base, NULL, true, err, err_size);
        if (result) json_object_object_add(result, "source", json_object_new_string(jstr(state, "source") ? jstr(state, "source") : ""));
    }
    json_object_put(state);
    sb_unlock(store);
    return result;
}

/* Changes base -> now, restricted to `paths`. Takes a checkpoint of now (objects for the contents). */
static int pending_changes(SbStore *store, json_object *paths, const char *actor, SbTree *base, SbTree *now,
                           SbChange **selected, size_t *count, char now_id[SB_ID_MAX], json_object **state_out,
                           char *err, size_t err_size) {
    json_object *state = state_load(store);
    const char *base_id = jstr(state, "base");
    if (!base_id) { sb_err(err, err_size, "nothing was imported: no base"); json_object_put(state); return -1; }
    if (checkpoint_load(store, base_id, base, NULL, err, err_size) != 0 ||
        checkpoint_locked(store, "review", actor, true, false, now_id, now, NULL, err, err_size) != 0) {
        json_object_put(state);
        return -1;
    }
    SbChange *all = NULL;
    size_t n = tree_diff(base, now, &all), k = 0;
    for (size_t i = 0; i < n; ++i) if (path_selected(all[i].path, paths)) all[k++] = all[i];
    *selected = all;
    *count = k;
    *state_out = state;
    return 0;
}

int sb_apply(SbStore *store, json_object *paths, bool force, const char *actor, json_object **report,
             char *err, size_t err_size) {
    sb_lock(store);
    SbTree base = {0}, now = {0}, next = {0};
    SbChange *changes = NULL, *plan = NULL;
    size_t n = 0, planned = 0;
    json_object *state = NULL, *conflicts = json_object_new_array(), *failed = json_object_new_array();
    SbEntry *host = NULL;
    int rc = -1, hostfd = -1;
    char now_id[SB_ID_MAX] = "", new_base[SB_ID_MAX] = "";
    if (pending_changes(store, paths, actor, &base, &now, &changes, &n, now_id, &state, err, err_size) != 0) goto done;
    const char *source = jstr(state, "source");
    hostfd = source ? open(source, O_RDONLY | O_DIRECTORY | O_CLOEXEC) : -1;
    if (hostfd < 0) { sb_err(err, err_size, "cannot open the source %s: %s", source ? source : "(none)", strerror(errno)); goto done; }
    host = calloc(n + 1, sizeof(*host));
    plan = calloc(n + 1, sizeof(*plan));
    if (!host || !plan) goto done;
    for (size_t i = 0; i < n; ++i) {
        bool exists = false;
        if (stat_one(hostfd, changes[i].path, &host[i], &exists) != 0) exists = false;
        const SbEntry *h = exists ? &host[i] : NULL;
        bool unchanged = entry_same(h, changes[i].a) || (h && changes[i].a && h->type == 'd' && changes[i].a->type == 'd');
        if (!unchanged) {
            json_object *conflict = json_object_new_object();
            json_object_object_add(conflict, "path", json_object_new_string(changes[i].path));
            json_object_object_add(conflict, "reason", json_object_new_string("changed on the host since the base"));
            json_object_array_add(conflicts, conflict);
            if (!force) continue;
        }
        plan[planned++] = (SbChange){h, changes[i].b, changes[i].path, changes[i].change};
    }
    if (json_object_array_length(conflicts) && !force) {
        sb_err(err, err_size, "%zu path(s) changed on the host since the base; nothing applied", json_object_array_length(conflicts));
        goto report;
    }
    if (apply_plan(store, hostfd, plan, planned, failed) != 0) sb_err(err, err_size, "some paths could not be written to the host");
    /* the new base: the old one with the applied paths taken from now */
    for (size_t i = 0; i < base.n; ++i) {
        bool replaced = false;
        for (size_t k = 0; k < planned && !replaced; ++k) replaced = !strcmp(plan[k].path, base.v[i].path);
        if (replaced) continue;
        SbEntry *e = tree_add(&next);
        if (!e || entry_copy(e, &base.v[i]) != 0) goto report;
    }
    for (size_t k = 0; k < planned; ++k) {
        if (!plan[k].b) continue;
        SbEntry *e = tree_add(&next);
        if (!e || entry_copy(e, plan[k].b) != 0) goto report;
    }
    tree_sort(&next);
    next.scanned_ns = base.scanned_ns;
    json_object *fresh = state_load(store);
    const char *head = jstr(fresh, "head");
    char head_copy[SB_ID_MAX];
    (void)snprintf(head_copy, sizeof(head_copy), "%s", head ? head : "");
    if (checkpoint_write(store, fresh, &next, "base (applied)", actor, true, new_base, err, err_size) == 0) {
        checkpoint_set_pinned(store, jstr(state, "base"), false);
        state_set(fresh, "base", new_base);
        state_set(fresh, "head", head_copy[0] ? head_copy : NULL);
        (void)state_save(store, fresh);
        rc = json_object_array_length(failed) ? -1 : 0;
    }
    json_object_put(fresh);
    json_object *record = json_object_new_object();
    json_object_object_add(record, "event", json_object_new_string("apply"));
    json_object_object_add(record, "source", json_object_new_string(source));
    json_object_object_add(record, "paths", json_object_new_int64((int64_t)planned));
    json_object_object_add(record, "base", json_object_new_string(new_base));
    json_object_object_add(record, "actor", json_object_new_string(actor ? actor : ""));
    sb_journal(store, "journal.jsonl", record);
report:
    if (report) {
        *report = json_object_new_object();
        json_object_object_add(*report, "applied", paths_json(plan ? plan : changes, plan ? planned : 0));
        json_object_object_add(*report, "conflicts", json_object_get(conflicts));
        json_object_object_add(*report, "failed", json_object_get(failed));
        json_object_object_add(*report, "base", json_object_new_string(new_base));
        json_object_object_add(*report, "checkpoint", json_object_new_string(now_id));
    }
done:
    if (host) for (size_t i = 0; i < n; ++i) { free(host[i].path); free(host[i].target); }
    free(host);
    free(plan);
    free(changes);
    if (hostfd >= 0) close(hostfd);
    tree_free(&base); tree_free(&now); tree_free(&next);
    if (state) json_object_put(state);
    json_object_put(conflicts); json_object_put(failed);
    sb_unlock(store);
    return rc;
}

int sb_reject(SbStore *store, json_object *paths, const char *actor, json_object **report, char *err, size_t err_size) {
    sb_lock(store);
    SbTree base = {0}, now = {0};
    SbChange *changes = NULL;
    size_t n = 0;
    json_object *state = NULL, *failed = json_object_new_array();
    int rc = -1;
    char now_id[SB_ID_MAX] = "", action_id[SB_ID_MAX] = "", before[SB_ID_MAX] = "";
    if (pending_changes(store, paths, actor, &base, &now, &changes, &n, now_id, &state, err, err_size) != 0) goto done;
    if (action_begin_locked(store, "reject", "reject changes", actor, action_id, before, err, err_size) != 0) goto done;
    for (size_t i = 0; i < n; ++i) {   /* restore: from now (a) to base (b) */
        const SbEntry *t = changes[i].a;
        changes[i].a = changes[i].b;
        changes[i].b = t;
    }
    int rootfd = open(store->workspace, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    int applied = rootfd >= 0 ? apply_plan(store, rootfd, changes, n, failed) : -1;
    if (rootfd >= 0) close(rootfd);
    rc = action_end_locked(store, action_id, applied == 0 ? 0 : 1, NULL, NULL, NULL, err, err_size);
    if (rc == 0 && applied != 0) { sb_err(err, err_size, "some paths could not be restored"); rc = -1; }
    if (report) {
        *report = json_object_new_object();
        json_object_object_add(*report, "rejected", paths_json(changes, n));
        json_object_object_add(*report, "failed", json_object_get(failed));
        json_object_object_add(*report, "action", json_object_new_string(action_id));
        json_object_object_add(*report, "safety_checkpoint", json_object_new_string(before));
    }
done:
    free(changes);
    tree_free(&base); tree_free(&now);
    if (state) json_object_put(state);
    json_object_put(failed);
    sb_unlock(store);
    return rc;
}

/* ------------------------------------------------------------------ listing, gc, disk */

static int cmp_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

/* Sorted ids (cp-... or act-...) found in dir with the extension. */
static char **list_ids(const char *dir, const char *prefix, const char *ext, size_t *count) {
    *count = 0;
    DIR *d = opendir(dir);
    if (!d) return NULL;
    size_t cap = 16, n = 0;
    char **ids = malloc(cap * sizeof(*ids));
    struct dirent *de;
    while (ids && (de = readdir(d))) {
        size_t len = strlen(de->d_name), elen = strlen(ext);
        if (len <= elen || strcmp(de->d_name + len - elen, ext) != 0) continue;
        char id[SB_ID_MAX];
        if (len - elen >= sizeof(id)) continue;
        memcpy(id, de->d_name, len - elen);
        id[len - elen] = '\0';
        if (!id_valid(id, prefix)) continue;
        if (n == cap) { cap *= 2; char **g = realloc(ids, cap * sizeof(*g)); if (!g) break; ids = g; }
        ids[n++] = strdup(id);
    }
    closedir(d);
    if (ids && n > 1) qsort(ids, n, sizeof(*ids), cmp_str);
    *count = n;
    return ids;
}

static void free_ids(char **ids, size_t n) {
    for (size_t i = 0; i < n; ++i) free(ids[i]);
    free(ids);
}

static int64_t du_dir(int dirfd) {
    int fd2 = dup(dirfd);
    DIR *d = fd2 >= 0 ? fdopendir(fd2) : NULL;
    if (!d) { if (fd2 >= 0) close(fd2); return 0; }
    int64_t total = 0;
    struct dirent *de;
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        struct stat st;
        if (fstatat(dirfd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) continue;
        total += (int64_t)st.st_blocks * 512;
        if (S_ISDIR(st.st_mode)) {
            int sub = openat(dirfd, de->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (sub >= 0) { total += du_dir(sub); close(sub); }
        }
    }
    closedir(d);
    return total;
}

int64_t sb_disk_usage(SbStore *store) {
    int fd = open(store->state, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return 0;
    int64_t total = du_dir(fd);
    close(fd);
    return total;
}

json_object *sb_list(SbStore *store) {
    sb_lock(store);
    json_object *state = state_load(store), *out = json_object_new_object();
    json_object_object_add(out, "backend", json_object_new_string(sb_backend(store)));
    json_object_object_add(out, "workspace", json_object_new_string(store->workspace));
    const char *keys[] = {"head", "base", "source"};
    for (size_t i = 0; i < 3; ++i)
        json_object_object_add(out, keys[i], jstr(state, keys[i]) ? json_object_new_string(jstr(state, keys[i])) : NULL);
    char dir[PATH_MAX + 16];
    size_t n = 0;
    (void)snprintf(dir, sizeof(dir), "%s/checkpoints", store->state);
    char **ids = list_ids(dir, "cp-", ".meta", &n);
    json_object *cps = json_object_new_array();
    for (size_t i = n > SB_LIST_LIMIT ? n - SB_LIST_LIMIT : 0; i < n; ++i) {
        char path[PATH_MAX + 64];
        checkpoint_path(store, ids[i], "meta", path, sizeof(path));
        json_object *meta = json_object_from_file(path);
        if (meta) { json_object_object_del(meta, "scanned_ns"); json_object_array_add(cps, meta); }
    }
    free_ids(ids, n);
    json_object_object_add(out, "checkpoints", cps);
    (void)snprintf(dir, sizeof(dir), "%s/actions", store->state);
    ids = list_ids(dir, "act-", ".json", &n);
    json_object *acts = json_object_new_array();
    for (size_t i = n > SB_LIST_LIMIT ? n - SB_LIST_LIMIT : 0; i < n; ++i) {
        json_object *a = action_load(store, ids[i], NULL, 0);
        if (a) json_object_array_add(acts, a);
    }
    free_ids(ids, n);
    json_object_object_add(out, "actions", acts);
    json_object *disk = json_object_new_object();
    json_object_object_add(disk, "state_bytes", json_object_new_int64(sb_disk_usage(store)));
    json_object_object_add(out, "disk", disk);
    json_object_put(state);
    sb_unlock(store);
    return out;
}

static int collect_shas(SbStore *s, const char *id, char ***shas, size_t *n, size_t *cap) {
    SbTree t = {0};
    if (checkpoint_load(s, id, &t, NULL, NULL, 0) != 0) return -1;
    for (size_t i = 0; i < t.n; ++i) {
        if (t.v[i].type != 'f') continue;
        if (*n == *cap) { *cap = *cap ? *cap * 2 : 256; char **g = realloc(*shas, *cap * sizeof(*g)); if (!g) { tree_free(&t); return -1; } *shas = g; }
        (*shas)[(*n)++] = strdup(t.v[i].sha);
    }
    tree_free(&t);
    return 0;
}

static json_object *gc_locked(SbStore *s, bool force) {
    char dir[PATH_MAX + 16];
    size_t n = 0;
    (void)snprintf(dir, sizeof(dir), "%s/checkpoints", s->state);
    char **ids = list_ids(dir, "cp-", ".json", &n);
    int64_t removed = 0, objects_removed = 0, freed = 0;
    /* batch: a sweep reads every manifest, so let a few extra checkpoints accumulate */
    if (!force && (s->retention == 0 || n <= (size_t)s->retention + 8)) { free_ids(ids, n); return NULL; }
    json_object *state = state_load(s);
    const char *head = jstr(state, "head"), *base = jstr(state, "base");
    size_t keep_from = s->retention && n > (size_t)s->retention ? n - (size_t)s->retention : 0;
    char **shas = NULL;
    size_t nshas = 0, cap = 0;
    for (size_t i = 0; i < n; ++i) {
        char path[PATH_MAX + 64];
        checkpoint_path(s, ids[i], "meta", path, sizeof(path));
        json_object *meta = json_object_from_file(path);
        json_object *pinned = NULL;
        bool is_pinned = meta && json_object_object_get_ex(meta, "pinned", &pinned) && json_object_get_boolean(pinned);
        if (meta) json_object_put(meta);
        bool keep = i >= keep_from || is_pinned || (head && !strcmp(head, ids[i])) || (base && !strcmp(base, ids[i]));
        if (keep) { (void)collect_shas(s, ids[i], &shas, &nshas, &cap); continue; }
        (void)unlink(path);
        checkpoint_path(s, ids[i], "json", path, sizeof(path));
        (void)unlink(path);
        removed++;
    }
    if (nshas > 1) qsort(shas, nshas, sizeof(*shas), cmp_str);
    char objects[PATH_MAX + 16];
    (void)snprintf(objects, sizeof(objects), "%s/objects", s->state);
    DIR *od = opendir(objects);
    struct dirent *de;
    while (od && (de = readdir(od))) {
        if (strlen(de->d_name) != 2) continue;
        char sub[PATH_MAX + 32];
        (void)snprintf(sub, sizeof(sub), "%s/%.2s", objects, de->d_name);
        DIR *sd = opendir(sub);
        struct dirent *oe;
        while (sd && (oe = readdir(sd))) {
            if (strlen(oe->d_name) != 64) continue;
            char *key = oe->d_name;
            if (nshas && bsearch(&key, shas, nshas, sizeof(*shas), cmp_str)) continue;
            struct stat st;
            if (fstatat(dirfd(sd), oe->d_name, &st, 0) == 0) freed += (int64_t)st.st_blocks * 512;
            if (unlinkat(dirfd(sd), oe->d_name, 0) == 0) objects_removed++;
        }
        if (sd) closedir(sd);
    }
    if (od) closedir(od);
    for (size_t i = 0; i < nshas; ++i) free(shas[i]);
    free(shas);
    free_ids(ids, n);
    json_object_put(state);
    json_object *out = json_object_new_object();
    json_object_object_add(out, "checkpoints_removed", json_object_new_int64(removed));
    json_object_object_add(out, "objects_removed", json_object_new_int64(objects_removed));
    json_object_object_add(out, "bytes_freed", json_object_new_int64(freed));
    if (removed || objects_removed) {
        json_object *record = json_object_new_object();
        json_object_object_add(record, "event", json_object_new_string("gc"));
        json_object_object_add(record, "checkpoints_removed", json_object_new_int64(removed));
        json_object_object_add(record, "objects_removed", json_object_new_int64(objects_removed));
        sb_journal(s, "journal.jsonl", record);
    }
    return out;
}

json_object *sb_gc(SbStore *store) {
    sb_lock(store);
    json_object *out = gc_locked(store, true);
    sb_unlock(store);
    return out;
}
