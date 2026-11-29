#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#define _POSIX_C_SOURCE 200809L
#include "asgend_memory.h"
#include "internal.h"

#include <sqlite3.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <limits.h>

#define CHUNK_DEFAULT_TOKENS 400U
#define CHUNK_MAX_TOKENS 8192U

static const char *chunker_version(unsigned int tokens, char buffer[64]) {
    (void)snprintf(buffer, 64, "utf8-paragraph-v1-t%u", tokens);
    return buffer;
}

static char *column_dup(sqlite3_stmt *stmt, int column) {
    const unsigned char *value = sqlite3_column_text(stmt, column);
    return strdup(value ? (const char *)value : "");
}

static int build_line_offsets(const char *text, size_t length, size_t **offsets_out, size_t *count_out) {
    *offsets_out = NULL; *count_out = 0;
    size_t lines = 1;
    for (size_t i = 0; i < length; ++i) if (text[i] == '\n') ++lines;
    if (lines > SIZE_MAX / sizeof(size_t)) return -1;
    size_t *offsets = malloc(lines * sizeof(*offsets));
    if (!offsets) return -1;
    size_t index = 0;
    offsets[index++] = 0;
    for (size_t i = 0; i < length; ++i) if (text[i] == '\n' && i + 1U <= length) offsets[index++] = i + 1U;
    *offsets_out = offsets; *count_out = index;
    return 0;
}

static uint64_t line_at(const size_t *offsets, size_t count, size_t byte_offset) {
    size_t low = 0, high = count;
    while (low + 1U < high) {
        size_t mid = low + (high - low) / 2U;
        if (offsets[mid] <= byte_offset) low = mid;
        else high = mid;
    }
    return (uint64_t)low + 1U;
}

static size_t utf8_back_boundary(const char *text, size_t start, size_t pos) {
    while (pos > start && (((unsigned char)text[pos] & 0xc0U) == 0x80U)) --pos;
    return pos;
}

static size_t utf8_forward_boundary(const char *text, size_t length, size_t pos) {
    while (pos < length && (((unsigned char)text[pos] & 0xc0U) == 0x80U)) ++pos;
    return pos;
}

static int insert_chunk(sqlite3 *db, sqlite3_stmt *stmt, int64_t file_id,
                        const char *source_hash, unsigned int index,
                        uint64_t source_start, uint64_t source_line,
                        size_t start, size_t end, const size_t *line_offsets, size_t line_count,
                        const char *text, const char *path, const char *title,
                        const char *description, const char *metadata_text,
                        const char *version) {
    (void)db;
    sqlite3_reset(stmt); sqlite3_clear_bindings(stmt);
    sqlite3_bind_int64(stmt, 1, file_id);
    sqlite3_bind_text(stmt, 2, source_hash, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 3, (int)index);
    sqlite3_bind_int64(stmt, 4, (sqlite3_int64)(source_start + start));
    sqlite3_bind_int64(stmt, 5, (sqlite3_int64)(source_start + end));
    sqlite3_bind_int64(stmt, 6, (sqlite3_int64)(source_line + line_at(line_offsets, line_count, start) - 1U));
    sqlite3_bind_int64(stmt, 7, (sqlite3_int64)(source_line + line_at(line_offsets, line_count, end > start ? end - 1U : end) - 1U));
    sqlite3_bind_text(stmt, 8, text + start, (int)(end - start), SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 9, path, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 10, title, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 11, description, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 12, metadata_text, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 13, version, -1, SQLITE_TRANSIENT);
    return sqlite3_step(stmt) == SQLITE_DONE ? 0 : -1;
}

