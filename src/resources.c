/* Resource catalogs for the flexible agent (spec §3, §4.3): skills, system
 * prompts, MCP servers, knowledge and task types. Catalogs are read from the
 * live directories on every task, so new or edited files apply without a
 * restart. Ranking uses SQLite FTS5 BM25 over an in-memory table.
 */
#include "connector.h"
#include "orchestration.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define CATALOG_FILE_BYTES (48U * 1024U)
#define CATALOG_PREVIEW_BYTES 2048U
#define CATALOG_RANK_BYTES 8192   /* text indexed per entry for BM25 */
#define CATALOG_QUERY_TERMS 32

static const char *const KIND_NAMES[CATALOG_COUNT] = {"skills", "system_prompts", "mcp", "knowledge", "task_types"};

const char *catalog_kind_name(CatalogKind kind) {
    return kind >= 0 && kind < CATALOG_COUNT ? KIND_NAMES[kind] : "unknown";
}

static void set_error(char *dst, size_t cap, const char *message) {
    if (dst && cap) (void)snprintf(dst, cap, "%s", message);
}

static bool has_md_suffix(const char *name) {
    size_t n = strlen(name);
    return n > 3 && strcmp(name + n - 3, ".md") == 0;
}

static char *read_text(const char *path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 || (uintmax_t)st.st_size > CATALOG_FILE_BYTES) {
        (void)close(fd); return NULL;
    }
    char *data = malloc((size_t)st.st_size + 1);
    size_t used = 0;
    while (data && used < (size_t)st.st_size) {
        ssize_t n = read(fd, data + used, (size_t)st.st_size - used);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        used += (size_t)n;
    }
    (void)close(fd);
    if (!data) return NULL;
    data[used] = '\0';
    if (memchr(data, '\0', used)) { free(data); return NULL; } /* binary file */
    return data;
}

static void copy_trimmed(char *dst, size_t cap, const char *start, size_t length) {
    while (length && isspace((unsigned char)*start)) { ++start; --length; }
    while (length && isspace((unsigned char)start[length - 1])) --length;
    if (length >= 2 && (start[0] == '"' || start[0] == '\'') && start[length - 1] == start[0]) { ++start; length -= 2; }
    if (length >= cap) length = cap - 1;
    memcpy(dst, start, length);
    dst[length] = '\0';
}

/* Title and description from YAML-style front matter, else from the first
   heading and the first paragraph line. Returns the body after front matter. */
static const char *describe(const char *text, CatalogEntry *entry) {
    const char *body = text;
    if (strncmp(text, "---\n", 4) == 0) {
        const char *end = strstr(text + 4, "\n---");
        if (end) {
            for (const char *line = text + 4; line < end;) {
                const char *eol = memchr(line, '\n', (size_t)(end - line));
                if (!eol) eol = end;
                const char *colon = memchr(line, ':', (size_t)(eol - line));
                if (colon) {
                    size_t key = (size_t)(colon - line);
                    if ((key == 5 && !strncmp(line, "title", 5)) || (key == 4 && !strncmp(line, "name", 4))) {
                        if (!entry->title[0]) copy_trimmed(entry->title, sizeof(entry->title), colon + 1, (size_t)(eol - colon - 1));
                    } else if (key == 11 && !strncmp(line, "description", 11)) {
                        copy_trimmed(entry->description, sizeof(entry->description), colon + 1, (size_t)(eol - colon - 1));
                    } else if (key == 6 && !strncmp(line, "server", 6)) {
                        copy_trimmed(entry->server, sizeof(entry->server), colon + 1, (size_t)(eol - colon - 1));
                    }
                }
                line = eol + 1;
            }
            body = end + 4;
            if (*body == '\n') ++body;
        }
    }
    for (const char *line = body; *line && (!entry->title[0] || !entry->description[0]);) {
        const char *eol = strchr(line, '\n');
        size_t length = eol ? (size_t)(eol - line) : strlen(line);
        if (line[0] == '#' && !entry->title[0]) {
            const char *start = line;
            while (*start == '#') ++start;
            copy_trimmed(entry->title, sizeof(entry->title), start, length - (size_t)(start - line));
        } else if (line[0] != '#' && length > 0 && !entry->description[0]) {
            copy_trimmed(entry->description, sizeof(entry->description), line, length);
        }
        if (!eol) break;
        line = eol + 1;
    }
    return body;
}

static char *make_preview(const char *body, int lines) {
    size_t length = 0;
    int seen = 0;
    while (body[length] && length < CATALOG_PREVIEW_BYTES) {
        if (body[length] == '\n' && ++seen >= lines) break;
        ++length;
    }
    char *preview = malloc(length + 1);
    if (!preview) return NULL;
    memcpy(preview, body, length);
    preview[length] = '\0';
    return preview;
}

