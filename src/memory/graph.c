/* Local dependency graph: Markdown links, wiki links, C/C++ quoted includes and
   relative JS/TS/Python imports between indexed files (table file_edges). */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#define _POSIX_C_SOURCE 200809L
#include "asgend_memory.h"
#include "internal.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <json-c/json.h>
#include <sqlite3.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <unistd.h>

#define GRAPH_MAX_CONTENT (4U * 1024U * 1024U)
#define GRAPH_MAX_REFERENCE 1024U
#define GRAPH_SCHEMA_VERSION 5

typedef struct {
    sqlite3 *db;
    sqlite3_stmt *path_lookup;
    sqlite3_stmt *edge_insert;
    int64_t source_id;
    const char *source_path;
    const char *source_hash;
    uint64_t edges_added;
    uint64_t references_seen;
} GraphContext;

/* External URLs, anchors and protocol-relative links never become edges. */
static bool is_external_reference(const char *s) {
    static const char *const schemes[] = {"http:", "https:", "mailto:", "data:", "tel:", "javascript:"};
    for (size_t i = 0; i < sizeof(schemes) / sizeof(schemes[0]); ++i)
        if (strncasecmp(s, schemes[i], strlen(schemes[i])) == 0) return true;
    return s[0] == '#' || (s[0] == '/' && s[1] == '/');
}

/* Append path segments of `path` to out (capacity cap), resolving "." and "..".
   Returns false when ".." would escape the project root or the result overflows. */
static bool append_segments(char *out, size_t *out_len, size_t cap, const char *path) {
    const char *p = path;
    while (*p) {
        size_t n = strcspn(p, "/");
        if (n == 2 && p[0] == '.' && p[1] == '.') {
            if (*out_len == 0) return false;
            while (*out_len && out[*out_len - 1] != '/') --*out_len;
            if (*out_len) --*out_len;
        } else if (n && !(n == 1 && p[0] == '.')) {
            if (*out_len + n + 2 > cap) return false;
            if (*out_len) out[(*out_len)++] = '/';
            memcpy(out + *out_len, p, n);
            *out_len += n;
        }
        out[*out_len] = '\0';
        p += n;
        if (*p == '/') ++p;
    }
    return true;
}

/* Resolve a reference relative to the source file (or the root for wiki links)
   into a normalized project-relative path. Returns NULL when not a local file. */
static char *normalize_reference(const char *source_path, const char *reference, bool root_relative) {
    char ref[GRAPH_MAX_REFERENCE + 1];
    while (isspace((unsigned char)*reference)) ++reference;
    size_t len = strcspn(reference, "?#");
    if (!len || len > GRAPH_MAX_REFERENCE) return NULL;
    memcpy(ref, reference, len);
    ref[len] = '\0';
    while (len && (isspace((unsigned char)ref[len - 1]) || strchr(">\"'", ref[len - 1]))) ref[--len] = '\0';
    if (!len || is_external_reference(ref)) return NULL;
    for (char *c = ref; *c; ++c) if (*c == '\\') *c = '/';
    if (ref[0] == '/' && !root_relative) return NULL;

    char out[GRAPH_MAX_REFERENCE * 2U + 4U] = "";
    size_t out_len = 0;
    if (!root_relative && ref[0] != '/') {
        const char *slash = strrchr(source_path, '/');
        if (slash) {
            size_t dir_len = (size_t)(slash - source_path);
            if (dir_len >= sizeof(out)) return NULL;
            memcpy(out, source_path, dir_len);
            out[out_len = dir_len] = '\0';
        }
    }
    if (!append_segments(out, &out_len, sizeof(out), ref[0] == '/' ? ref + 1 : ref) || !out_len) return NULL;
    return strdup(out);
}