static int create_chunks_for_file(sqlite3 *db, int64_t file_id, const char *hash,
                                  const char *text, size_t text_length,
                                  uint64_t body_start_byte, uint64_t body_start_line,
                                  const char *path, const char *title, const char *description,
                                  const char *metadata_text, unsigned int max_tokens,
                                  const char *version, uint64_t *count_out,
                                  char *error, size_t error_size) {
    *count_out = 0;
    size_t *line_offsets = NULL, line_count = 0;
    if (build_line_offsets(text, text_length, &line_offsets, &line_count) != 0) {
        asgend_memory_internal_set_error(error, error_size, "out of memory preparing source line offsets");
        return -1;
    }
    const char *insert_sql =
        "INSERT INTO file_chunks(file_id,source_sha256,chunk_index,start_byte,end_byte,start_line,end_line,chunk_text,relative_path,title,description,metadata_text,chunker_version) "
        "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13)";
    sqlite3_stmt *insert = NULL;
    if (sqlite3_prepare_v2(db, insert_sql, -1, &insert, NULL) != SQLITE_OK) {
        free(line_offsets);
        return asgend_memory_internal_sqlite_error(db, error, error_size, "prepare source chunk insert");
    }
    /* 3 bytes/token is a conservative UTF-8 sizing approximation, not model tokenizer output. */
    size_t target_bytes = (size_t)max_tokens * 3U;
    if (target_bytes < 96U) target_bytes = 96U;
    size_t overlap = target_bytes / 8U;
    if (overlap > 512U) overlap = 512U;
    if (overlap < 24U) overlap = 24U;
    size_t start = 0;
    unsigned int chunk_index = 0;
    while (start < text_length) {
        size_t end = text_length - start > target_bytes ? start + target_bytes : text_length;
        if (end < text_length) {
            size_t lower = start + target_bytes / 2U;
            for (size_t p = end; p > lower; --p) {
                if (text[p - 1U] == '\n') { end = p; break; }
            }
        }
        end = utf8_back_boundary(text, start, end);
        if (end <= start) {
            end = start + target_bytes;
            if (end > text_length) end = text_length;
            end = utf8_forward_boundary(text, text_length, end);
            if (end <= start) { sqlite3_finalize(insert); free(line_offsets); asgend_memory_internal_set_error(error, error_size, "cannot find a valid UTF-8 chunk boundary"); return -1; }
        }
        if (insert_chunk(db, insert, file_id, hash, chunk_index, body_start_byte, body_start_line,
                         start, end, line_offsets, line_count, text, path, title, description,
                         metadata_text, version) != 0) {
            sqlite3_finalize(insert); free(line_offsets);
            return asgend_memory_internal_sqlite_error(db, error, error_size, "insert source chunk");
        }
        ++chunk_index;
        if (end >= text_length) break;
        size_t next_start = end > overlap ? end - overlap : end;
        next_start = utf8_forward_boundary(text, text_length, next_start);
        if (next_start <= start || next_start >= end) next_start = end;
        start = next_start;
    }
    sqlite3_finalize(insert);
    free(line_offsets);
    *count_out = chunk_index;
    return 0;
}

typedef struct {
    sqlite3_stmt *load;
    sqlite3_stmt *remove;
    sqlite3_stmt *save_state;
} ChunkStatements;

/* Columns of the chunk source row, copied because the statement is reset early. */
typedef struct {
    char *hash, *text, *path, *title, *description, *metadata_text;
    uint64_t start_byte, start_line;
    bool current;
} ChunkSource;

static void chunk_source_free(ChunkSource *source) {
    free(source->hash);
    free(source->text);
    free(source->path);
    free(source->title);
    free(source->description);
    free(source->metadata_text);
}

enum { CHUNK_FILE_MISSING = 1, CHUNK_FILE_CURRENT = 2, CHUNK_FILE_REBUILT = 3 };

/* Load the extracted text of one file; *source->current is true when its chunks
   already match the source hash and chunker version. Returns 0, 1 (no row) or -1. */