static int add_entry(Catalog *catalog, const char *path, char *text, int preview_lines) {
    if (catalog->count >= CATALOG_MAX_ENTRIES || strlen(path) >= sizeof(catalog->entries[0].path)) { free(text); return 0; }
    CatalogEntry *entry = &catalog->entries[catalog->count];
    memset(entry, 0, sizeof(*entry));
    (void)snprintf(entry->path, sizeof(entry->path), "%s", path);
    entry->content = text;
    const char *body = describe(text, entry);
    entry->preview = make_preview(body, preview_lines);
    if (!entry->preview) { free(text); entry->content = NULL; return -1; }
    if (!entry->title[0]) (void)snprintf(entry->title, sizeof(entry->title), "%.159s", path);
    ++catalog->count;
    return 0;
}

static void scan(Catalog *catalog, const char *base, const char *relative, int depth, bool recursive, int preview_lines) {
    if (depth > 6 || catalog->count >= CATALOG_MAX_ENTRIES) return;
    char directory[AO_MAX_PATH];
    if (snprintf(directory, sizeof(directory), "%s%s%s", base, relative[0] ? "/" : "", relative) >= (int)sizeof(directory)) return;
    DIR *dir = opendir(directory);
    if (!dir) return;
    struct dirent *item;
    while ((item = readdir(dir)) != NULL && catalog->count < CATALOG_MAX_ENTRIES) {
        if (item->d_name[0] == '.') continue;
        char child[AO_MAX_PATH], full[AO_MAX_PATH];
        if (snprintf(child, sizeof(child), "%s%s%s", relative, relative[0] ? "/" : "", item->d_name) >= (int)sizeof(child) ||
            snprintf(full, sizeof(full), "%s/%s", base, child) >= (int)sizeof(full)) continue;
        struct stat st;
        if (lstat(full, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) { if (recursive) scan(catalog, base, child, depth + 1, recursive, preview_lines); continue; }
        if (!S_ISREG(st.st_mode) || !has_md_suffix(item->d_name)) continue;
        char *text = read_text(full);
        if (text && add_entry(catalog, child, text, preview_lines) != 0) break;
    }
    closedir(dir);
}

static int compare_entries(const void *left, const void *right) {
    return strcmp(((const CatalogEntry *)left)->path, ((const CatalogEntry *)right)->path);
}

/* MCP: one entry per running server, described by mcp/<server>.md (or a
   file whose front matter names the server) plus its live functions. */
static void load_mcp(Runtime *rt, Catalog *catalog, int preview_lines) {
    Catalog files = {.kind = CATALOG_MCP, .entries = calloc(CATALOG_MAX_ENTRIES, sizeof(CatalogEntry))};
    if (files.entries) scan(&files, rt->config.mcp_dir, "", 0, false, preview_lines);
    for (size_t s = 0; s < rt->mcp_server_count && catalog->count < CATALOG_MAX_ENTRIES; ++s) {
        const char *server = rt->mcp_servers[s].config.name;
        ssize_t described = -1;
        for (size_t i = 0; i < files.count && described < 0; ++i) {
            char stem[AO_MAX_PATH];
            (void)snprintf(stem, sizeof(stem), "%s", files.entries[i].path);
            stem[strlen(stem) - 3] = '\0';
            if (!strcmp(files.entries[i].server, server) || (!files.entries[i].server[0] && !strcmp(stem, server))) described = (ssize_t)i;
        }
        size_t cap = 4096;
        for (size_t t = 0; t < mcp_function_count(rt); ++t)
            if (rt->mcp_tools[t].server_index == s) cap += strlen(rt->mcp_tools[t].alias) + strlen(rt->mcp_tools[t].description) + 8;
        if (described >= 0) cap += strlen(files.entries[described].content);
        char *text = malloc(cap);
        if (!text) continue;
        size_t used;
        if (described >= 0) used = (size_t)snprintf(text, cap, "%s\n\nFunctions:\n", files.entries[described].content);
        else used = (size_t)snprintf(text, cap, "# %s\nMCP server %s.\n\nFunctions:\n", server, server);
        for (size_t t = 0; t < mcp_function_count(rt) && used < cap; ++t) {
            if (rt->mcp_tools[t].server_index != s || !mcp_function_live(&rt->mcp_tools[t])) continue;
            int n = snprintf(text + used, cap - used, "- %s: %s\n", rt->mcp_tools[t].alias, rt->mcp_tools[t].description);
            if (n > 0) used += (size_t)n;
        }
        char path[AO_MAX_PATH];
        (void)snprintf(path, sizeof(path), "%s.md", server);
        /* Show the function list in the preview: it is what the selector grants. */
        size_t before = catalog->count;
        if (add_entry(catalog, path, text, preview_lines + 24) == 0 && catalog->count > before)
            (void)snprintf(catalog->entries[before].server, sizeof(catalog->entries[before].server), "%s", server);
    }
    catalog_free(&files);
}

int catalog_load(Runtime *rt, CatalogKind kind, Catalog *catalog, char *err, size_t err_size) {
    *catalog = (Catalog){.kind = kind};
    if (!rt || kind < 0 || kind >= CATALOG_COUNT) { set_error(err, err_size, "invalid catalog"); return -1; }
    catalog->entries = calloc(CATALOG_MAX_ENTRIES, sizeof(CatalogEntry));
    if (!catalog->entries) { set_error(err, err_size, "out of memory loading catalog"); return -1; }
    int preview = rt->config.orchestrator_preview_lines > 0 ? rt->config.orchestrator_preview_lines : 12;
    char task_types[AO_MAX_PATH];
    switch (kind) {
        case CATALOG_SKILLS: scan(catalog, rt->config.skills_dir, "", 0, true, preview); break;
        case CATALOG_SYSTEM_PROMPTS: scan(catalog, rt->config.system_prompts_dir, "", 0, true, preview); break;
        case CATALOG_KNOWLEDGE: scan(catalog, rt->config.knowledge_dir, "", 0, true, preview); break;
        case CATALOG_MCP: load_mcp(rt, catalog, preview); break;
        case CATALOG_TASK_TYPES:
            if (snprintf(task_types, sizeof(task_types), "%s/task_types", rt->config.instructions_dir) < (int)sizeof(task_types))
                scan(catalog, task_types, "", 0, false, 3);
            break;
        default: break;
    }
    if (kind == CATALOG_SKILLS || kind == CATALOG_KNOWLEDGE || kind == CATALOG_MCP)
        connectors_catalog_append(rt, kind, catalog, preview);   /* entries provided by Connectors */
    qsort(catalog->entries, catalog->count, sizeof(CatalogEntry), compare_entries);
    return 0;
}

void catalog_free(Catalog *catalog) {
    if (!catalog || !catalog->entries) return;
    for (size_t i = 0; i < catalog->count; ++i) { free(catalog->entries[i].preview); free(catalog->entries[i].content); }
    free(catalog->entries);
    catalog->entries = NULL;
    catalog->count = 0;
}

ssize_t catalog_find(const Catalog *catalog, const char *path) {
    if (!catalog || !path) return -1;
    for (size_t i = 0; i < catalog->count; ++i)
        if (!strcmp(catalog->entries[i].path, path)) return (ssize_t)i;
    return -1;
}

/* FTS5 query: OR of quoted prefix terms (letters, digits, '_', '-', UTF-8). */
static char *fts_query(const char *text) {
    size_t cap = 4096, used = 0, terms = 0;
    char *query = calloc(1, cap);
    if (!query || !text) { free(query); return NULL; }
    const unsigned char *p = (const unsigned char *)text;
    char seen[CATALOG_QUERY_TERMS][64];
    while (*p && terms < CATALOG_QUERY_TERMS) {
        while (*p && !(isalnum(*p) || *p >= 0x80U || *p == '_')) ++p;
        char token[64];
        size_t n = 0;
        while (*p && (isalnum(*p) || *p >= 0x80U || *p == '_')) { if (n + 1 < sizeof(token)) token[n++] = (char)*p; ++p; }
        token[n] = '\0';
        if (n < 3) continue;
        bool duplicate = false;
        for (size_t i = 0; i < terms && !duplicate; ++i) duplicate = strcasecmp(seen[i], token) == 0;
        if (duplicate) continue;
        (void)snprintf(seen[terms++], sizeof(seen[0]), "%s", token);
        int w = snprintf(query + used, cap - used, "%s\"%s\"*", used ? " OR " : "", token);
        if (w < 0 || (size_t)w >= cap - used) break;
        used += (size_t)w;
    }
    if (!used) { free(query); return NULL; }
    return query;
}

size_t catalog_rank(const Catalog *catalog, const char *text, size_t *order, size_t limit) {
    if (!catalog || !catalog->count || !order || !limit) return 0;
    char *query = fts_query(text);
    if (!query) return 0;
    sqlite3 *db = NULL;
    sqlite3_stmt *insert = NULL, *select = NULL;
    size_t found = 0;
    if (sqlite3_open_v2(":memory:", &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX, NULL) != SQLITE_OK ||
        sqlite3_exec(db, "CREATE VIRTUAL TABLE c USING fts5(path, title, body, tokenize='unicode61 remove_diacritics 2');"
                         "BEGIN;", NULL, NULL, NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(db, "INSERT INTO c(rowid, path, title, body) VALUES(?1, ?2, ?3, ?4)", -1, &insert, NULL) != SQLITE_OK)
        goto done;
    for (size_t i = 0; i < catalog->count; ++i) {
        const CatalogEntry *e = &catalog->entries[i];
        char path_words[AO_MAX_PATH];
        (void)snprintf(path_words, sizeof(path_words), "%s", e->path);
        for (char *c = path_words; *c; ++c) if (*c == '/' || *c == '_' || *c == '-' || *c == '.') *c = ' ';
        char title[600];
        (void)snprintf(title, sizeof(title), "%s %s", e->title, e->description);
        size_t body_len = strlen(e->content);
        sqlite3_reset(insert);
        sqlite3_bind_int64(insert, 1, (sqlite3_int64)i + 1);
        sqlite3_bind_text(insert, 2, path_words, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(insert, 3, title, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(insert, 4, e->content, body_len > CATALOG_RANK_BYTES ? CATALOG_RANK_BYTES : (int)body_len, SQLITE_TRANSIENT);
        if (sqlite3_step(insert) != SQLITE_DONE) goto done;
    }
    if (sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(db, "SELECT rowid FROM c WHERE c MATCH ?1 ORDER BY bm25(c, 4.0, 3.0, 1.0) LIMIT ?2", -1, &select, NULL) != SQLITE_OK)
        goto done;
    sqlite3_bind_text(select, 1, query, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(select, 2, (sqlite3_int64)limit);
    while (found < limit && sqlite3_step(select) == SQLITE_ROW) {
        sqlite3_int64 row = sqlite3_column_int64(select, 0);
        if (row >= 1 && (size_t)row <= catalog->count) order[found++] = (size_t)row - 1;
    }
done:
    sqlite3_finalize(insert);
    sqlite3_finalize(select);
    sqlite3_close(db);
    free(query);
    return found;
}

char *catalog_render_files(const Catalog *catalog, const size_t *order, size_t count) {
    size_t cap = 64;
    for (size_t i = 0; i < count; ++i) {
        const CatalogEntry *e = &catalog->entries[order[i]];
        cap += strlen(e->path) + strlen(e->title) + strlen(e->description) + strlen(e->preview) + 64;
    }
    char *out = malloc(cap);
    if (!out) return NULL;
    size_t used = 0;
    out[0] = '\0';
    if (count == 0) used = (size_t)snprintf(out, cap, "(the catalog is empty)\n");
    for (size_t i = 0; i < count; ++i) {
        const CatalogEntry *e = &catalog->entries[order[i]];
        int n = snprintf(out + used, cap - used, "### FILE: %s\ntitle: %s\ndescription: %s\n%s\n\n",
                         e->path, e->title, e->description, e->preview);
        if (n < 0 || (size_t)n >= cap - used) break;
        used += (size_t)n;
    }
    return out;
}

json_object *resources_status_json(Runtime *rt) {
    if (!rt) return NULL;
    json_object *out = json_object_new_object(), *dirs = json_object_new_object(), *files = json_object_new_object();
    if (!out || !dirs || !files) { json_object_put(out); json_object_put(dirs); json_object_put(files); return NULL; }
    const char *paths[CATALOG_COUNT] = {rt->config.skills_dir, rt->config.system_prompts_dir, rt->config.mcp_dir,
                                        rt->config.knowledge_dir, rt->config.instructions_dir};
    for (int kind = 0; kind < CATALOG_COUNT; ++kind) {
        if (kind != CATALOG_TASK_TYPES) json_object_object_add(dirs, KIND_NAMES[kind], json_object_new_string(paths[kind]));
        Catalog catalog;
        json_object *list = json_object_new_array();
        if (list && catalog_load(rt, (CatalogKind)kind, &catalog, NULL, 0) == 0) {
            for (size_t i = 0; i < catalog.count; ++i) json_object_array_add(list, json_object_new_string(catalog.entries[i].path));
            catalog_free(&catalog);
        }
        json_object_object_add(files, KIND_NAMES[kind], list ? list : json_object_new_array());
    }
    json_object_object_add(dirs, "instructions", json_object_new_string(rt->config.instructions_dir));
    json_object_object_add(out, "ok", json_object_new_boolean(true));
    json_object_object_add(out, "directories", dirs);
    json_object_object_add(out, "files", files);
    json_object_object_add(out, "decision_model_id", json_object_new_string(rt->config.decision_model_id));
    json_object_object_add(out, "decision_model_available", json_object_new_boolean(decision_model_available(rt)));
    json_object_object_add(out, "selection", json_object_new_string(decision_model_available(rt) ? "decision_model_parallel" : "local_bm25"));
    json_object_object_add(out, "selection_retries", json_object_new_int(rt->config.orchestrator_selection_retries));
    json_object_object_add(out, "catalog_max_files", json_object_new_int(rt->config.orchestrator_catalog_max_files));
    json_object_object_add(out, "project_memory_root", json_object_new_string(rt->config.project_root));
    return out;
}