/* Find an indexed file for path, trying common extensions for extension-less references. */
static bool lookup_target(GraphContext *ctx, const char *path, int64_t *target_id) {
    static const char *const suffixes[] = {
        "", ".md", ".txt", ".rst", ".c", ".h", ".cc", ".cpp", ".hpp", ".py", ".js", ".ts", ".tsx",
        ".jsx", ".go", ".rs", ".json", ".yaml", ".yml", "/index.md", "/README.md"};
    const char *base = strrchr(path, '/');
    bool has_extension = strchr(base ? base + 1 : path, '.') != NULL;
    size_t tries = has_extension ? 1U : sizeof(suffixes) / sizeof(suffixes[0]);
    for (size_t i = 0; i < tries; ++i) {
        char candidate[GRAPH_MAX_REFERENCE * 2U + 32U];
        int n = snprintf(candidate, sizeof(candidate), "%s%s", path, suffixes[i]);
        if (n < 0 || (size_t)n >= sizeof(candidate)) continue;
        sqlite3_reset(ctx->path_lookup);
        sqlite3_bind_text(ctx->path_lookup, 1, candidate, -1, SQLITE_TRANSIENT);
        bool found = sqlite3_step(ctx->path_lookup) == SQLITE_ROW;
        if (found) *target_id = sqlite3_column_int64(ctx->path_lookup, 0);
        sqlite3_reset(ctx->path_lookup);
        if (found) return true;
    }
    return false;
}