static int load_chunk_source(sqlite3 *db, sqlite3_stmt *load, int64_t file_id, const char *version,
                             ChunkSource *source, char *error, size_t error_size) {
    sqlite3_reset(load);
    sqlite3_bind_int64(load, 1, file_id);
    int rc = sqlite3_step(load);
    if (rc == SQLITE_DONE) return 1;
    if (rc != SQLITE_ROW) return asgend_memory_internal_sqlite_error(db, error, error_size, "read chunk source");
    *source = (ChunkSource){
        .hash = column_dup(load, 0), .text = column_dup(load, 1),
        .start_byte = (uint64_t)sqlite3_column_int64(load, 2), .start_line = (uint64_t)sqlite3_column_int64(load, 3),
        .path = column_dup(load, 4), .title = column_dup(load, 5), .description = column_dup(load, 6),
        .metadata_text = column_dup(load, 7),
    };
    const char *old_hash = (const char *)sqlite3_column_text(load, 8);
    const char *old_version = (const char *)sqlite3_column_text(load, 9);
    const char *old_status = (const char *)sqlite3_column_text(load, 10);
    source->current = old_hash && old_version && old_status && source->hash && strcmp(old_hash, source->hash) == 0 &&
                      strcmp(old_version, version) == 0 && (!strcmp(old_status, "complete") || !strcmp(old_status, "empty"));
    sqlite3_reset(load);
    if (!source->hash || !source->text || !source->path || !source->title || !source->description || !source->metadata_text) {
        chunk_source_free(source);
        asgend_memory_internal_set_error(error, error_size, "out of memory loading chunk input");
        return -1;
    }
    return 0;
}

/* Replace the chunks of one file inside its own transaction.
   Returns CHUNK_FILE_MISSING, CHUNK_FILE_CURRENT, CHUNK_FILE_REBUILT or -1. */
static int rechunk_file(sqlite3 *db, const ChunkStatements *st, int64_t file_id, unsigned int max_chunk_tokens,
                        const char *version, uint64_t *chunk_count, char *error, size_t error_size) {
    ChunkSource source = {0};
    int loaded = load_chunk_source(db, st->load, file_id, version, &source, error, error_size);
    if (loaded != 0) return loaded > 0 ? CHUNK_FILE_MISSING : -1;
    if (source.current) { chunk_source_free(&source); return CHUNK_FILE_CURRENT; }

    int rc = -1;
    if (asgend_memory_internal_exec_sql(db, "BEGIN IMMEDIATE", error, error_size) != 0) goto done;
    sqlite3_reset(st->remove);
    sqlite3_bind_int64(st->remove, 1, file_id);
    if (sqlite3_step(st->remove) != SQLITE_DONE) {
        asgend_memory_internal_sqlite_error(db, error, error_size, "remove stale chunks");
        goto rollback;
    }
    size_t text_len = strlen(source.text);
    if (text_len && create_chunks_for_file(db, file_id, source.hash, source.text, text_len, source.start_byte, source.start_line,
                                           source.path, source.title, source.description, source.metadata_text,
                                           max_chunk_tokens, version, chunk_count, error, error_size) != 0) goto rollback;
    sqlite3_reset(st->save_state);
    sqlite3_bind_int64(st->save_state, 1, file_id);
    sqlite3_bind_text(st->save_state, 2, source.hash, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st->save_state, 3, version, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st->save_state, 4, *chunk_count ? "complete" : "empty", -1, SQLITE_STATIC);
    sqlite3_bind_int64(st->save_state, 5, (sqlite3_int64)*chunk_count);
    if (sqlite3_step(st->save_state) != SQLITE_DONE || asgend_memory_internal_exec_sql(db, "COMMIT", error, error_size) != 0) {
        asgend_memory_internal_sqlite_error(db, error, error_size, "persist chunk state");
        goto rollback;
    }
    rc = CHUNK_FILE_REBUILT;
    goto done;
rollback:
    (void)sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
done:
    chunk_source_free(&source);
    return rc;
}