/* Record an edge for reference[0..length). Returns -1 only on a database error. */
static int add_reference(GraphContext *ctx, const char *reference, size_t length, const char *edge_type, bool root_relative) {
    if (!length || length > GRAPH_MAX_REFERENCE) return 0;
    char text[GRAPH_MAX_REFERENCE + 1];
    memcpy(text, reference, length);
    text[length] = '\0';
    ++ctx->references_seen;
    char *normalized = normalize_reference(ctx->source_path, text, root_relative);
    int64_t target_id = 0;
    bool found = normalized && lookup_target(ctx, normalized, &target_id);
    free(normalized);
    if (!found || target_id == ctx->source_id) return 0;
    sqlite3_reset(ctx->edge_insert);
    sqlite3_bind_int64(ctx->edge_insert, 1, ctx->source_id);
    sqlite3_bind_int64(ctx->edge_insert, 2, target_id);
    sqlite3_bind_text(ctx->edge_insert, 3, edge_type, -1, SQLITE_STATIC);
    sqlite3_bind_text(ctx->edge_insert, 4, text, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(ctx->edge_insert, 5, ctx->source_hash, -1, SQLITE_TRANSIENT);
    if (sqlite3_step(ctx->edge_insert) != SQLITE_DONE) return -1;
    if (sqlite3_changes(ctx->db) > 0) ++ctx->edges_added;
    return 0;
}

/* [text](target), [text](<target with spaces>) and [[Wiki Page|label]]. */
static int scan_markdown(GraphContext *ctx, const char *text) {
    for (const char *p = text; (p = strstr(p, "](")) != NULL;) {
        p += 2;
        while (isspace((unsigned char)*p)) ++p;
        bool angle = *p == '<';
        if (angle) ++p;
        const char *start = p;
        while (*p && (angle ? *p != '>' : *p != ')' && !isspace((unsigned char)*p))) ++p;
        if (add_reference(ctx, start, (size_t)(p - start), "markdown_link", false) != 0) return -1;
    }
    for (const char *p = text; (p = strstr(p, "[[")) != NULL;) {
        p += 2;
        size_t n = strcspn(p, "]|#");
        if (add_reference(ctx, p, n, "wiki_link", true) != 0) return -1;
        p += n;
    }
    return 0;
}

static const char *skip_space(const char *p, const char *end) {
    while (p < end && isspace((unsigned char)*p)) ++p;
    return p;
}

/* #include "x.h" and relative ("./", "../") quoted imports/requires. */
static int scan_source_imports(GraphContext *ctx, const char *text) {
    for (const char *line = text; *line;) {
        const char *end = line + strcspn(line, "\n");
        const char *p = skip_space(line, end);
        size_t width = (size_t)(end - p);
        if (width >= 8 && strncmp(p, "#include", 8) == 0) {
            const char *q = skip_space(p + 8, end);
            if (q < end && *q == '"') {
                const char *start = q + 1;
                const char *close = memchr(start, '"', (size_t)(end - start));
                if (add_reference(ctx, start, (size_t)((close ? close : end) - start), "source_include", false) != 0) return -1;
            }
        }
        bool import_line = (width >= 7 && strncmp(p, "import ", 7) == 0) || (width >= 5 && strncmp(p, "from ", 5) == 0) ||
                           (width >= 8 && memmem(p, width, "require(", 8));
        for (const char *q = p; import_line && q < end; ++q) {
            if (*q != '\'' && *q != '"' && *q != '`') continue;
            const char *start = q + 1;
            if (start >= end || start[0] != '.' || (start + 1 < end && start[1] != '.' && start[1] != '/')) continue;
            const char *close = memchr(start, *q, (size_t)(end - start));
            if (!close) close = end;
            if (add_reference(ctx, start, (size_t)(close - start), "source_import", false) != 0) return -1;
            q = close;
        }
        line = *end ? end + 1 : end;
    }
    return 0;
}

static int open_graph_lock(const char *index_file, char *error, size_t error_size) {
    char *lock_path = NULL;
    if (asprintf(&lock_path, "%s.graph.lock", index_file) < 0) {
        asgend_memory_internal_set_error(error, error_size, "out of memory creating graph lock");
        return -1;
    }
    int fd = open(lock_path, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    free(lock_path);
    if (fd < 0) {
        asgend_memory_internal_set_error(error, error_size, "cannot open graph lock: %s", strerror(errno));
        return -1;
    }
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        close(fd);
        asgend_memory_internal_set_error(error, error_size, "another graph build is active for this project");
        return -1;
    }
    return fd;
}

/* Rebuild every edge inside one transaction. */
static int rebuild_edges(sqlite3 *db, GraphContext *ctx, char *error, size_t error_size) {
    static const char lookup_sql[] =
        "SELECT file_id FROM files WHERE relative_path=?1 AND deleted_at IS NULL ORDER BY file_id DESC LIMIT 1";
    static const char insert_sql[] =
        "INSERT OR IGNORE INTO file_edges(source_file_id,target_file_id,edge_type,reference_text,source_sha256) VALUES(?1,?2,?3,?4,?5)";
    static const char files_sql[] =
        "SELECT f.file_id,f.relative_path,f.sha256,c.content_text FROM files f "
        "JOIN file_contents c ON c.file_id=f.file_id AND c.source_sha256=f.sha256 "
        "WHERE f.deleted_at IS NULL AND f.sha256 IS NOT NULL "
        "AND c.extract_status IN ('extracted','truncated','parsed_partial') AND c.content_text IS NOT NULL";
    if (asgend_memory_internal_exec_sql(db, "BEGIN IMMEDIATE; DELETE FROM file_edges;", error, error_size) != 0) return -1;

    int rc = -1;
    char *text = NULL;
    sqlite3_stmt *files = NULL;
    if (sqlite3_prepare_v2(db, lookup_sql, -1, &ctx->path_lookup, NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(db, insert_sql, -1, &ctx->edge_insert, NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(db, files_sql, -1, &files, NULL) != SQLITE_OK) {
        asgend_memory_internal_set_error(error, error_size, "prepare dependency graph: %s", sqlite3_errmsg(db));
        goto done;
    }
    int step;
    while ((step = sqlite3_step(files)) == SQLITE_ROW) {
        const char *path = (const char *)sqlite3_column_text(files, 1);
        const char *hash = (const char *)sqlite3_column_text(files, 2);
        const void *content = sqlite3_column_text(files, 3);
        int bytes = sqlite3_column_bytes(files, 3);
        if (!path || !hash || !content || bytes <= 0) continue;
        size_t length = (unsigned int)bytes > GRAPH_MAX_CONTENT ? GRAPH_MAX_CONTENT : (size_t)bytes;
        if (!(text = strndup(content, length))) {
            asgend_memory_internal_set_error(error, error_size, "out of memory processing graph source");
            goto done;
        }
        ctx->source_id = sqlite3_column_int64(files, 0);
        ctx->source_path = path;
        ctx->source_hash = hash;
        if (scan_markdown(ctx, text) != 0 || scan_source_imports(ctx, text) != 0) {
            asgend_memory_internal_set_error(error, error_size, "persist dependency graph edge: %s", sqlite3_errmsg(db));
            goto done;
        }
        free(text);
        text = NULL;
    }
    if (step != SQLITE_DONE) {
        asgend_memory_internal_set_error(error, error_size, "read graph source files: %s", sqlite3_errmsg(db));
        goto done;
    }
    rc = 0;
done:
    free(text);
    sqlite3_finalize(files);
    sqlite3_finalize(ctx->path_lookup);
    sqlite3_finalize(ctx->edge_insert);
    ctx->path_lookup = ctx->edge_insert = NULL;
    if (rc == 0 && asgend_memory_internal_exec_sql(db, "COMMIT;", error, error_size) != 0) rc = -1;
    if (rc != 0) (void)sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
    return rc;
}

static int write_graph_summary(sqlite3 *db, const GraphContext *ctx, FILE *out) {
    uint64_t nodes = 0, edges = 0;
    sqlite3_stmt *stat = NULL;
    if (sqlite3_prepare_v2(db, "SELECT (SELECT count(*) FROM files WHERE deleted_at IS NULL),(SELECT count(*) FROM file_edges)",
                           -1, &stat, NULL) == SQLITE_OK && sqlite3_step(stat) == SQLITE_ROW) {
        nodes = (uint64_t)sqlite3_column_int64(stat, 0);
        edges = (uint64_t)sqlite3_column_int64(stat, 1);
    }
    sqlite3_finalize(stat);
    json_object *summary = json_object_new_object();
    if (!summary) return -1;
    json_object_object_add(summary, "status", json_object_new_string("complete"));
    json_object_object_add(summary, "schema_version", json_object_new_int(GRAPH_SCHEMA_VERSION));
    json_object_object_add(summary, "nodes", json_object_new_uint64(nodes));
    json_object_object_add(summary, "edges", json_object_new_uint64(edges));
    json_object_object_add(summary, "references_seen", json_object_new_uint64(ctx->references_seen));
    json_object_object_add(summary, "edges_added", json_object_new_uint64(ctx->edges_added));
    const char *json = json_object_to_json_string_ext(summary, JSON_C_TO_STRING_PRETTY);
    int rc = json && fprintf(out, "%s\n", json) >= 0 ? 0 : -1;
    json_object_put(summary);
    return rc;
}

int asgend_memory_graph(const char *root, FILE *out, char *error, size_t error_size) {
    if (error && error_size) error[0] = '\0';
    if (!root || !out) {
        asgend_memory_internal_set_error(error, error_size, "root and output stream are required");
        return -1;
    }
    char *canonical = NULL, *index_file = NULL;
    sqlite3 *db = NULL;
    if (asgend_memory_internal_open_index(root, &canonical, &db, &index_file, error, error_size) != 0) return -1;
    free(canonical);
    int lock_fd = open_graph_lock(index_file, error, error_size);
    free(index_file);
    int rc = -1;
    GraphContext ctx = {.db = db};
    if (lock_fd >= 0 && rebuild_edges(db, &ctx, error, error_size) == 0) {
        rc = write_graph_summary(db, &ctx, out);
        if (rc != 0) asgend_memory_internal_set_error(error, error_size, "could not write graph summary");
    }
    if (lock_fd >= 0) close(lock_fd);
    sqlite3_close(db);
    return rc;
}