int asgend_memory_internal_sync_chunks(sqlite3 *db, unsigned int max_chunk_tokens,
                                       uint64_t *files_seen, uint64_t *files_chunked,
                                       uint64_t *chunks_created, uint64_t *skipped,
                                       char *error, size_t error_size) {
    if (!db) { asgend_memory_internal_set_error(error, error_size, "SQLite database is required"); return -1; }
    if (max_chunk_tokens == 0) max_chunk_tokens = CHUNK_DEFAULT_TOKENS;
    if (max_chunk_tokens > CHUNK_MAX_TOKENS) { asgend_memory_internal_set_error(error, error_size, "chunk token size must be <= %u", CHUNK_MAX_TOKENS); return -1; }
    if (files_seen) *files_seen = 0;
    if (files_chunked) *files_chunked = 0;
    if (chunks_created) *chunks_created = 0;
    if (skipped) *skipped = 0;
    char version_buffer[64];
    const char *version = chunker_version(max_chunk_tokens, version_buffer);
    if (asgend_memory_internal_exec_sql(db, "BEGIN IMMEDIATE", error, error_size) != 0) return -1;
    const char *cleanup_sql =
        "DELETE FROM file_chunks WHERE NOT EXISTS (SELECT 1 FROM files f JOIN file_contents c ON c.file_id=f.file_id "
        "WHERE f.file_id=file_chunks.file_id AND f.deleted_at IS NULL AND f.sha256=file_chunks.source_sha256 "
        "AND c.source_sha256=f.sha256 AND c.content_text IS NOT NULL AND c.extract_status IN ('extracted','truncated','parsed_partial'));"
        "DELETE FROM file_chunk_state WHERE NOT EXISTS (SELECT 1 FROM files f JOIN file_contents c ON c.file_id=f.file_id "
        "WHERE f.file_id=file_chunk_state.file_id AND f.deleted_at IS NULL AND f.sha256=file_chunk_state.source_sha256 "
        "AND c.source_sha256=f.sha256 AND c.content_text IS NOT NULL AND c.extract_status IN ('extracted','truncated','parsed_partial'));";
    if (asgend_memory_internal_exec_sql(db, cleanup_sql, error, error_size) != 0 ||
        asgend_memory_internal_exec_sql(db, "COMMIT", error, error_size) != 0) {
        (void)sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL); return -1;
    }
    sqlite3_stmt *ids_stmt = NULL;
    const char *ids_sql =
        "SELECT f.file_id FROM files f JOIN file_contents c ON c.file_id=f.file_id AND c.source_sha256=f.sha256 "
        "WHERE f.deleted_at IS NULL AND c.content_text IS NOT NULL AND c.extract_status IN ('extracted','truncated','parsed_partial') ORDER BY f.file_id";
    if (sqlite3_prepare_v2(db, ids_sql, -1, &ids_stmt, NULL) != SQLITE_OK)
        return asgend_memory_internal_sqlite_error(db, error, error_size, "prepare chunk source list");
    int64_t *ids = NULL; size_t id_count = 0, id_capacity = 0;
    int rc;
    while ((rc = sqlite3_step(ids_stmt)) == SQLITE_ROW) {
        if (id_count == id_capacity) {
            size_t new_capacity = id_capacity ? id_capacity * 2U : 128U;
            if (new_capacity > SIZE_MAX / sizeof(*ids)) { sqlite3_finalize(ids_stmt); free(ids); asgend_memory_internal_set_error(error, error_size, "too many files to chunk"); return -1; }
            int64_t *grown = realloc(ids, new_capacity * sizeof(*ids));
            if (!grown) { sqlite3_finalize(ids_stmt); free(ids); asgend_memory_internal_set_error(error, error_size, "out of memory listing files to chunk"); return -1; }
            ids = grown; id_capacity = new_capacity;
        }
        ids[id_count++] = sqlite3_column_int64(ids_stmt, 0);
    }
    sqlite3_finalize(ids_stmt);
    if (rc != SQLITE_DONE) { free(ids); return asgend_memory_internal_sqlite_error(db, error, error_size, "read chunk source list"); }
    sqlite3_stmt *load = NULL, *remove = NULL, *save_state = NULL;
    const char *load_sql =
        "SELECT f.sha256,c.content_text,c.body_start_byte,c.body_start_line,d.relative_path,d.title,d.description,d.metadata_text,"
        "s.source_sha256,s.chunker_version,s.status FROM files f JOIN file_contents c ON c.file_id=f.file_id AND c.source_sha256=f.sha256 "
        "JOIN memory_search_docs d ON d.file_id=f.file_id LEFT JOIN file_chunk_state s ON s.file_id=f.file_id "
        "WHERE f.file_id=?1 AND f.deleted_at IS NULL AND c.content_text IS NOT NULL AND c.extract_status IN ('extracted','truncated','parsed_partial')";
    if (sqlite3_prepare_v2(db, load_sql, -1, &load, NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(db, "DELETE FROM file_chunks WHERE file_id=?1", -1, &remove, NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(db, "INSERT INTO file_chunk_state(file_id,source_sha256,chunker_version,status,chunk_count,error_text,updated_at) VALUES(?1,?2,?3,?4,?5,NULL,strftime('%Y-%m-%dT%H:%M:%fZ','now')) ON CONFLICT(file_id) DO UPDATE SET source_sha256=excluded.source_sha256,chunker_version=excluded.chunker_version,status=excluded.status,chunk_count=excluded.chunk_count,error_text=NULL,updated_at=excluded.updated_at", -1, &save_state, NULL) != SQLITE_OK) {
        if (load) sqlite3_finalize(load);
        if (remove) sqlite3_finalize(remove);
        if (save_state) sqlite3_finalize(save_state);
        free(ids);
        return asgend_memory_internal_sqlite_error(db, error, error_size, "prepare chunk storage statements");
    }
    uint64_t seen = 0, created_files = 0, total_chunks = 0, skipped_count = 0;
    ChunkStatements statements = {.load = load, .remove = remove, .save_state = save_state};
    for (size_t i = 0; i < id_count; ++i) {
        uint64_t file_chunks = 0;
        int outcome = rechunk_file(db, &statements, ids[i], max_chunk_tokens, version, &file_chunks, error, error_size);
        if (outcome < 0) goto fail;
        if (outcome == CHUNK_FILE_MISSING) continue;
        ++seen;
        if (outcome == CHUNK_FILE_CURRENT) { ++skipped_count; continue; }
        ++created_files;
        total_chunks += file_chunks;
    }
    sqlite3_finalize(load); sqlite3_finalize(remove); sqlite3_finalize(save_state); free(ids);
    if (files_seen) *files_seen = seen;
    if (files_chunked) *files_chunked = created_files;
    if (chunks_created) *chunks_created = total_chunks;
    if (skipped) *skipped = skipped_count;
    return 0;
fail:
    sqlite3_finalize(load); sqlite3_finalize(remove); sqlite3_finalize(save_state); free(ids);
    return -1;
}

int asgend_memory_chunk(const char *root, unsigned int max_chunk_tokens,
                        AsgendMemoryChunkResult *result, FILE *out,
                        char *error, size_t error_size) {
    if (error && error_size) error[0] = '\0';
    if (result) memset(result, 0, sizeof(*result));
    if (!out) { asgend_memory_internal_set_error(error, error_size, "output stream is required"); return -1; }
    if (!max_chunk_tokens) max_chunk_tokens = CHUNK_DEFAULT_TOKENS;
    if (max_chunk_tokens > CHUNK_MAX_TOKENS) { asgend_memory_internal_set_error(error, error_size, "chunk token size must be <= %u", CHUNK_MAX_TOKENS); return -1; }
    char *canonical = NULL, *index_file = NULL; sqlite3 *db = NULL;
    if (asgend_memory_internal_open_index(root, &canonical, &db, &index_file, error, error_size) != 0) return -1;
    free(canonical); free(index_file);
    AsgendMemoryChunkResult local = {0};
    int rc = asgend_memory_internal_sync_chunks(db, max_chunk_tokens, &local.files_seen, &local.files_chunked,
                                                 &local.chunks_created, &local.skipped, error, error_size);
    local.complete = rc == 0;
    if (rc == 0 && fprintf(out, "{\"status\":\"complete\",\"files_seen\":%llu,\"files_chunked\":%llu,\"chunks_created\":%llu,\"skipped\":%llu,\"max_chunk_tokens\":%u}\n",
                           (unsigned long long)local.files_seen, (unsigned long long)local.files_chunked,
                           (unsigned long long)local.chunks_created, (unsigned long long)local.skipped, max_chunk_tokens) < 0) {
        asgend_memory_internal_set_error(error, error_size, "could not write chunking result"); rc = -1;
    }
    sqlite3_close(db);
    if (result) { local.complete = rc == 0; *result = local; }
    return rc;
}
