#include "runtime.h"
#include "orchestration.h"
#include "mcp_input.h"
#include "mcp_oauth.h"
#include "connector.h"
#include "sandbox_ops.h"
#include "artifacts.h"

#include <errno.h>
#include <stdarg.h>
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <ctype.h>
#include <sys/time.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define AO_RESPONSE_MAX (4U * 1024U * 1024U)

static void json_add_string(json_object *obj, const char *key, const char *value) {
    json_object_object_add(obj, key, json_object_new_string(value ? value : ""));
}

static json_object *make_reply(bool ok, const char *error) {
    json_object *obj = json_object_new_object();
    json_object_object_add(obj, "ok", json_object_new_boolean(ok));
    if (error) json_add_string(obj, "error", error);
    return obj;
}

static int send_all(int fd, const char *data, size_t len) {
    size_t offset = 0;
    while (offset < len) {
        ssize_t sent = send(fd, data + offset, len - offset, MSG_NOSIGNAL);
        if (sent < 0 && errno == EINTR) continue;
        if (sent <= 0) return -1;
        offset += (size_t)sent;
    }
    return 0;
}

static int send_json(int fd, json_object *obj) {
    const char *s = obj ? json_object_to_json_string_ext(obj, JSON_C_TO_STRING_PLAIN) : NULL;
    if (!s || strlen(s) > AO_RESPONSE_MAX - 2) return -1;
    if (send_all(fd, s, strlen(s)) != 0 || send_all(fd, "\n", 1) != 0) return -1;
    return 0;
}

static int milliseconds_left(const struct timespec *deadline) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 0;
    long long ns = ((long long)deadline->tv_sec - now.tv_sec) * 1000000000LL +
                   (long long)deadline->tv_nsec - now.tv_nsec;
    if (ns <= 0) return 0;
    long long ms = (ns + 999999LL) / 1000000LL;
    return ms > 2147483647LL ? 2147483647 : (int)ms;
}

static bool valid_utf8(const unsigned char *s, size_t n) {
    size_t i = 0;
    while (i < n) {
        unsigned char c = s[i++];
        if (c <= 0x7f) continue;
        if (c >= 0xc2 && c <= 0xdf) {
            if (i >= n || (s[i] & 0xc0) != 0x80) return false;
            ++i; continue;
        }
        if (c >= 0xe0 && c <= 0xef) {
            if (i + 1 >= n) return false;
            unsigned char c1 = s[i], c2 = s[i + 1];
            if ((c1 & 0xc0) != 0x80 || (c2 & 0xc0) != 0x80) return false;
            if ((c == 0xe0 && c1 < 0xa0) || (c == 0xed && c1 >= 0xa0)) return false;
            i += 2; continue;
        }
        if (c >= 0xf0 && c <= 0xf4) {
            if (i + 2 >= n) return false;
            unsigned char c1 = s[i], c2 = s[i + 1], c3 = s[i + 2];
            if ((c1 & 0xc0) != 0x80 || (c2 & 0xc0) != 0x80 || (c3 & 0xc0) != 0x80) return false;
            if ((c == 0xf0 && c1 < 0x90) || (c == 0xf4 && c1 > 0x8f)) return false;
            i += 3; continue;
        }
        return false;
    }
    return true;
}

#define AO_WORKSPACE_FILE_MAX (1024U * 1024U)
#define AO_WORKSPACE_LIST_MAX 500

/* Workspace paths are intentionally relative. Each component is opened with
 * openat(O_NOFOLLOW), so a task-created symlink cannot escape the task root. */
static bool workspace_relative_path_valid(const char *path, bool allow_empty) {
    if (!path) return false;
    size_t length = strlen(path);
    if (length == 0) return allow_empty;
    if (length >= AO_MAX_PATH || path[0] == '/' || path[length - 1] == '/') return false;
    size_t component_start = 0;
    for (size_t i = 0; i <= length; ++i) {
        unsigned char c = (unsigned char)path[i];
        if (c == '\\' || (c < 0x20 && c != '\0')) return false;
        if (c == '/' || c == '\0') {
            size_t component_length = i - component_start;
            if (component_length == 0 || component_length > NAME_MAX) return false;
            if ((component_length == 1 && path[component_start] == '.') ||
                (component_length == 2 && path[component_start] == '.' && path[component_start + 1] == '.'))
                return false;
            component_start = i + 1;
        }
    }
    return true;
}

static int open_task_workspace(Runtime *rt, const char *task_id, char *err, size_t err_size) {
    char stored_path[AO_MAX_PATH] = {0}, tasks_path[AO_MAX_PATH] = {0}, expected_path[AO_MAX_PATH] = {0};
    if (db_task_workspace_path(rt, task_id, stored_path, sizeof(stored_path)) != 0) {
        (void)snprintf(err, err_size, "task workspace is not available"); return -1;
    }
    if (!rt->config.asgend_home[0] ||
        snprintf(tasks_path, sizeof(tasks_path), "%s/tasks", rt->config.asgend_home) >= (int)sizeof(tasks_path) ||
        snprintf(expected_path, sizeof(expected_path), "%s/%s", tasks_path, task_id) >= (int)sizeof(expected_path) ||
        strcmp(stored_path, expected_path) != 0) {
        (void)snprintf(err, err_size, "task workspace path failed its boundary check"); errno = EPERM; return -1;
    }
    int tasks_fd = open(tasks_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (tasks_fd < 0) { (void)snprintf(err, err_size, "cannot open task directory root: %s", strerror(errno)); return -1; }
    struct stat root_stat;
    if (fstat(tasks_fd, &root_stat) != 0 || !S_ISDIR(root_stat.st_mode) || root_stat.st_uid != geteuid() || (root_stat.st_mode & 0022) != 0) {
        close(tasks_fd); errno = EPERM; (void)snprintf(err, err_size, "task directory root is not private and owned by this user"); return -1;
    }
    int workspace_fd = openat(tasks_fd, task_id, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    int saved_errno = errno;
    close(tasks_fd);
    if (workspace_fd < 0) { errno = saved_errno; (void)snprintf(err, err_size, "cannot securely open task workspace: %s", strerror(errno)); return -1; }
    struct stat workspace_stat;
    if (fstat(workspace_fd, &workspace_stat) != 0 || !S_ISDIR(workspace_stat.st_mode) ||
        workspace_stat.st_uid != geteuid() || (workspace_stat.st_mode & 0077) != 0) {
        close(workspace_fd); errno = EPERM; (void)snprintf(err, err_size, "task workspace must be private and owned by this user"); return -1;
    }
    return workspace_fd;
}

static int open_relative_directory(int root_fd, const char *relative_path) {
    if (!workspace_relative_path_valid(relative_path, true)) { errno = EINVAL; return -1; }
    int current = dup(root_fd);
    if (current < 0) return -1;
    if (!*relative_path) return current;
    char copy[AO_MAX_PATH];
    if (string_copy(copy, sizeof(copy), relative_path) != 0) { close(current); errno = ENAMETOOLONG; return -1; }
    char *save = NULL;
    for (char *component = strtok_r(copy, "/", &save); component; component = strtok_r(NULL, "/", &save)) {
        int next = openat(current, component, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        int saved_errno = errno;
        close(current);
        if (next < 0) { errno = saved_errno; return -1; }
        current = next;
    }
    return current;
}

static int open_relative_parent(int root_fd, const char *relative_path, char *basename, size_t basename_size) {
    if (!workspace_relative_path_valid(relative_path, false)) { errno = EINVAL; return -1; }
    char copy[AO_MAX_PATH];
    if (string_copy(copy, sizeof(copy), relative_path) != 0) { errno = ENAMETOOLONG; return -1; }
    char *slash = strrchr(copy, '/');
    const char *leaf = copy;
    int parent_fd = -1;
    if (slash) {
        *slash = '\0';
        leaf = slash + 1;
        parent_fd = open_relative_directory(root_fd, copy);
    } else {
        parent_fd = dup(root_fd);
    }
    if (parent_fd < 0) return -1;
    if (string_copy(basename, basename_size, leaf) != 0) { close(parent_fd); errno = ENAMETOOLONG; return -1; }
    return parent_fd;
}

static json_object *workspace_list_reply(Runtime *rt, const char *task_id, const char *relative_path) {
    char error[512] = {0};
    int root_fd = open_task_workspace(rt, task_id, error, sizeof(error));
    if (root_fd < 0) return make_reply(false, error[0] ? error : "cannot open workspace");
    if (!workspace_relative_path_valid(relative_path, true)) { close(root_fd); return make_reply(false, "path must be a safe relative directory path"); }
    int dir_fd = open_relative_directory(root_fd, relative_path);
    close(root_fd);
    if (dir_fd < 0) return make_reply(false, errno == ENOENT ? "directory does not exist" : "cannot open directory (symlinks and unsafe paths are not allowed)");
    int scan_fd = dup(dir_fd);
    if (scan_fd < 0) { close(dir_fd); return make_reply(false, "cannot read directory"); }
    DIR *dir = fdopendir(scan_fd);
    if (!dir) { close(scan_fd); close(dir_fd); return make_reply(false, "cannot enumerate directory"); }
    json_object *out = make_reply(true, NULL);
    json_object *entries = json_object_new_array();
    if (!out || !entries) { if (out) json_object_put(out); if (entries) json_object_put(entries); closedir(dir); close(dir_fd); return NULL; }
    json_add_string(out, "path", relative_path);
    bool truncated = false;
    size_t count = 0;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
        struct stat st;
        if (fstatat(dir_fd, entry->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) continue;
        const char *kind = S_ISDIR(st.st_mode) ? "directory" : S_ISREG(st.st_mode) ? "file" : "unsupported";
        if (S_ISLNK(st.st_mode) || (!S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode))) continue;
        if (count >= AO_WORKSPACE_LIST_MAX) { truncated = true; break; }
        json_object *item = json_object_new_object();
        if (!item) continue;
        json_add_string(item, "name", entry->d_name);
        json_add_string(item, "kind", kind);
        json_object_object_add(item, "size", json_object_new_int64(S_ISREG(st.st_mode) ? (int64_t)st.st_size : 0));
        json_object_array_add(entries, item); count++;
    }
    closedir(dir); close(dir_fd);
    json_object_object_add(out, "entries", entries);
    json_object_object_add(out, "truncated", json_object_new_boolean(truncated));
    return out;
}

static json_object *workspace_read_reply(Runtime *rt, const char *task_id, const char *relative_path) {
    char error[512] = {0};
    int root_fd = open_task_workspace(rt, task_id, error, sizeof(error));
    if (root_fd < 0) return make_reply(false, error[0] ? error : "cannot open workspace");
    char basename[NAME_MAX + 1];
    int parent_fd = open_relative_parent(root_fd, relative_path, basename, sizeof(basename));
    close(root_fd);
    if (parent_fd < 0) return make_reply(false, "file path is invalid, missing, or traverses a symlink");
    int file_fd = openat(parent_fd, basename, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    int saved_errno = errno;
    close(parent_fd);
    if (file_fd < 0) { errno = saved_errno; return make_reply(false, "cannot open file (symlinks are not allowed)"); }
    struct stat st;
    if (fstat(file_fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 || (uint64_t)st.st_size > AO_WORKSPACE_FILE_MAX) {
        close(file_fd); return make_reply(false, "only regular text files up to 1 MiB can be opened");
    }
    size_t size = (size_t)st.st_size;
    char *content = malloc(size + 1);
    if (!content) { close(file_fd); return make_reply(false, "out of memory reading file"); }
    size_t used = 0;
    while (used < size) {
        ssize_t n = read(file_fd, content + used, size - used);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { free(content); close(file_fd); return make_reply(false, "file read was incomplete"); }
        used += (size_t)n;
    }
    close(file_fd);
    content[size] = '\0';
    if (memchr(content, '\0', size) || !valid_utf8((const unsigned char *)content, size)) {
        free(content); return make_reply(false, "binary or invalid UTF-8 files are not supported by the text editor");
    }
    json_object *out = make_reply(true, NULL);
    if (out) {
        json_add_string(out, "path", relative_path);
        json_object_object_add(out, "content", json_object_new_string_len(content, (int)size));
        json_object_object_add(out, "size", json_object_new_int64((int64_t)size));
    }
    free(content);
    return out;
}

/* Read one bounded UTF-8 window without loading an entire workspace file.
 * Prefer line-aligned chunks; a single line longer than the window is split at
 * a UTF-8 boundary so callers can still make progress through generated logs. */
#define AO_WORKSPACE_READ_CHUNK_MAX (64U * 1024U)
static json_object *workspace_read_chunk_reply(Runtime *rt, const char *task_id,
                                               const char *relative_path,
                                               int64_t requested_offset, int requested_limit) {
    if (requested_offset < 0) return make_reply(false, "offset must be non-negative");
    if (requested_limit <= 0 || (unsigned int)requested_limit > AO_WORKSPACE_READ_CHUNK_MAX)
        return make_reply(false, "limit must be between 1 and 65536 bytes");

    char error[512] = {0};
    int root_fd = open_task_workspace(rt, task_id, error, sizeof(error));
    if (root_fd < 0) return make_reply(false, error[0] ? error : "cannot open workspace");
    char basename[NAME_MAX + 1];
    int parent_fd = open_relative_parent(root_fd, relative_path, basename, sizeof(basename));
    close(root_fd);
    if (parent_fd < 0) return make_reply(false, "file path is invalid, missing, or traverses a symlink");
    int file_fd = openat(parent_fd, basename, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    int saved_errno = errno;
    close(parent_fd);
    if (file_fd < 0) { errno = saved_errno; return make_reply(false, "cannot open file (symlinks are not allowed)"); }

    struct stat st;
    if (fstat(file_fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
        close(file_fd);
        return make_reply(false, "only regular files can be streamed");
    }
    if (requested_offset > (int64_t)st.st_size) {
        close(file_fd);
        return make_reply(false, "offset is past end of file");
    }

    int64_t file_size = (int64_t)st.st_size;
    size_t remaining = (size_t)(file_size - requested_offset);
    size_t wanted = (size_t)requested_limit;
    if (wanted > remaining) wanted = remaining;
    size_t read_capacity = wanted;
    if (wanted < remaining && read_capacity <= SIZE_MAX - 4) read_capacity += 4;
    unsigned char *buffer = malloc(read_capacity + 1);
    if (!buffer) { close(file_fd); return make_reply(false, "out of memory reading file chunk"); }

    size_t used = 0;
    while (used < read_capacity) {
        ssize_t n = pread(file_fd, buffer + used, read_capacity - used,
                          (off_t)(requested_offset + (int64_t)used));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
            free(buffer); close(file_fd);
            return make_reply(false, "file read failed");
        }
        if (n == 0) break;
        used += (size_t)n;
    }
    close(file_fd);

    size_t content_length = wanted;
    if (content_length > used) content_length = used;
    if ((int64_t)content_length < file_size - requested_offset) {
        size_t last_newline = SIZE_MAX;
        for (size_t i = 0; i < content_length; ++i)
            if (buffer[i] == '\n') last_newline = i;
        if (last_newline != SIZE_MAX) {
            content_length = last_newline + 1;
        } else {
            /* If this is a very long line, stop before a UTF-8 continuation
             * byte; the following request resumes at that code point. */
            while (content_length > 0 && content_length < used &&
                   (buffer[content_length] & 0xc0U) == 0x80U)
                --content_length;
        }
    }
    if (content_length == 0 && wanted > 0 && used > 0) {
        /* A valid UTF-8 code point cannot exceed four bytes. This fallback
         * prevents a zero-progress loop on unusual files while keeping JSON
         * strings valid. */
        content_length = wanted < used ? wanted : used;
        while (content_length > 0 && !valid_utf8(buffer, content_length)) --content_length;
    }
    if ((content_length > 0 && memchr(buffer, '\0', content_length)) ||
        !valid_utf8(buffer, content_length)) {
        free(buffer);
        return make_reply(false, "file chunk is binary or is not valid UTF-8 text");
    }
    buffer[content_length] = '\0';
    int64_t next_offset = requested_offset + (int64_t)content_length;
    json_object *out = make_reply(true, NULL);
    if (out) {
        json_add_string(out, "path", relative_path);
        json_object_object_add(out, "content", json_object_new_string_len((const char *)buffer, (int)content_length));
        json_object_object_add(out, "size", json_object_new_int64(file_size));
        json_object_object_add(out, "offset", json_object_new_int64(requested_offset));
        json_object_object_add(out, "next_offset", json_object_new_int64(next_offset));
        json_object_object_add(out, "eof", json_object_new_boolean(next_offset >= file_size));
    }
    free(buffer);
    return out;
}

/* Binary-safe bounded read for remote artifact transfer (contract v1 section 8).
 * Memory use is bounded by `limit` (<= 1 MiB) plus its base64 encoding. */
static json_object *workspace_read_bytes_reply(Runtime *rt, const char *task_id,
                                               const char *relative_path,
                                               int64_t requested_offset, size_t requested_limit) {
    if (requested_offset < 0) return make_reply(false, "offset must be non-negative");
    if (requested_limit == 0 || requested_limit > AO_ARTIFACT_READ_MAX)
        return make_reply(false, "limit must be between 1 and 1048576 bytes");

    char error[512] = {0};
    int root_fd = open_task_workspace(rt, task_id, error, sizeof(error));
    if (root_fd < 0) return make_reply(false, error[0] ? error : "cannot open workspace");
    char basename[NAME_MAX + 1];
    int parent_fd = open_relative_parent(root_fd, relative_path, basename, sizeof(basename));
    close(root_fd);
    if (parent_fd < 0) return make_reply(false, "file path is invalid, missing, or traverses a symlink");
    /* O_NONBLOCK: opening a FIFO must not block the connection thread; it is rejected below. */
    int file_fd = openat(parent_fd, basename, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY);
    int saved_errno = errno;
    close(parent_fd);
    if (file_fd < 0) { errno = saved_errno; return make_reply(false, "cannot open file (symlinks are not allowed)"); }

    struct stat st;
    if (fstat(file_fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
        close(file_fd);
        return make_reply(false, "only regular files can be read");
    }
    int64_t file_size = (int64_t)st.st_size;
    if (requested_offset > file_size) {
        close(file_fd);
        return make_reply(false, "offset is past end of file");
    }
    uint64_t remaining = (uint64_t)(file_size - requested_offset);
    size_t wanted = remaining < (uint64_t)requested_limit ? (size_t)remaining : requested_limit;
    unsigned char *buffer = malloc(wanted ? wanted : 1U);
    if (!buffer) { close(file_fd); return make_reply(false, "out of memory reading file bytes"); }
    size_t used = 0;
    while (used < wanted) {
        ssize_t n = pread(file_fd, buffer + used, wanted - used, (off_t)(requested_offset + (int64_t)used));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) { free(buffer); close(file_fd); return make_reply(false, "file read failed"); }
        if (n == 0) break; /* file shrank concurrently; report what was read */
        used += (size_t)n;
    }
    close(file_fd);

    size_t encoded_length = 0;
    char *encoded = artifact_base64_encode(buffer, used, &encoded_length);
    free(buffer);
    if (!encoded || encoded_length > (size_t)INT_MAX) { free(encoded); return make_reply(false, "out of memory encoding file bytes"); }
    int64_t next_offset = requested_offset + (int64_t)used;
    json_object *out = make_reply(true, NULL);
    if (out) {
        json_add_string(out, "path", relative_path);
        json_object_object_add(out, "data_b64", json_object_new_string_len(encoded, (int)encoded_length));
        json_object_object_add(out, "offset", json_object_new_int64(requested_offset));
        json_object_object_add(out, "next_offset", json_object_new_int64(next_offset));
        json_object_object_add(out, "size", json_object_new_int64(file_size));
        json_object_object_add(out, "eof", json_object_new_boolean(next_offset >= file_size || used < wanted));
    }
    free(encoded);
    return out;
}

static json_object *artifact_list_reply(Runtime *rt, const char *task_id) {
    char error[512] = {0};
    int root_fd = open_task_workspace(rt, task_id, error, sizeof(error));
    if (root_fd < 0) return make_reply(false, error[0] ? error : "cannot open workspace");
    json_object *out = artifact_list_json(root_fd, error, sizeof(error));
    close(root_fd);
    if (!out) return make_reply(false, error[0] ? error : "could not list task artifacts");
    return out;
}

static int write_all_fd(int fd, const char *data, size_t size) {
    size_t offset = 0;
    while (offset < size) {
        ssize_t written = write(fd, data + offset, size - offset);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) return -1;
        offset += (size_t)written;
    }
    return 0;
}

static json_object *workspace_write_reply(Runtime *rt, const char *task_id, const char *relative_path,
                                          const char *content, size_t content_size) {
    if (content_size > AO_WORKSPACE_FILE_MAX) return make_reply(false, "file content exceeds 1 MiB");
    if (memchr(content, '\0', content_size) || !valid_utf8((const unsigned char *)content, content_size))
        return make_reply(false, "file content must be valid UTF-8 text without NUL bytes");
    char error[512] = {0};
    int root_fd = open_task_workspace(rt, task_id, error, sizeof(error));
    if (root_fd < 0) return make_reply(false, error[0] ? error : "cannot open workspace");
    char basename[NAME_MAX + 1];
    int parent_fd = open_relative_parent(root_fd, relative_path, basename, sizeof(basename));
    close(root_fd);
    if (parent_fd < 0) return make_reply(false, "file path is invalid or parent directory does not exist");
    struct stat existing;
    if (fstatat(parent_fd, basename, &existing, AT_SYMLINK_NOFOLLOW) == 0) {
        if (S_ISLNK(existing.st_mode) || !S_ISREG(existing.st_mode)) { close(parent_fd); return make_reply(false, "only regular files may be overwritten"); }
    } else if (errno != ENOENT) { close(parent_fd); return make_reply(false, "cannot inspect destination file"); }
    char temporary[NAME_MAX + 1];
    int fd = -1;
    for (unsigned attempt = 0; attempt < 32; ++attempt) {
        (void)snprintf(temporary, sizeof(temporary), ".asgend-write-%ld-%u-%u", (long)getpid(), (unsigned)time(NULL), attempt);
        fd = openat(parent_fd, temporary, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd >= 0 || errno != EEXIST) break;
    }
    if (fd < 0) { close(parent_fd); return make_reply(false, "cannot create temporary file for safe save"); }
    int rc = fchmod(fd, 0600);
    if (rc == 0) rc = write_all_fd(fd, content, content_size);
    if (rc == 0 && fsync(fd) != 0) rc = -1;
    int saved_errno = errno;
    if (close(fd) != 0 && rc == 0) { rc = -1; saved_errno = errno; }
    if (rc == 0 && renameat(parent_fd, temporary, parent_fd, basename) != 0) { rc = -1; saved_errno = errno; }
    if (rc == 0 && fsync(parent_fd) != 0) { rc = -1; saved_errno = errno; }
    if (rc != 0) (void)unlinkat(parent_fd, temporary, 0);
    close(parent_fd);
    if (rc != 0) { errno = saved_errno; return make_reply(false, "safe file save failed"); }
    json_object *out = make_reply(true, NULL);
    if (out) {
        json_add_string(out, "path", relative_path);
        json_object_object_add(out, "size", json_object_new_int64((int64_t)content_size));
    }
    return out;
}

static bool request_string_length(json_object *request, const char *key,
                                  const char **value, size_t *length) {
    json_object *entry = NULL;
    if (!json_object_object_get_ex(request, key, &entry) || !entry || json_object_get_type(entry) != json_type_string) return false;
    const char *s = json_object_get_string(entry);
    int n = json_object_get_string_len(entry);
    if (!s || n < 0 || (size_t)n != strlen(s)) return false; /* reject embedded NUL */
    if (value) *value = s;
    if (length) *length = (size_t)n;
    return true;
}

static bool constant_time_equal(const char *a, const char *b) {
    if (!a || !b) return false;
    size_t na = strlen(a), nb = strlen(b), n = na > nb ? na : nb;
    unsigned char diff = (unsigned char)(na ^ nb);
    for (size_t i = 0; i < n; ++i) {
        unsigned char ca = i < na ? (unsigned char)a[i] : 0;
        unsigned char cb = i < nb ? (unsigned char)b[i] : 0;
        diff |= (unsigned char)(ca ^ cb);
    }
    return diff == 0;
}

static void plan_revision_bump(Runtime *rt) {
    if (!rt || !rt->plan_sync_initialized) return;
    pthread_mutex_lock(&rt->plan_mutex);
    /* Keep the wire representation within signed JSON int64 range. */
    rt->plan_revision = rt->plan_revision >= (uint64_t)INT64_MAX ? 1U : rt->plan_revision + 1U;
    pthread_cond_broadcast(&rt->plan_cond);
    pthread_mutex_unlock(&rt->plan_mutex);
}

static json_object *plan_wait_reply(Runtime *rt, json_object *request) {
    json_object *revision_value = NULL, *timeout_value = NULL;
    int64_t observed_revision = 0;
    int timeout_ms = 15000;
    if (json_object_object_get_ex(request, "revision", &revision_value)) {
        if (!revision_value || json_object_get_type(revision_value) != json_type_int ||
            json_object_get_int64(revision_value) < 0)
            return make_reply(false, "revision must be a non-negative integer");
        observed_revision = json_object_get_int64(revision_value);
    }
    if (json_object_object_get_ex(request, "timeout_ms", &timeout_value)) {
        if (!timeout_value || json_object_get_type(timeout_value) != json_type_int)
            return make_reply(false, "timeout_ms must be an integer");
        int64_t requested_timeout = json_object_get_int64(timeout_value);
        if (requested_timeout < 0 || requested_timeout > 30000)
            return make_reply(false, "timeout_ms must be between 0 and 30000");
        timeout_ms = (int)requested_timeout;
    }

    struct timespec deadline = {0};
    if (timeout_ms > 0) {
        if (clock_gettime(CLOCK_REALTIME, &deadline) != 0)
            return make_reply(false, "could not read system clock");
        deadline.tv_sec += timeout_ms / 1000;
        deadline.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
        if (deadline.tv_nsec >= 1000000000L) {
            ++deadline.tv_sec;
            deadline.tv_nsec -= 1000000000L;
        }
    }

    pthread_mutex_lock(&rt->plan_mutex);
    int wait_rc = 0;
    while (!rt->stopping && rt->plan_revision == (uint64_t)observed_revision && timeout_ms > 0) {
        wait_rc = pthread_cond_timedwait(&rt->plan_cond, &rt->plan_mutex, &deadline);
        if (wait_rc == ETIMEDOUT) break;
        if (wait_rc != 0) break;
    }
    uint64_t current_revision = rt->plan_revision;
    bool stopping = rt->stopping != 0;
    pthread_mutex_unlock(&rt->plan_mutex);
    if (wait_rc != 0 && wait_rc != ETIMEDOUT)
        return make_reply(false, "plan notification wait failed");

    json_object *out = make_reply(true, NULL);
    json_object_object_add(out, "revision", json_object_new_int64((int64_t)current_revision));
    json_object_object_add(out, "changed", json_object_new_boolean(current_revision != (uint64_t)observed_revision));
    json_object_object_add(out, "stopping", json_object_new_boolean(stopping));
    return out;
}

/* Validate and enqueue a task request (submit and asgend.dispatch). */
static json_object *submit_task(Runtime *rt, json_object *request) {
    const char *task = NULL, *session_id = NULL, *idem = NULL;
    int priority = 5;
    if (json_get_string(request, "task", &task) != 0 && json_get_string(request, "prompt", &task) != 0)
        return make_reply(false, "task is required and must be a string");
    if (!task || !*task) return make_reply(false, "task must not be empty");
    if (strlen(task) > 100000) return make_reply(false, "task exceeds 100000 bytes");
    (void)json_get_string(request, "session_id", &session_id);
    (void)json_get_string(request, "idempotency_key", &idem);
    if (session_id && strlen(session_id) > 128) return make_reply(false, "session_id exceeds 128 bytes");
    if (idem && strlen(idem) > 128) return make_reply(false, "idempotency_key exceeds 128 bytes");
    json_object *priority_obj = NULL;
    if (json_object_object_get_ex(request, "priority", &priority_obj)) {
        if (!priority_obj || json_object_get_type(priority_obj) != json_type_int) return make_reply(false, "priority must be an integer in 0..9");
        priority = json_object_get_int(priority_obj);
        if (priority < 0 || priority > 9) return make_reply(false, "priority must be an integer in 0..9");
    }
    /* Do not persist transport credentials inside the durable task payload. */
    json_object_object_del(request, "auth_token");
    char *raw = NULL;
    if (json_to_string(request, &raw) != 0) return make_reply(false, "could not serialize submitted task");
    char task_id[AO_MAX_ID]; bool duplicate = false; char db_err[512] = {0};
    int rc = db_enqueue(rt, raw, session_id, idem, priority, task_id, sizeof(task_id), &duplicate, db_err, sizeof(db_err));
    free(raw);
    if (rc == -2) {
        json_object *out = make_reply(false, "task queue is full");
        json_object_object_add(out, "retryable", json_object_new_boolean(true));
        return out;
    }
    if (rc != 0) return make_reply(false, db_err[0] ? db_err : "could not enqueue task");
    if (!duplicate) {
        char workspace_path[AO_MAX_PATH] = {0};
        json_object *workspace_payload = json_object_new_object();
        if (db_task_workspace_path(rt, task_id, workspace_path, sizeof(workspace_path)) == 0) {
            json_add_string(workspace_payload, "workspace_path", workspace_path);
            (void)db_append_task_event(rt, task_id, "task_workspace_created", "orchestrator",
                                       "A private working directory was created for this task.", workspace_payload);
        }
        if (workspace_payload) json_object_put(workspace_payload);
        (void)db_append_task_event(rt, task_id, "task_created", "user", task, NULL);
        pthread_mutex_lock(&rt->queue_mutex); pthread_cond_signal(&rt->queue_cond); pthread_mutex_unlock(&rt->queue_mutex);
    }
    json_object *out = make_reply(true, NULL);
    json_object_object_add(out, "accepted", json_object_new_boolean(true));
    json_add_string(out, "task_id", task_id);
    json_add_string(out, "status", duplicate ? "existing" : "queued");
    json_object_object_add(out, "duplicate", json_object_new_boolean(duplicate));
    json_object_object_add(out, "priority", json_object_new_int(priority));
    return out;
}

static bool valid_subagent_id(const char *id) {
    size_t n = id ? strlen(id) : 0;
    if (n == 0 || n > 128) return false;
    for (const char *p = id; *p; ++p)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '_' || *p == '-' || *p == '.'))
            return false;
    return true;
}

/* asgend.dispatch (spec §5.4): {subagent_id, task, contract{inputs, outputs,
   acceptance, constraints}}. The orchestrator chooses profile, model and
   resources and runs the agent; the call waits for the result (up to
   timeout_seconds) and returns {solved, result, compaction}. A task that is
   still running or waiting for an answer is returned with its task_id. */
static json_object *dispatch_task(Runtime *rt, json_object *request) {
    const char *subagent_id = NULL, *task = NULL;
    if (json_get_string(request, "subagent_id", &subagent_id) != 0 || !valid_subagent_id(subagent_id))
        return make_reply(false, "subagent_id is required: 1..128 characters of letters, digits, '_', '-' or '.'");
    if (json_get_string(request, "task", &task) != 0 || !task || !*task) return make_reply(false, "task is required and must be a string");
    json_object *contract = NULL;
    char why[256] = {0};
    if (json_object_object_get_ex(request, "contract", &contract) && !contract_valid(contract, why, sizeof(why)))
        return make_reply(false, why);
    int timeout = 600;
    json_object *timeout_obj = NULL;
    if (json_object_object_get_ex(request, "timeout_seconds", &timeout_obj)) {
        if (!json_object_is_type(timeout_obj, json_type_int) || json_object_get_int(timeout_obj) < 0 || json_object_get_int(timeout_obj) > 3600)
            return make_reply(false, "timeout_seconds must be an integer in 0..3600");
        timeout = json_object_get_int(timeout_obj);
    }
    json_object *queued = json_object_new_object(), *dispatch = json_object_new_object();
    if (!queued || !dispatch) { json_object_put(queued); json_object_put(dispatch); return make_reply(false, "out of memory"); }
    json_object_object_add(queued, "task", json_object_new_string(task));
    json_object_object_add(dispatch, "subagent_id", json_object_new_string(subagent_id));
    json_object_object_add(dispatch, "contract", contract_normalize(contract));
    json_object_object_add(queued, "dispatch", dispatch);
    const char *copy[] = {"session_id", "priority", "idempotency_key"};
    for (size_t i = 0; i < 3; ++i) {
        json_object *value = NULL;
        if (json_object_object_get_ex(request, copy[i], &value)) json_object_object_add(queued, copy[i], json_object_get(value));
    }
    json_object *accepted = submit_task(rt, queued);
    json_object_put(queued);
    json_object *ok = NULL;
    if (!json_object_object_get_ex(accepted, "ok", &ok) || !json_object_get_boolean(ok)) return accepted;
    char task_id[AO_MAX_ID];
    (void)snprintf(task_id, sizeof(task_id), "%s", json_object_get_string(json_object_object_get(accepted, "task_id")));
    json_object_put(accepted);

    json_object *out = make_reply(true, NULL);
    json_add_string(out, "task_id", task_id);
    json_add_string(out, "subagent_id", subagent_id);
    for (int waited_ms = 0;; waited_ms += 100) {
        char db_err[256] = {0};
        json_object *state = db_task_status(rt, task_id, db_err, sizeof(db_err));
        const char *status = state ? json_object_get_string(json_object_object_get(state, "status")) : NULL;
        bool done = status && (!strcmp(status, "completed") || !strcmp(status, "completed_without_model") ||
                               !strcmp(status, "failed") || !strcmp(status, "cancelled") || !strcmp(status, "waiting_input"));
        if (done || waited_ms >= timeout * 1000 || rt->stopping) {
            json_add_string(out, "status", status ? status : "unknown");
            json_object_object_add(out, "timed_out", json_object_new_boolean(!done));
            json_object *result = state ? json_object_object_get(state, "result") : NULL;
            json_object *rows = json_object_object_get(result, "agent_results");
            json_object *row = json_object_is_type(rows, json_type_array) && json_object_array_length(rows)
                             ? json_object_array_get_idx(rows, 0) : NULL;
            const char *keys[] = {"solved", "result", "compaction"};
            for (size_t i = 0; row && i < 3; ++i)
                json_object_object_add(out, keys[i], json_object_get(json_object_object_get(row, keys[i])));
            if (result) {
                json_object_object_add(out, "profile", json_object_get(json_object_object_get(result, "profile")));
                json_object *question = json_object_object_get(result, "question");
                if (question) json_object_object_add(out, "question", json_object_get(question));
            }
            json_object *error = state ? json_object_object_get(state, "error") : NULL;
            if (error && json_object_is_type(error, json_type_string)) json_object_object_add(out, "error", json_object_get(error));
            json_object_put(state);
            return out;
        }
        json_object_put(state);
        struct timespec pause = {.tv_sec = 0, .tv_nsec = 100000000L};
        (void)nanosleep(&pause, NULL);
    }
}

static json_object *server_execute(Runtime *rt, json_object *request);

static json_object *server_handle_request(Runtime *rt, json_object *request) {
    if (!request || json_object_get_type(request) != json_type_object) return make_reply(false, "request must be a JSON object");
    const char *token = NULL;
    (void)json_get_string(request, "auth_token", &token);
    if (rt->config.auth_token[0] && (!token || !constant_time_equal(token, rt->config.auth_token)))
        return make_reply(false, "unauthorized");
    return server_execute(rt, request);
}

/* An authorized request: the owner's, or a Connector's after its permission check. */
static json_object *server_execute(Runtime *rt, json_object *request) {
    if (!request || json_object_get_type(request) != json_type_object) return make_reply(false, "request must be a JSON object");
    const char *op = NULL;
    if (json_get_string(request, "op", &op) != 0) return make_reply(false, "op is required");
    if (strcmp(op, "status") == 0 || strcmp(op, "events") == 0 ||
        strcmp(op, "cancel") == 0 || strcmp(op, "answer") == 0 ||
        strcmp(op, "retry_task") == 0 ||
        strcmp(op, "workspace_list") == 0 || strcmp(op, "workspace_read") == 0 || strcmp(op, "workspace_write") == 0 ||
        strcmp(op, "workspace_read_bytes") == 0 || strcmp(op, "artifact_list") == 0 ||
        (strcmp(op, "sandbox_status") != 0 && sandbox_handles(op))) {
        const char *requested_id = NULL;
        if (json_get_string(request, "task_id", &requested_id) != 0 || !requested_id || !*requested_id)
            return make_reply(false, "task_id is required");
        bool system_stream = !strcmp(op, "events") && !strcmp(requested_id, CONNECTOR_SYSTEM_TASK);
        char resolved_id[AO_MAX_ID], resolve_error[256] = {0};
        if (system_stream) goto resolved;   /* Connector events are not a task */
        int resolve_rc = db_resolve_task_id(rt, requested_id, resolved_id, sizeof(resolved_id), resolve_error, sizeof(resolve_error));
        if (resolve_rc != 0) return make_reply(false, resolve_error[0] ? resolve_error : "task ID lookup failed");
        json_object_object_add(request, "task_id", json_object_new_string(resolved_id));
    }
resolved:;
    json_object *connector_reply = connectors_handle_op(rt, op, request);
    if (connector_reply) return connector_reply;
    json_object *sandbox_reply = sandbox_handle_op(rt, op, request);
    if (sandbox_reply) return sandbox_reply;
    if (strcmp(op, "ping") == 0) {
        json_object *out = make_reply(true, NULL);
        json_add_string(out, "service", "agent-orchestrator-c");
        json_add_string(out, "version", AGEND_VERSION);
        return out;
    }
    if (strcmp(op, "plan_wait") == 0) return plan_wait_reply(rt, request);
    if (strcmp(op, "config_get") == 0) {
        char config_err[1024] = {0};
        json_object *config = config_editor_get(rt, config_err, sizeof(config_err));
        if (!config) return make_reply(false, config_err[0] ? config_err : "could not read configuration");
        return config;
    }
    if (strcmp(op, "config_save") == 0) {
        char config_err[1024] = {0};
        if (config_editor_save(rt, request, config_err, sizeof(config_err)) != 0)
            return make_reply(false, config_err[0] ? config_err : "configuration was rejected");
        json_object *out = make_reply(true, NULL);
        json_object_object_add(out, "restart_required", json_object_new_boolean(true));
        json_object_object_add(out, "message", json_object_new_string("Configuration files were saved. Restart the core to apply structural changes."));
        return out;
    }
    if (strcmp(op, "config_update_settings") == 0) {
        char config_err[1024] = {0};
        if (config_editor_update_settings(rt, request, config_err, sizeof(config_err)) != 0)
            return make_reply(false, config_err[0] ? config_err : "settings update was rejected");
        json_object *out = make_reply(true, NULL);
        json_object_object_add(out, "restart_required", json_object_new_boolean(true));
        json_object_object_add(out, "message", json_object_new_string("Allowed settings were saved atomically. Restart the core to apply changes."));
        return out;
    }
    if (strcmp(op, "models") == 0) {
        json_object *out = make_reply(true, NULL);
        json_object *models = models_status_json(rt);
        json_object *resources = models_resource_snapshot_json(rt);
        if (models) json_object_object_add(out, "model_status", models);
        if (resources) json_object_object_add(out, "resources", resources);
        return out;
    }
    if (strcmp(op, "resources") == 0) {
        json_object *resources = resources_status_json(rt);
        if (!resources) return make_reply(false, "could not read resource catalog");
        return resources;
    }
    if (strcmp(op, "mcp_status") == 0) {
        json_object *out = make_reply(true, NULL);
        json_object *servers = json_object_new_array();
        if (!out || !servers) {
            if (out) json_object_put(out);
            if (servers) json_object_put(servers);
            return make_reply(false, "could not allocate MCP status response");
        }
        for (size_t i = 0; i < rt->mcp_server_count; ++i) {
            const MCPServer *server = &rt->mcp_servers[i];
            bool running = atomic_load_explicit(&server->started, memory_order_acquire);
            json_object *entry = json_object_new_object();
            if (!entry) continue;
            json_add_string(entry, "name", server->config.name);
            json_add_string(entry, "transport", server->config.transport);
            json_add_string(entry, "status", running ? "running" :
                            (server->config.command[0] || server->config.url[0] ? "stopped" : "disabled"));
            json_object_object_add(entry, "connected", json_object_new_boolean(running));
            json_add_string(entry, "health", running ? "alive" : "dead");
            json_add_string(entry, "protocol_version", server->protocol_version);
            json_object_object_add(entry, "stateless", json_object_new_boolean(server->stateless_protocol));
            json_object_object_add(entry, "listening", json_object_new_boolean(atomic_load(&server->listening)));
            size_t functions = 0, total = mcp_function_count(rt);
            for (size_t t = 0; t < total; ++t)
                if (rt->mcp_tools[t].server_index == i && rt->mcp_tools[t].kind == AO_MCP_TOOL_CALL && mcp_function_live(&rt->mcp_tools[t])) ++functions;
            json_object_object_add(entry, "functions", json_object_new_int64((int64_t)functions));
            json_object_object_add(entry, "list_changes", json_object_new_int64(atomic_load(&server->list_changes)));
            json_object_object_add(entry, "resource_updates", json_object_new_int64(atomic_load(&server->resource_updates)));
            json_object_object_add(entry, "restarts", json_object_new_int64(atomic_load(&server->restarts)));
            json_object *capabilities = json_object_new_object();
            json_object_object_add(capabilities, "tools", json_object_new_boolean(server->supports_tools));
            json_object_object_add(capabilities, "resources", json_object_new_boolean(server->supports_resources));
            json_object_object_add(capabilities, "prompts", json_object_new_boolean(server->supports_prompts));
            json_object_object_add(capabilities, "completions", json_object_new_boolean(server->supports_completions));
            json_object_object_add(entry, "capabilities", capabilities);
            if (server->last_error[0]) json_add_string(entry, "last_error", server->last_error);
            json_object *oauth = mcp_oauth_status(server);
            if (oauth) json_object_object_add(entry, "oauth", oauth);
            json_object_array_add(servers, entry);
        }
        json_object_object_add(out, "servers", servers);
        return out;
    }
    if (strcmp(op, "mcp_authorize") == 0) {
        const char *name = NULL;
        if (json_get_string(request, "server", &name) != 0 || !name || !*name) return make_reply(false, "server is required");
        char auth_err[512] = {0};
        json_object *flow = mcp_oauth_authorize(rt, name, auth_err, sizeof(auth_err));
        if (!flow) return make_reply(false, auth_err[0] ? auth_err : "authorization could not start");
        json_object *out = make_reply(true, NULL);
        json_object_object_foreach(flow, key, value) json_object_object_add(out, key, json_object_get(value));
        json_object_put(flow);
        return out;
    }
    if (strcmp(op, "mcp_elicitations") == 0) {
        const char *task_id = NULL;
        (void)json_get_string(request, "task_id", &task_id);
        json_object *out = make_reply(true, NULL);
        json_object_object_add(out, "elicitations", mcp_elicitations_pending(task_id));
        return out;
    }
    if (strcmp(op, "mcp_elicitation_respond") == 0) {
        const char *id = NULL, *action = NULL;
        if (json_get_string(request, "elicitation_id", &id) != 0) return make_reply(false, "elicitation_id is required");
        if (json_get_string(request, "action", &action) != 0) return make_reply(false, "action is required");
        char elicit_err[256] = {0};
        if (mcp_elicitation_respond(id, action, json_object_object_get(request, "content"), elicit_err, sizeof(elicit_err)) != 0)
            return make_reply(false, elicit_err);
        return make_reply(true, NULL);
    }
    if (strcmp(op, "lsp_diagnostics") == 0) {
        const char *file_path = NULL;
        if (json_get_string(request, "file_path", &file_path) != 0 || !file_path || !*file_path)
            return make_reply(false, "file_path is required");
        char lsp_err[1024] = {0};
        char *diagnostics = lsp_run_diagnostics(rt, file_path, lsp_err, sizeof(lsp_err));
        if (!diagnostics) return make_reply(false, lsp_err[0] ? lsp_err : "LSP diagnostics failed");
        json_object *out = make_reply(true, NULL);
        json_add_string(out, "diagnostics", diagnostics);
        free(diagnostics);
        return out;
    }
    if (strcmp(op, "model_enable") == 0 || strcmp(op, "model_disable") == 0 ||
        strcmp(op, "model_start") == 0 || strcmp(op, "model_stop") == 0) {
        const char *model_id = NULL, *kind = NULL;
        if (json_get_string(request, "model_id", &model_id) != 0 || !*model_id)
            return make_reply(false, "model_id is required");
        (void)json_get_string(request, "kind", &kind);
        bool decision = kind && strcmp(kind, "decision") == 0;
        if (kind && strcmp(kind, "decision") != 0 && strcmp(kind, "llm") != 0)
            return make_reply(false, "kind must be llm or decision");
        char model_err[1024] = {0};
        int rc = 0;
        if (strcmp(op, "model_enable") == 0) rc = model_set_enabled(rt, model_id, decision, true, model_err, sizeof(model_err));
        else if (strcmp(op, "model_disable") == 0) rc = model_set_enabled(rt, model_id, decision, false, model_err, sizeof(model_err));
        else if (strcmp(op, "model_start") == 0) rc = model_start(rt, model_id, decision, model_err, sizeof(model_err));
        else rc = model_stop(rt, model_id, decision, model_err, sizeof(model_err));
        if (rc != 0) return make_reply(false, model_err[0] ? model_err : "model operation failed");
        json_object *out = make_reply(true, NULL);
        json_object *models = models_status_json(rt);
        if (models) json_object_object_add(out, "model_status", models);
        return out;
    }
    if (strcmp(op, "health") == 0) {
        char db_err[512] = {0};
        json_object *queue = db_queue_health(rt, db_err, sizeof(db_err));
        if (!queue) return make_reply(false, db_err[0] ? db_err : "could not read queue health");
        json_object *out = make_reply(true, NULL);
        json_object_object_add(out, "tasks_by_status", queue);
        pthread_mutex_lock(&rt->connections_mutex);
        int active_connections = rt->active_connections;
        pthread_mutex_unlock(&rt->connections_mutex);
        json_object_object_add(out, "active_connections", json_object_new_int(active_connections));
        json_object_object_add(out, "workers", json_object_new_int(rt->worker_count));
        json_object_object_add(out, "ui_mode", json_object_new_string(rt->config.ui_mode));
        json_object_object_add(out, "protocol", json_object_new_string("jsonrpc-2.0"));
        json_object_object_add(out, "draining", json_object_new_boolean(rt->stopping != 0));
        json_object_object_add(out, "priority_aging_seconds", json_object_new_int(rt->config.priority_aging_seconds));
        json_object *resources = models_resource_snapshot_json(rt);
        if (resources) json_object_object_add(out, "resources", resources);
        json_object_object_add(out, "unix_socket_enabled", json_object_new_boolean(rt->config.unix_socket_enabled));
        json_object_object_add(out, "ui_enabled", json_object_new_boolean(rt->config.ui_enabled));
        json_object_object_add(out, "model_status", models_status_json(rt));
        return out;
    }
    if (strcmp(op, "plan_list") == 0 || strcmp(op, "plan_add") == 0 ||
        strcmp(op, "plan_update") == 0 || strcmp(op, "plan_delete") == 0) {
        const char *scope_arg = NULL, *task_arg = NULL;
        (void)json_get_string(request, "scope_id", &scope_arg);
        (void)json_get_string(request, "task_id", &task_arg);
        const char *scope_source = scope_arg && *scope_arg ? scope_arg : (task_arg && *task_arg ? task_arg : "global");
        char scope[AO_MAX_ID] = "global", scope_err[256] = {0};
        if (strcmp(scope_source, "global") != 0) {
            if (db_resolve_task_id(rt, scope_source, scope, sizeof(scope), scope_err, sizeof(scope_err)) != 0)
                return make_reply(false, scope_err[0] ? scope_err : "unknown plan scope");
        }
        if (strcmp(op, "plan_list") == 0) {
            const char *kind = NULL; (void)json_get_string(request, "kind", &kind);
            json_object *items = db_plan_list(rt, scope, kind, scope_err, sizeof(scope_err));
            if (!items) return make_reply(false, scope_err[0] ? scope_err : "could not read plan items");
            json_object *out = make_reply(true, NULL);
            json_add_string(out, "scope_id", scope);
            json_object_object_add(out, "items", items);
            return out;
        }
        if (strcmp(op, "plan_add") == 0) {
            const char *kind = NULL, *title = NULL, *description = NULL;
            if (json_get_string(request, "kind", &kind) != 0 || json_get_string(request, "title", &title) != 0)
                return make_reply(false, "kind and title are required");
            (void)json_get_string(request, "description", &description);
            int64_t item_id = 0;
            if (db_plan_add(rt, scope, kind, title, description, &item_id, scope_err, sizeof(scope_err)) != 0)
                return make_reply(false, scope_err[0] ? scope_err : "could not add plan item");
            plan_revision_bump(rt);
            json_object *out = make_reply(true, NULL);
            json_object_object_add(out, "item_id", json_object_new_int64(item_id));
            json_add_string(out, "scope_id", scope);
            return out;
        }
        json_object *id_value = NULL;
        if (!json_object_object_get_ex(request, "item_id", &id_value) || !id_value ||
            (json_object_get_type(id_value) != json_type_int && json_object_get_type(id_value) != json_type_string))
            return make_reply(false, "item_id is required");
        int64_t item_id = json_object_get_type(id_value) == json_type_int ? json_object_get_int64(id_value) : strtoll(json_object_get_string(id_value), NULL, 10);
        if (item_id <= 0) return make_reply(false, "item_id must be a positive integer");
        int action_rc;
        if (strcmp(op, "plan_update") == 0) {
            const char *title = NULL, *description = NULL, *status = NULL;
            (void)json_get_string(request, "title", &title);
            (void)json_get_string(request, "description", &description);
            (void)json_get_string(request, "status", &status);
            action_rc = db_plan_update(rt, scope, item_id, title, description, status, scope_err, sizeof(scope_err));
        } else {
            action_rc = db_plan_delete(rt, scope, item_id, scope_err, sizeof(scope_err));
        }
        if (action_rc != 0) return make_reply(false, scope_err[0] ? scope_err : "plan item update failed");
        plan_revision_bump(rt);
        json_object *out = make_reply(true, NULL);
        json_object_object_add(out, "item_id", json_object_new_int64(item_id));
        json_add_string(out, "scope_id", scope);
        return out;
    }
    if (strcmp(op, "workspace_list") == 0) {
        const char *task_id = NULL, *path = "";
        if (json_get_string(request, "task_id", &task_id) != 0 || !task_id || !*task_id)
            return make_reply(false, "task_id is required");
        (void)json_get_string(request, "path", &path);
        return workspace_list_reply(rt, task_id, path ? path : "");
    }
    if (strcmp(op, "workspace_read") == 0) {
        const char *task_id = NULL, *path = NULL;
        if (json_get_string(request, "task_id", &task_id) != 0 || !task_id || !*task_id)
            return make_reply(false, "task_id is required");
        if (json_get_string(request, "path", &path) != 0 || !path || !*path)
            return make_reply(false, "path is required");
        return workspace_read_reply(rt, task_id, path);
    }
    if (strcmp(op, "workspace_read_chunk") == 0) {
        const char *task_id = NULL, *path = NULL;
        int64_t offset = 0;
        int limit = 32768;
        json_object *value = NULL;
        if (json_get_string(request, "task_id", &task_id) != 0 || !task_id || !*task_id)
            return make_reply(false, "task_id is required");
        if (json_get_string(request, "path", &path) != 0 || !path || !*path)
            return make_reply(false, "path is required");
        if (json_object_object_get_ex(request, "offset", &value) && value) {
            if (json_object_get_type(value) != json_type_int)
                return make_reply(false, "offset must be an integer");
            offset = json_object_get_int64(value);
        }
        if (json_object_object_get_ex(request, "limit", &value) && value) {
            if (json_object_get_type(value) != json_type_int)
                return make_reply(false, "limit must be an integer");
            int64_t requested = json_object_get_int64(value);
            if (requested < 1 || requested > (int64_t)AO_WORKSPACE_READ_CHUNK_MAX)
                return make_reply(false, "limit must be between 1 and 65536 bytes");
            limit = (int)requested;
        }
        return workspace_read_chunk_reply(rt, task_id, path, offset, limit);
    }
    if (strcmp(op, "workspace_read_bytes") == 0) {
        const char *task_id = NULL, *path = NULL;
        size_t path_length = 0;
        int64_t offset = 0;
        size_t limit = AO_ARTIFACT_READ_DEFAULT;
        json_object *value = NULL;
        if (json_get_string(request, "task_id", &task_id) != 0 || !task_id || !*task_id)
            return make_reply(false, "task_id is required");
        if (!json_object_object_get_ex(request, "path", &value) || !value)
            return make_reply(false, "path is required");
        /* Reject embedded NUL explicitly: a truncated C string could name another file. */
        if (!request_string_length(request, "path", &path, &path_length))
            return make_reply(false, "path must be a string without embedded NUL bytes");
        if (path_length == 0) return make_reply(false, "path is required");
        if (json_object_object_get_ex(request, "offset", &value) && value) {
            if (json_object_get_type(value) != json_type_int)
                return make_reply(false, "offset must be an integer");
            offset = json_object_get_int64(value);
        }
        if (json_object_object_get_ex(request, "limit", &value) && value) {
            if (json_object_get_type(value) != json_type_int)
                return make_reply(false, "limit must be an integer");
            int64_t requested = json_object_get_int64(value);
            if (requested < 1 || requested > (int64_t)AO_ARTIFACT_READ_MAX)
                return make_reply(false, "limit must be between 1 and 1048576 bytes");
            limit = (size_t)requested;
        }
        return workspace_read_bytes_reply(rt, task_id, path, offset, limit);
    }
    if (strcmp(op, "artifact_list") == 0) {
        const char *task_id = NULL;
        if (json_get_string(request, "task_id", &task_id) != 0 || !task_id || !*task_id)
            return make_reply(false, "task_id is required");
        return artifact_list_reply(rt, task_id);
    }
    if (strcmp(op, "workspace_write") == 0) {
        const char *task_id = NULL, *path = NULL, *content = NULL;
        size_t content_size = 0;
        if (json_get_string(request, "task_id", &task_id) != 0 || !task_id || !*task_id)
            return make_reply(false, "task_id is required");
        if (json_get_string(request, "path", &path) != 0 || !path || !*path)
            return make_reply(false, "path is required");
        if (!request_string_length(request, "content", &content, &content_size))
            return make_reply(false, "content must be a string without embedded NUL bytes");
        /* a write is an action: checkpointed before and after, revertible */
        char action[32], summary[AO_MAX_PATH + 16];
        (void)snprintf(summary, sizeof(summary), "write %s", path);
        sandbox_agent_action_begin(rt, task_id, "workspace_write", summary, action);
        json_object *written = workspace_write_reply(rt, task_id, path, content, content_size);
        json_object *ok_value = NULL;
        bool ok = json_object_object_get_ex(written, "ok", &ok_value) && json_object_get_boolean(ok_value);
        sandbox_agent_action_end(rt, task_id, action, ok ? 0 : 1);
        if (action[0]) json_add_string(written, "action_id", action);
        return written;
    }
    if (strcmp(op, "submit") == 0) return submit_task(rt, request);
    if (strcmp(op, "dispatch") == 0) return dispatch_task(rt, request);
    if (strcmp(op, "status") == 0) {
        const char *task_id = NULL;
        if (json_get_string(request, "task_id", &task_id) != 0 || !*task_id) return make_reply(false, "task_id is required");
        char db_err[512] = {0};
        json_object *status = db_task_status(rt, task_id, db_err, sizeof(db_err));
        if (!status) return make_reply(false, "task not found");
        json_object_object_add(status, "ok", json_object_new_boolean(true));
        return status;
    }
    if (strcmp(op, "list_tasks") == 0) {
        int limit = 50;
        const char *status_filter = NULL;
        json_object *limit_obj = NULL;
        if (json_object_object_get_ex(request, "limit", &limit_obj) && limit_obj) {
            if (json_object_get_type(limit_obj) != json_type_int) return make_reply(false, "limit must be an integer");
            limit = json_object_get_int(limit_obj);
        }
        (void)json_get_string(request, "status", &status_filter);
        char db_err[512] = {0};
        json_object *tasks = db_list_tasks(rt, status_filter, limit, db_err, sizeof(db_err));
        if (!tasks) return make_reply(false, db_err[0] ? db_err : "could not list tasks");
        json_object *out = make_reply(true, NULL);
        json_object_object_add(out, "tasks", tasks);
        return out;
    }
    if (strcmp(op, "dead_letters") == 0) {
        int limit = 50;
        json_object *limit_obj = NULL;
        if (json_object_object_get_ex(request, "limit", &limit_obj) && limit_obj) {
            if (json_object_get_type(limit_obj) != json_type_int) return make_reply(false, "limit must be an integer");
            limit = json_object_get_int(limit_obj);
        }
        char db_err[512] = {0};
        json_object *tasks = db_list_tasks(rt, "failed", limit, db_err, sizeof(db_err));
        if (!tasks) return make_reply(false, db_err[0] ? db_err : "could not inspect dead letters");
        json_object *out = make_reply(true, NULL);
        json_object_object_add(out, "dead_letters", tasks);
        return out;
    }
    if (strcmp(op, "retry_task") == 0) {
        const char *task_id = NULL;
        if (json_get_string(request, "task_id", &task_id) != 0 || !task_id || !*task_id)
            return make_reply(false, "task_id is required");
        char db_err[512] = {0};
        int rc = db_retry_failed_task(rt, task_id, db_err, sizeof(db_err));
        if (rc < 0) return make_reply(false, db_err[0] ? db_err : "could not retry failed task");
        if (rc == 0) return make_reply(false, "task is not a failed dead letter");
        pthread_mutex_lock(&rt->queue_mutex);
        pthread_cond_signal(&rt->queue_cond);
        pthread_mutex_unlock(&rt->queue_mutex);
        json_object *out = make_reply(true, NULL);
        json_add_string(out, "task_id", task_id);
        json_add_string(out, "status", "queued");
        json_object_object_add(out, "additional_attempts", json_object_new_int(1));
        return out;
    }
    if (strcmp(op, "cancel") == 0) {
        const char *task_id = NULL;
        if (json_get_string(request, "task_id", &task_id) != 0 || !*task_id) return make_reply(false, "task_id is required");
        char db_err[512] = {0};
        int rc = db_cancel_task(rt, task_id, db_err, sizeof(db_err));
        if (rc < 0) return make_reply(false, db_err[0] ? db_err : "could not cancel task");
        if (rc == 0) {
            json_object *out = make_reply(false, "task does not exist or is already terminal");
            return out;
        }
        (void)db_append_task_event(rt, task_id, "task_cancel_requested", "user", "Cancellation requested.", NULL);
        json_object *out = make_reply(true, NULL);
        json_add_string(out, "task_id", task_id);
        json_add_string(out, "status", "cancellation_requested");
        return out;
    }
    if (strcmp(op, "events") == 0) {
        const char *task_id = NULL;
        if (json_get_string(request, "task_id", &task_id) != 0 || !*task_id) return make_reply(false, "task_id is required");
        int after_id = 0, limit = 100;
        json_object *value = NULL;
        if (json_object_object_get_ex(request, "after_id", &value) && value && json_object_get_type(value) == json_type_int) after_id = json_object_get_int(value);
        if (json_object_object_get_ex(request, "limit", &value) && value && json_object_get_type(value) == json_type_int) limit = json_object_get_int(value);
        char db_err[512] = {0};
        json_object *events = db_task_events(rt, task_id, after_id, limit, db_err, sizeof(db_err));
        if (!events) return make_reply(false, db_err[0] ? db_err : "could not list task events");
        json_object *out = make_reply(true, NULL);
        json_object_object_add(out, "events", events);
        return out;
    }
    if (strcmp(op, "answer") == 0) {
        const char *task_id = NULL, *answer = NULL, *option_id = NULL;
        if (json_get_string(request, "task_id", &task_id) != 0 || !*task_id) return make_reply(false, "task_id is required");
        if (json_get_string(request, "answer", &answer) != 0 || !*answer) return make_reply(false, "answer is required");
        (void)json_get_string(request, "option_id", &option_id);
        char db_err[512] = {0};
        if (db_answer_task(rt, task_id, answer, option_id, db_err, sizeof(db_err)) != 0)
            return make_reply(false, db_err[0] ? db_err : "could not answer task question");
        pthread_mutex_lock(&rt->queue_mutex); pthread_cond_signal(&rt->queue_cond); pthread_mutex_unlock(&rt->queue_mutex);
        json_object *out = make_reply(true, NULL);
        json_add_string(out, "task_id", task_id);
        json_add_string(out, "status", "queued");
        return out;
    }
    return make_reply(false, "unsupported op; use ping, health, submit, dispatch, status, list_tasks, events, answer, cancel, workspace operations, plan_list/plan_add/plan_update/plan_delete/plan_wait, config, models, resources, mcp_status, mcp_authorize, mcp_elicitations and mcp_elicitation_respond");
}

static void connection_release(Runtime *rt, int fd) {
    pthread_mutex_lock(&rt->connections_mutex);
    for (int i = 0; i < rt->active_connections; ++i) {
        if (rt->connection_fds[i] == fd) {
            rt->connection_fds[i] = rt->connection_fds[rt->active_connections - 1];
            rt->connection_fds[rt->active_connections - 1] = -1;
            --rt->active_connections;
            break;
        }
    }
    pthread_mutex_unlock(&rt->connections_mutex);
}

/* Wake request handlers blocked on partially or not-yet-read requests during
   shutdown. Keep descriptor ownership with connection_main(): shutdown() is
   only used to interrupt I/O, never to close a descriptor behind its owner. */
static void shutdown_active_connections(Runtime *rt) {
    if (!rt) return;
    pthread_mutex_lock(&rt->connections_mutex);
    for (int i = 0; i < rt->active_connections; ++i) {
        int fd = rt->connection_fds[i];
        if (fd >= 0) (void)shutdown(fd, SHUT_RDWR);
    }
    pthread_mutex_unlock(&rt->connections_mutex);
}


static void *connection_main(void *arg);

#define AO_HTTP_HEADER_MAX 16384U
#define AO_HTTP_BODY_MAX (256U * 1024U)

typedef struct {
    char *raw;
    size_t length;
    size_t header_length;
    size_t body_length;
    char method[8];
    char target[2048];
    char host[256];
    char token[512];
    bool has_content_length;
    bool transfer_encoding;
} HttpRequest;

static int send_http_response(int fd, int code, const char *reason, const char *content_type,
                              const char *body, size_t body_length, bool is_static) {
    char header[2048];
    int n = snprintf(header, sizeof(header),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "Connection: close\r\n"
        "X-Content-Type-Options: nosniff\r\n"
        "Referrer-Policy: no-referrer\r\n"
        "X-Frame-Options: DENY\r\n"
        "Cache-Control: %s\r\n"
        "Content-Security-Policy: default-src 'self'; script-src 'self'; style-src 'self'; img-src 'self' data: blob:; media-src 'self' blob:; frame-src 'self' blob:; connect-src 'self' http://127.0.0.1:8788 http://localhost:8788; base-uri 'none'; frame-ancestors 'none'; form-action 'self'\r\n"
        "\r\n", code, reason, content_type, body_length, is_static ? "public, max-age=60" : "no-store");
    if (n < 0 || (size_t)n >= sizeof(header)) return -1;
    if (send_all(fd, header, (size_t)n) != 0) return -1;
    return body_length ? send_all(fd, body, body_length) : 0;
}

/* Parse one header line "Name: value" (already NUL-terminated) into the request. */
static int http_parse_header(HttpRequest *request, char *line, bool *got_host, bool *got_token, bool *got_length) {
    char *value = strchr(line, ':');
    if (!value) return -1;
    *value++ = '\0';
    while (*value == ' ' || *value == '\t') ++value;
    char *end = value + strlen(value);
    while (end > value && (end[-1] == ' ' || end[-1] == '\t')) *--end = '\0';

    if (strcasecmp(line, "Host") == 0) {
        if (*got_host || string_copy(request->host, sizeof(request->host), value) != 0) return -1;
        *got_host = true;
    } else if (strcasecmp(line, "X-AO-Token") == 0) {
        if (*got_token || string_copy(request->token, sizeof(request->token), value) != 0) return -1;
        *got_token = true;
    } else if (strcasecmp(line, "Content-Length") == 0) {
        if (*got_length || !*value) return -1;
        char *parsed_end = NULL;
        errno = 0;
        unsigned long long length = strtoull(value, &parsed_end, 10);
        if (errno || !parsed_end || *parsed_end || length > AO_HTTP_BODY_MAX) return -2;
        request->body_length = (size_t)length;
        request->has_content_length = true;
        *got_length = true;
    } else if (strcasecmp(line, "Transfer-Encoding") == 0) {
        request->transfer_encoding = true;
    }
    return 0;
}

/* Parse the request line and headers stored in raw[0..header_end). */
static int http_parse_head(HttpRequest *request, size_t header_end) {
    request->header_length = header_end;
    request->raw[header_end] = '\0';
    char *line_end = strstr(request->raw, "\r\n");
    if (!line_end) return -1;
    *line_end = '\0';
    char version[16];
    if (sscanf(request->raw, "%7s %2047s %15s", request->method, request->target, version) != 3) return -1;
    if (strcmp(version, "HTTP/1.1") != 0 && strcmp(version, "HTTP/1.0") != 0) return -1;

    bool got_host = false, got_token = false, got_length = false;
    char *line = line_end + 2;
    char *head_end = request->raw + header_end;
    while (line < head_end) {
        char *next = strstr(line, "\r\n");
        if (!next) next = head_end;
        *next = '\0';
        int rc = http_parse_header(request, line, &got_host, &got_token, &got_length);
        if (rc != 0) return rc;
        line = next + 2;
    }
    if (!got_host || request->transfer_encoding) return -1;
    if (strcmp(request->method, "POST") == 0 && !request->has_content_length) return -1;
    return 0;
}

/* Read exactly one request: headers up to AO_HTTP_HEADER_MAX and a
   Content-Length body. Returns 0, -1 for malformed/timeout or -2 for too large.
   Pipelined or chunked requests are rejected to keep framing unambiguous. */
static int read_http_request(Runtime *rt, int fd, HttpRequest *request) {
    memset(request, 0, sizeof(*request));
    const size_t cap = AO_HTTP_HEADER_MAX + AO_HTTP_BODY_MAX + 1;
    request->raw = malloc(cap);
    if (!request->raw) return -1;
    struct timespec deadline;
    (void)clock_gettime(CLOCK_MONOTONIC, &deadline);
    deadline.tv_sec += rt->config.request_timeout_seconds;

    size_t used = 0, expected_total = 0;
    bool have_head = false;
    int rc = -1;
    while (!have_head || used < expected_total) {
        int left = milliseconds_left(&deadline);
        if (left <= 0) goto fail;
        struct pollfd pfd = {.fd = fd, .events = POLLIN};
        int ready = poll(&pfd, 1, left);
        if (ready < 0 && errno == EINTR) continue;
        if (ready <= 0 || (pfd.revents & (POLLERR | POLLNVAL))) goto fail;
        ssize_t got = recv(fd, request->raw + used, cap - used - 1, 0);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) goto fail;
        used += (size_t)got;
        request->raw[used] = '\0';
        if (!have_head) {
            const char *marker = memmem(request->raw, used, "\r\n\r\n", 4);
            if (!marker) {
                if (used > AO_HTTP_HEADER_MAX) { rc = -2; goto fail; }
                continue;
            }
            size_t header_end = (size_t)(marker - request->raw);
            if (header_end > AO_HTTP_HEADER_MAX) { rc = -2; goto fail; }
            int parsed = http_parse_head(request, header_end);
            if (parsed != 0) { rc = parsed; goto fail; }
            expected_total = header_end + 4 + request->body_length;
            if (expected_total > cap - 1) { rc = -2; goto fail; }
            have_head = true;
        }
        if (used > expected_total) goto fail;
    }
    request->length = used;
    return 0;
fail:
    free(request->raw);
    request->raw = NULL;
    return rc;
}

/* Read a regular, non-symlink UI asset of at most 1 MiB. */
static char *read_static_file(const char *directory, const char *name, size_t *length) {
    char path[AO_MAX_PATH];
    int n = snprintf(path, sizeof(path), "%s/%s", directory, name);
    if (n < 0 || (size_t)n >= sizeof(path)) return NULL;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return NULL;
    struct stat st;
    char *data = NULL;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 || st.st_size > 1024 * 1024) goto done;
    size_t size = (size_t)st.st_size;
    data = malloc(size + 1);
    if (!data) goto done;
    for (size_t offset = 0; offset < size;) {
        ssize_t got = read(fd, data + offset, size - offset);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) { free(data); data = NULL; goto done; }
        offset += (size_t)got;
    }
    data[size] = '\0';
    if (length) *length = size;
done:
    close(fd);
    return data;
}

static bool host_is_loopback_ui(const char *host, int port) {
    if (strcasecmp(host, "localhost") == 0 || strcmp(host, "127.0.0.1") == 0) return true;
    char expected[64];
    (void)snprintf(expected, sizeof(expected), "127.0.0.1:%d", port);
    if (strcmp(host, expected) == 0) return true;
    (void)snprintf(expected, sizeof(expected), "localhost:%d", port);
    return strcasecmp(host, expected) == 0;
}

static const char *http_reason_phrase(int status) {
    switch (status) {
        case 200: return "OK";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 409: return "Conflict";
        case 413: return "Payload Too Large";
        case 422: return "Unprocessable Content";
        case 429: return "Too Many Requests";
        case 503: return "Service Unavailable";
        default: return "Internal Server Error";
    }
}

static void http_reply_json(int fd, int status, json_object *obj) {
    const char *json = obj ? json_object_to_json_string_ext(obj, JSON_C_TO_STRING_PLAIN)
                           : "{\"ok\":false,\"error\":\"internal error\"}";
    (void)send_http_response(fd, status, http_reason_phrase(status),
                             "application/json; charset=utf-8", json, strlen(json), false);
}

static void http_reply_error(int fd, int status, const char *message) {
    json_object *reply = make_reply(false, message);
    http_reply_json(fd, status, reply);
    json_object_put(reply);
}

/* Reply with a JSON document produced by a handler, or a 500 envelope. */
static void http_reply_result(int fd, json_object *result, const char *failure) {
    if (!result) { http_reply_error(fd, 500, failure); return; }
    http_reply_json(fd, 200, result);
    json_object_put(result);
}

/* Map the RPC JSON error envelope to an HTTP status class. An absent or
   malformed success marker is treated as an internal error, never as 200. */
static int http_status_for_rpc_result(json_object *result) {
    static const struct { const char *needle; int status; } rules[] = {
        {"unauthorized", 401}, {"authentication required", 401},
        {"already terminal", 409}, {"not a failed dead letter", 409},
        {"queue is full", 429}, {"queue capacity reached", 429},
        {"not found", 404}, {"does not exist", 404}, {"no task matches", 404},
        {"required", 400}, {"invalid", 400}, {"must be", 400}, {"must not", 400},
        {"exceeds ", 400}, {"too long", 400}, {"unsupported op", 400},
        {"unknown plan scope", 400}, {"path is unsafe", 400}, {"limit must", 400},
        {"offset must", 400}, {"priority must", 400},
    };
    json_object *ok = NULL, *error_value = NULL;
    if (!result || !json_object_is_type(result, json_type_object)) return 500;
    if (!json_object_object_get_ex(result, "ok", &ok) || !json_object_is_type(ok, json_type_boolean)) return 500;
    if (json_object_get_boolean(ok)) return 200;
    if (!json_object_object_get_ex(result, "error", &error_value) ||
        !json_object_is_type(error_value, json_type_string)) return 500;
    const char *error = json_object_get_string(error_value);
    for (size_t i = 0; error && i < sizeof(rules) / sizeof(rules[0]); ++i)
        if (strstr(error, rules[i].needle)) return rules[i].status;
    return 500;
}

/* Strict JSON object body: exactly one object, no NUL bytes, only trailing whitespace. */
static json_object *parse_http_json_body(const HttpRequest *req) {
    if (!req || !req->raw || req->body_length == 0 || req->body_length > INT_MAX) return NULL;
    const char *body_text = req->raw + req->header_length + 4;
    if (memchr(body_text, '\0', req->body_length) != NULL) return NULL;
    json_tokener *tok = json_tokener_new();
    if (!tok) return NULL;
    json_tokener_set_flags(tok, JSON_TOKENER_STRICT);
    json_object *body = json_tokener_parse_ex(tok, body_text, (int)req->body_length);
    bool valid = body && json_tokener_get_error(tok) == json_tokener_success &&
                 json_object_is_type(body, json_type_object);
    for (size_t i = valid ? json_tokener_get_parse_end(tok) : req->body_length; i < req->body_length; ++i)
        if (!isspace((unsigned char)body_text[i])) { valid = false; break; }
    json_tokener_free(tok);
    if (!valid && body) { json_object_put(body); body = NULL; }
    return body;
}

/* Copy the value of ?key=value (raw, not percent-decoded) into out; "" if absent. */
static void http_query_param(const char *query, const char *key, char *out, size_t out_size) {
    if (!out || out_size == 0) return;
    out[0] = '\0';
    if (!query || !key || !*key) return;
    size_t key_len = strlen(key);
    for (const char *p = query; *p;) {
        while (*p == '&' || *p == '?') ++p;
        const char *end = p + strcspn(p, "&");
        const char *eq = memchr(p, '=', (size_t)(end - p));
        if (eq && (size_t)(eq - p) == key_len && strncmp(p, key, key_len) == 0) {
            size_t n = (size_t)(end - eq - 1);
            if (n >= out_size) n = out_size - 1;
            memcpy(out, eq + 1, n);
            out[n] = '\0';
            return;
        }
        p = end;
    }
}

/* Add an integer query parameter to the command when it parses within [min, max]. */
static void http_add_int_param(json_object *command, const char *query, const char *key, long min, long max) {
    char value[32];
    http_query_param(query, key, value, sizeof(value));
    if (!value[0]) return;
    char *end = NULL;
    errno = 0;
    long parsed = strtol(value, &end, 10);
    if (!errno && end && *end == '\0' && parsed >= min && parsed <= max)
        json_object_object_add(command, key, json_object_new_int((int)parsed));
}

static bool http_id_valid(const char *id, size_t length, size_t cap) {
    if (length == 0 || length >= cap) return false;
    for (size_t i = 0; i < length; ++i)
        if (!(isalnum((unsigned char)id[i]) || id[i] == '-' || id[i] == '_')) return false;
    return true;
}

/* Match "/api/tasks/<id><suffix>" (suffix may be "") and extract a safe task ID. */
static bool http_match_task_path(const char *path, const char *suffix, char *task_id, size_t cap) {
    static const char prefix[] = "/api/tasks/";
    if (strncmp(path, prefix, sizeof(prefix) - 1) != 0) return false;
    const char *id = path + sizeof(prefix) - 1;
    size_t length = strlen(id), suffix_length = strlen(suffix);
    if (length <= suffix_length || strcmp(id + length - suffix_length, suffix) != 0) return false;
    length -= suffix_length;
    if (!http_id_valid(id, length, cap)) return false;
    memcpy(task_id, id, length);
    task_id[length] = '\0';
    return true;
}

/* Match "/api/models/{llm|decision}/<id>/<action>". */
static bool http_match_model_path(const char *path, bool *decision, char *id, size_t cap, const char **action) {
    static const char prefix[] = "/api/models/";
    if (strncmp(path, prefix, sizeof(prefix) - 1) != 0) return false;
    const char *p = path + sizeof(prefix) - 1;
    if (strncmp(p, "llm/", 4) == 0) { *decision = false; p += 4; }
    else if (strncmp(p, "decision/", 9) == 0) { *decision = true; p += 9; }
    else return false;
    const char *slash = strchr(p, '/');
    if (!slash || !http_id_valid(p, (size_t)(slash - p), cap)) return false;
    memcpy(id, p, (size_t)(slash - p));
    id[slash - p] = '\0';
    *action = slash + 1;
    return true;
}

static json_object *rpc_command(const char *op) {
    json_object *command = json_object_new_object();
    json_add_string(command, "op", op);
    return command;
}

/* Turn a request body into an RPC command with the given op (body is consumed). */
static json_object *rpc_command_from_body(json_object *body, const char *op, const char *task_id) {
    json_object_object_del(body, "op");
    json_add_string(body, "op", op);
    if (task_id) json_add_string(body, "task_id", task_id);
    return body;
}

static const char *lookup_action(const char *action, const char *const table[][2]) {
    for (size_t i = 0; action && table[i][0]; ++i)
        if (strcmp(action, table[i][0]) == 0) return table[i][1];
    return NULL;
}

static const char *const PLAN_ACTIONS[][2] = {
    {"add", "plan_add"}, {"update", "plan_update"}, {"delete", "plan_delete"}, {NULL, NULL}};
static const char *const FILE_ACTIONS[][2] = {
    {"list", "workspace_list"}, {"read", "workspace_read"}, {"write", "workspace_write"},
    {"read_bytes", "workspace_read_bytes"}, {"artifact_list", "artifact_list"}, {NULL, NULL}};

/* Body of the form {"action": ...} mapped through table; *status=400 on failure. */
static json_object *rpc_command_from_action(const HttpRequest *req, const char *const table[][2],
                                            const char *task_id, int *status) {
    json_object *body = parse_http_json_body(req);
    const char *action = NULL;
    if (body) (void)json_get_string(body, "action", &action);
    const char *op = lookup_action(action, table);
    if (!op) {
        if (body) json_object_put(body);
        *status = 400;
        return NULL;
    }
    /* The plan RPC rejects unknown fields, so the routing key is dropped there. */
    if (table == PLAN_ACTIONS) json_object_object_del(body, "action");
    return rpc_command_from_body(body, op, task_id);
}

/* Build the RPC command for a task/plan/queue route. Returns NULL with
   *status = 404 (unknown route) or 400 (known route, bad body/action). */
static json_object *http_build_rpc_command(const HttpRequest *req, const char *path, const char *query, int *status) {
    bool get = strcmp(req->method, "GET") == 0, post = strcmp(req->method, "POST") == 0;
    char task_id[AO_MAX_ID];
    json_object *command = NULL;
    *status = 404;

    if (get && strcmp(path, "/api/health") == 0) return rpc_command("health");
    if (get && strcmp(path, "/api/dead_letters") == 0) {
        command = rpc_command("dead_letters");
        json_object_object_add(command, "limit", json_object_new_int(100));
        return command;
    }
    if (get && strcmp(path, "/api/tasks") == 0) {
        char filter[64];
        command = rpc_command("list_tasks");
        json_object_object_add(command, "limit", json_object_new_int(100));
        http_query_param(query, "status", filter, sizeof(filter));
        if (filter[0]) json_add_string(command, "status", filter);
        return command;
    }
    if (get && http_match_task_path(path, "/events", task_id, sizeof(task_id))) {
        command = rpc_command("events");
        json_add_string(command, "task_id", task_id);
        http_add_int_param(command, query, "after_id", 0, INT32_MAX);
        http_add_int_param(command, query, "limit", 1, 500);
        return command;
    }
    if (get && http_match_task_path(path, "", task_id, sizeof(task_id))) {
        command = rpc_command("status");
        json_add_string(command, "task_id", task_id);
        return command;
    }
    if (get && strcmp(path, "/api/plan") == 0) {
        char scope[AO_MAX_ID], kind[16];
        command = rpc_command("plan_list");
        http_query_param(query, "scope_id", scope, sizeof(scope));
        http_query_param(query, "kind", kind, sizeof(kind));
        if (scope[0]) json_add_string(command, "scope_id", scope);
        if (kind[0]) json_add_string(command, "kind", kind);
        return command;
    }
    if (!post) return NULL;

    if (strcmp(path, "/api/plan") == 0) return rpc_command_from_action(req, PLAN_ACTIONS, NULL, status);
    if (strcmp(path, "/api/tasks") == 0) {
        json_object *body = parse_http_json_body(req);
        if (!body) { *status = 400; return NULL; }
        return rpc_command_from_body(body, "submit", NULL);
    }
    if (http_match_task_path(path, "/files", task_id, sizeof(task_id)))
        return rpc_command_from_action(req, FILE_ACTIONS, task_id, status);
    if (http_match_task_path(path, "/answer", task_id, sizeof(task_id))) {
        json_object *body = parse_http_json_body(req);
        if (!body) { *status = 400; return NULL; }
        return rpc_command_from_body(body, "answer", task_id);
    }
    const char *bare_op = http_match_task_path(path, "/cancel", task_id, sizeof(task_id)) ? "cancel" :
                          http_match_task_path(path, "/retry", task_id, sizeof(task_id)) ? "retry_task" : NULL;
    if (bare_op) {
        command = rpc_command(bare_op);
        json_add_string(command, "task_id", task_id);
    }
    return command;
}

/* Administrative routes that are not plain RPC calls. Returns true when handled. */
static bool http_handle_admin_route(Runtime *rt, int fd, const HttpRequest *req, const char *path) {
    bool get = strcmp(req->method, "GET") == 0;
    char err[1024] = {0};

    if (get && strcmp(path, "/api/configs") == 0) {
        json_object *result = config_editor_get(rt, err, sizeof(err));
        http_reply_result(fd, result, err[0] ? err : "cannot read configurations");
        return true;
    }
    if (strcmp(req->method, "PUT") == 0 && strcmp(path, "/api/configs") == 0) {
        json_object *body = parse_http_json_body(req);
        if (!body) {
            http_reply_error(fd, 400, "request body must be a single JSON object");
        } else if (config_editor_save(rt, body, err, sizeof(err)) != 0) {
            http_reply_error(fd, 400, err[0] ? err : "configuration validation failed");
        } else {
            uint64_t current = config_editor_fingerprint(rt);
            bool restart_required = rt->active_config_fingerprint == 0 || current == 0 ||
                                    current != rt->active_config_fingerprint;
            json_object *saved = make_reply(true, NULL);
            json_object_object_add(saved, "restart_required", json_object_new_boolean(restart_required));
            http_reply_json(fd, 200, saved);
            json_object_put(saved);
        }
        if (body) json_object_put(body);
        return true;
    }
    if (get && strcmp(path, "/api/resources") == 0) {
        http_reply_result(fd, resources_status_json(rt), "cannot read resource catalog");
        return true;
    }
    if (get && strcmp(path, "/api/models") == 0) {
        json_object *result = models_status_json(rt);
        if (result) json_object_object_add(result, "ok", json_object_new_boolean(true));
        http_reply_result(fd, result, "cannot read model status");
        return true;
    }

    bool decision = false;
    const char *action = NULL;
    char model_id[AO_MAX_ID];
    if (strcmp(req->method, "POST") != 0 ||
        !http_match_model_path(path, &decision, model_id, sizeof(model_id), &action)) return false;
    int rc;
    if (strcmp(action, "start") == 0) rc = model_start(rt, model_id, decision, err, sizeof(err));
    else if (strcmp(action, "stop") == 0) rc = model_stop(rt, model_id, decision, err, sizeof(err));
    else if (strcmp(action, "enable") == 0) rc = model_set_enabled(rt, model_id, decision, true, err, sizeof(err));
    else if (strcmp(action, "disable") == 0) rc = model_set_enabled(rt, model_id, decision, false, err, sizeof(err));
    else return false;
    if (rc != 0) { http_reply_error(fd, 400, err[0] ? err : "model action failed"); return true; }
    json_object *ok = make_reply(true, NULL);
    json_object_object_add(ok, "models", models_status_json(rt));
    http_reply_json(fd, 200, ok);
    json_object_put(ok);
    return true;
}

typedef struct {
    const char *route;
    const char *file;
    const char *content_type;
} UiAsset;

static const UiAsset UI_ASSETS[] = {
    {"/", "index.html", "text/html; charset=utf-8"},
    {"/index.html", "index.html", "text/html; charset=utf-8"},
    {"/assets/app.js", "app.js", "text/javascript; charset=utf-8"},
    {"/assets/style.css", "style.css", "text/css; charset=utf-8"},
    {"/manifest.webmanifest", "manifest.webmanifest", "application/manifest+json; charset=utf-8"},
    {"/sw.js", "sw.js", "application/javascript; charset=utf-8"},
    {"/icon-192.png", "icon-192.png", "image/png"},
    {"/icon-512.png", "icon-512.png", "image/png"},
};

static bool http_serve_ui_asset(Runtime *rt, int fd, const char *path) {
    for (size_t i = 0; i < sizeof(UI_ASSETS) / sizeof(UI_ASSETS[0]); ++i) {
        if (strcmp(path, UI_ASSETS[i].route) != 0) continue;
        size_t length = 0;
        char *contents = read_static_file(rt->config.ui_dir, UI_ASSETS[i].file, &length);
        if (!contents) {
            static const char msg[] = "UI assets unavailable; check ui.directory";
            (void)send_http_response(fd, 404, "Not Found", "text/plain; charset=utf-8", msg, sizeof(msg) - 1, false);
        } else {
            (void)send_http_response(fd, 200, "OK", UI_ASSETS[i].content_type, contents, length, false);
            free(contents);
        }
        return true;
    }
    return false;
}

/* Route an authenticated or public request on the loopback UI listener. */
static void http_dispatch(Runtime *rt, int fd, const HttpRequest *req) {
    char path[sizeof(req->target)];
    const char *query = strchr(req->target, '?');
    size_t path_length = query ? (size_t)(query - req->target) : strlen(req->target);
    memcpy(path, req->target, path_length);
    path[path_length] = '\0';

    if (!host_is_loopback_ui(req->host, rt->config.ui_port)) { http_reply_error(fd, 400, "invalid Host header"); return; }
    if (strcmp(req->method, "GET") == 0 && http_serve_ui_asset(rt, fd, path)) return;
    if (strcmp(path, "/favicon.ico") == 0) {
        (void)send_http_response(fd, 404, "Not Found", "text/plain", "", 0, false);
        return;
    }
    if (!constant_time_equal(req->token, rt->config.ui_auth_token)) { http_reply_error(fd, 401, "unauthorized"); return; }
    if (http_handle_admin_route(rt, fd, req, path)) return;

    int failure_status = 404;
    json_object *command = http_build_rpc_command(req, path, query, &failure_status);
    if (!command) {
        http_reply_error(fd, failure_status, failure_status == 400 ? "invalid request body or action" : "unknown route");
        return;
    }
    if (rt->config.auth_token[0]) json_add_string(command, "auth_token", rt->config.auth_token);
    json_object *result = server_handle_request(rt, command);
    json_object_put(command);
    http_reply_json(fd, http_status_for_rpc_result(result), result);
    if (result) json_object_put(result);
}

static void http_handle_connection(Runtime *rt, int fd) {
    HttpRequest req;
    int rc = read_http_request(rt, fd, &req);
    if (rc != 0) {
        http_reply_error(fd, rc == -2 ? 413 : 400, rc == -2 ? "request too large" : "malformed HTTP request");
        return;
    }
    http_dispatch(rt, fd, &req);
    free(req.raw);
}

/* ------------------------------------------------------------------------- */
/* Listeners and connection accept loop                                      */
/* ------------------------------------------------------------------------- */

__attribute__((format(printf, 3, 4)))
static int listener_error(char *err, size_t err_size, const char *format, ...) {
    if (err && err_size) {
        va_list args;
        va_start(args, format);
        (void)vsnprintf(err, err_size, format, args);
        va_end(args);
    }
    return -1;
}

static int finish_listener(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    return fd;
}

static void close_listener(int fd) {
    if (fd < 0) return;
    (void)shutdown(fd, SHUT_RDWR);
    close(fd);
}

static void remove_owned_unix_socket(const char *path) {
    struct stat st;
    if (lstat(path, &st) == 0 && S_ISSOCK(st.st_mode) && st.st_uid == geteuid()) (void)unlink(path);
}

/* The socket directory must belong to this UID and not be group/world writable. */
static int prepare_unix_socket_directory(const char *socket_path, char *err, size_t err_size) {
    char parent[AO_MAX_PATH];
    if (string_copy(parent, sizeof(parent), socket_path) != 0) return listener_error(err, err_size, "Unix socket path too long");
    char *slash = strrchr(parent, '/');
    if (!slash) return 0;
    if (slash == parent) slash[1] = '\0'; else *slash = '\0';
    if (path_mkdirs(parent, 0700) != 0)
        return listener_error(err, err_size, "cannot prepare Unix socket directory: %s", strerror(errno));
    struct stat st;
    if (stat(parent, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 0022) != 0)
        return listener_error(err, err_size, "Unix socket directory must be owned by this UID and not group/world writable");
    return 0;
}

static int create_unix_listener(Runtime *rt, char *err, size_t err_size) {
    const char *path = rt->config.unix_socket_path;
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    if (strlen(path) >= sizeof(addr.sun_path)) return listener_error(err, err_size, "Unix socket path exceeds sun_path limit");
    memcpy(addr.sun_path, path, strlen(path) + 1);
    if (prepare_unix_socket_directory(path, err, err_size) != 0) return -1;

    struct stat st;
    if (lstat(path, &st) == 0) {
        if (!S_ISSOCK(st.st_mode) || st.st_uid != geteuid())
            return listener_error(err, err_size, "refusing to replace existing non-owned Unix socket path");
        if (unlink(path) != 0) return listener_error(err, err_size, "cannot unlink stale Unix socket: %s", strerror(errno));
    } else if (errno != ENOENT) {
        return listener_error(err, err_size, "cannot inspect Unix socket path: %s", strerror(errno));
    }

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return listener_error(err, err_size, "cannot create Unix socket: %s", strerror(errno));
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || chmod(path, 0600) != 0 || listen(fd, 128) != 0) {
        int saved = errno;
        close(fd);
        (void)unlink(path);
        return listener_error(err, err_size, "cannot bind secure Unix socket: %s", strerror(saved));
    }
    return finish_listener(fd);
}

static int create_ui_listener(Runtime *rt, char *err, size_t err_size) {
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return listener_error(err, err_size, "cannot create UI socket: %s", strerror(errno));
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons((uint16_t)rt->config.ui_port),
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
    };
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, 64) != 0) {
        int saved = errno;
        close(fd);
        return listener_error(err, err_size, "cannot bind loopback UI on port %d: %s", rt->config.ui_port, strerror(saved));
    }
    return finish_listener(fd);
}

static int create_tcp_listener(Runtime *rt, char *err, size_t err_size) {
    char port[16];
    (void)snprintf(port, sizeof(port), "%d", rt->config.port);
    struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM, .ai_flags = AI_PASSIVE};
    struct addrinfo *results = NULL;
    int gai = getaddrinfo(rt->config.host, port, &hints, &results);
    if (gai != 0) return listener_error(err, err_size, "getaddrinfo: %s", gai_strerror(gai));
    int fd = -1;
    for (struct addrinfo *ai = results; ai && fd < 0; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC, ai->ai_protocol);
        if (fd < 0) continue;
        int one = 1;
        (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        if (bind(fd, ai->ai_addr, ai->ai_addrlen) != 0 || listen(fd, 128) != 0) { close(fd); fd = -1; }
    }
    freeaddrinfo(results);
    if (fd < 0)
        return listener_error(err, err_size, "cannot bind/listen on %s:%d: %s", rt->config.host, rt->config.port, strerror(errno));
    return finish_listener(fd);
}

static bool unix_peer_is_same_uid(int fd) {
#ifdef SO_PEERCRED
    struct ucred cred;
    socklen_t length = sizeof(cred);
    return getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &length) == 0 && cred.uid == geteuid();
#else
    (void)fd;
    return false;
#endif
}

static void reject_connection(int fd, const char *json_line) {
    (void)send_all(fd, json_line, strlen(json_line));
    close(fd);
}

/* Register fd in the bounded active-connection table; false when full. */
static bool connection_register(Runtime *rt, int fd) {
    const int table_size = (int)(sizeof(rt->connection_fds) / sizeof(rt->connection_fds[0]));
    pthread_mutex_lock(&rt->connections_mutex);
    bool accepted = rt->active_connections < rt->config.max_connections && rt->active_connections < table_size;
    if (accepted) rt->connection_fds[rt->active_connections++] = fd;
    pthread_mutex_unlock(&rt->connections_mutex);
    return accepted;
}

static void accept_ready_connections(Runtime *rt, int listen_fd, bool http_mode, bool unix_mode) {
    for (;;) {
        int client = accept4(listen_fd, NULL, NULL, SOCK_CLOEXEC);
        if (client < 0) {
            if (errno == EINTR) continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EBADF && errno != EINVAL)
                fprintf(stderr, "accept: %s\n", strerror(errno));
            return;
        }
        if (unix_mode && !unix_peer_is_same_uid(client)) {
            reject_connection(client, "{\"ok\":false,\"error\":\"Unix socket peer UID is not permitted\"}\n");
            continue;
        }
        if (!connection_register(rt, client)) {
            reject_connection(client, "{\"ok\":false,\"error\":\"connection limit reached\"}\n");
            continue;
        }
        ConnectionArgs *args = malloc(sizeof(*args));
        pthread_t thread;
        if (args) *args = (ConnectionArgs){.runtime = rt, .fd = client, .http_mode = http_mode};
        if (!args || pthread_create(&thread, NULL, connection_main, args) != 0) {
            free(args);
            connection_release(rt, client);
            close(client);
            continue;
        }
        (void)pthread_detach(thread);
    }
}

/* ------------------------------------------------------------------------- */
/* Line framing and JSON-RPC 2.0 sessions on the TCP/Unix listeners          */
/* ------------------------------------------------------------------------- */

/* Buffered newline framing that keeps bytes after a line for the next read. */
typedef struct {
    char *data;
    size_t length;
    size_t capacity;
} LineReader;

/* 1: *line holds one request line (caller frees); 0: no complete line before
   the deadline; -1: peer closed, I/O error, NUL byte or oversized line. */
static int line_reader_next(Runtime *rt, int fd, LineReader *reader, const struct timespec *deadline, char **line) {
    *line = NULL;
    for (;;) {
        char *newline = reader->length ? memchr(reader->data, '\n', reader->length) : NULL;
        if (newline) {
            size_t n = (size_t)(newline - reader->data);
            *line = strndup(reader->data, n);
            memmove(reader->data, newline + 1, reader->length - n - 1);
            reader->length -= n + 1;
            if (!*line) return -1;
            /* Blank keep-alive lines are ignored. */
            if (strspn(*line, " \t\r") == n) { free(*line); *line = NULL; continue; }
            return 1;
        }
        if (reader->length >= rt->config.max_request_bytes) return -1;
        int left = milliseconds_left(deadline);
        if (left <= 0) return 0;
        struct pollfd pfd = {.fd = fd, .events = POLLIN};
        int ready = poll(&pfd, 1, left);
        if (ready < 0 && errno == EINTR) continue;
        if (ready == 0) return 0;
        if (ready < 0 || (pfd.revents & (POLLERR | POLLNVAL))) return -1;
        if (reader->capacity - reader->length < 4096) {
            size_t capacity = reader->capacity ? reader->capacity * 2 : 8192;
            if (capacity > rt->config.max_request_bytes + 4096) capacity = rt->config.max_request_bytes + 4096;
            if (capacity <= reader->length) return -1;
            char *grown = realloc(reader->data, capacity);
            if (!grown) return -1;
            reader->data = grown;
            reader->capacity = capacity;
        }
        ssize_t got = recv(fd, reader->data + reader->length, reader->capacity - reader->length, 0);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return -1;
        /* Raw NUL bytes are not valid JSON text and would truncate the line. */
        if (memchr(reader->data + reader->length, '\0', (size_t)got)) return -1;
        reader->length += (size_t)got;
    }
}

static json_object *parse_json_line(const char *line) {
    size_t length = strlen(line);
    if (!valid_utf8((const unsigned char *)line, length)) return NULL;
    json_tokener *tok = json_tokener_new();
    json_object *value = tok ? json_tokener_parse_ex(tok, line, (int)length) : NULL;
    bool valid = value && json_tokener_get_error(tok) == json_tokener_success;
    for (size_t i = valid ? json_tokener_get_parse_end(tok) : length; i < length; ++i)
        if (!isspace((unsigned char)line[i])) { valid = false; break; }
    if (tok) json_tokener_free(tok);
    if (!valid && value) { json_object_put(value); value = NULL; }
    return value;
}

/* Legacy {"op": ...} request: one reply, then the connection closes. */
static json_object *handle_legacy_request(Runtime *rt, json_object *request) {
    if (!request) return make_reply(false, "invalid JSON request");
    const char *connector = NULL, *op = NULL;
    if (json_object_is_type(request, json_type_object) && json_get_string(request, "connector", &connector) == 0 && connector) {
        /* A built-in client identifies as its Connector (dogfooding): the
           owner's token still authenticates, the Connector's permissions apply. */
        const char *token = NULL;
        (void)json_get_string(request, "auth_token", &token);
        if (rt->config.auth_token[0] && (!token || !constant_time_equal(token, rt->config.auth_token)))
            return make_reply(false, "unauthorized");
        char why[256] = "";
        (void)json_get_string(request, "op", &op);
        if (connectors_check_client(rt, connector, op ? op : "", why, sizeof(why)) != 0) return make_reply(false, why);
        if (op && (!strcmp(op, "submit") || !strcmp(op, "dispatch")) && !json_object_object_get_ex(request, "source", NULL))
            json_object_object_add(request, "source", json_object_new_string(connector));
        json_object_object_del(request, "connector");
    }
    return server_handle_request(rt, request);
}

/* JSON-RPC method name -> core operation. */
static const char *const RPC_METHODS[][2] = {
    {"system.ping", "ping"}, {"system.health", "health"},
    {"task.submit", "submit"}, {"task.status", "status"}, {"task.list", "list_tasks"},
    {"task.events", "events"}, {"task.answer", "answer"}, {"task.cancel", "cancel"},
    {"task.retry", "retry_task"}, {"asgend.dispatch", "dispatch"}, {"queue.dead_letters", "dead_letters"},
    {"workspace.list", "workspace_list"}, {"workspace.read", "workspace_read"},
    {"workspace.write", "workspace_write"}, {"workspace.read_chunk", "workspace_read_chunk"},
    {"workspace.read_bytes", "workspace_read_bytes"}, {"artifacts.list", "artifact_list"},
    {"plan.list", "plan_list"}, {"plan.add", "plan_add"}, {"plan.update", "plan_update"},
    {"plan.delete", "plan_delete"}, {"plan.wait", "plan_wait"},
    {"config.get", "config_get"}, {"config.save", "config_save"}, {"config.update_settings", "config_update_settings"},
    {"models.list", "models"}, {"model.enable", "model_enable"}, {"model.disable", "model_disable"},
    {"model.start", "model_start"}, {"model.stop", "model_stop"},
    {"resources.list", "resources"}, {"mcp.status", "mcp_status"},
    {"mcp.authorize", "mcp_authorize"}, {"mcp.elicitations", "mcp_elicitations"},
    {"connector.list", "connector_list"}, {"connector.approve", "connector_approve"}, {"connector.revoke", "connector_revoke"},
    {"connector.reload", "connector_reload"}, {"ui.panels.list", "ui_panels"}, {"ui.commands.list", "ui_commands"},
    {"ui.status.list", "ui_status_items"}, {"ui.file.open", "ui_file_open"}, {"ui.command.execute", "ui_command_execute"}, {"ui.surface.get", "ui_surface"},
    {"sandbox.status", "sandbox_status"}, {"checkpoint.list", "checkpoint_list"}, {"checkpoint.create", "checkpoint_create"},
    {"checkpoint.diff", "checkpoint_diff"}, {"checkpoint.rollback", "checkpoint_rollback"}, {"action.revert", "action_revert"},
    {"sandbox.exec", "sandbox_exec"}, {"changes.import", "changes_import"}, {"changes.review", "changes_review"},
    {"changes.apply", "changes_apply"}, {"changes.reject", "changes_reject"}, {"mcp.elicitation.respond", "mcp_elicitation_respond"}, {"lsp.diagnostics", "lsp_diagnostics"},

};

enum {
    RPC_PARSE_ERROR = -32700, RPC_INVALID_REQUEST = -32600, RPC_METHOD_NOT_FOUND = -32601,
    RPC_INVALID_PARAMS = -32602, RPC_INTERNAL_ERROR = -32603,
    RPC_UNAUTHORIZED = -32001, RPC_NOT_FOUND = -32004, RPC_CONFLICT = -32009, RPC_BUSY = -32029,
};

typedef struct {
    Runtime *rt;
    int fd;
    char token[512];
    bool authenticated;
    bool subscribed;
    char subscription_task[AO_MAX_ID];
    json_object *subscription_types;
    int64_t cursor;
    ConnectorSession *connector;   /* set once the peer speaks the Connector protocol */
} RpcSession;

static int rpc_send(RpcSession *session, json_object *message) {
    if (session->connector) return connector_session_send(session->connector, message);
    return session->fd >= 0 ? send_json(session->fd, message) : -1;
}

static json_object *rpc_response(json_object *id) {
    json_object *response = json_object_new_object();
    json_add_string(response, "jsonrpc", "2.0");
    json_object_object_add(response, "id", id ? json_object_get(id) : NULL);
    return response;
}

static json_object *rpc_error(json_object *id, int code, const char *message) {
    json_object *response = rpc_response(id);
    json_object *error = json_object_new_object();
    json_object_object_add(error, "code", json_object_new_int(code));
    json_add_string(error, "message", message);
    json_object_object_add(response, "error", error);
    return response;
}

static int rpc_code_for_status(int status) {
    switch (status) {
        case 400: return RPC_INVALID_PARAMS;
        case 401: return RPC_UNAUTHORIZED;
        case 404: return RPC_NOT_FOUND;
        case 409: return RPC_CONFLICT;
        case 429: return RPC_BUSY;
        default: return RPC_INTERNAL_ERROR;
    }
}

/* Core reply {"ok":..., ...} -> JSON-RPC result or error. Consumes reply. */
static json_object *rpc_from_reply(json_object *id, json_object *reply) {
    int status = http_status_for_rpc_result(reply);
    json_object *response;
    if (status == 200) {
        json_object_object_del(reply, "ok");
        response = rpc_response(id);
        json_object_object_add(response, "result", json_object_get(reply));
    } else {
        json_object *error = NULL;
        const char *message = json_object_object_get_ex(reply, "error", &error) ? json_object_get_string(error) : "internal error";
        response = rpc_error(id, rpc_code_for_status(status), message);
    }
    json_object_put(reply);
    return response;
}

static bool session_authorized(const RpcSession *session) {
    return !session->rt->config.auth_token[0] || session->authenticated;
}

static json_object *rpc_subscribe(RpcSession *session, json_object *id, json_object *params) {
    if (!session_authorized(session)) return rpc_error(id, RPC_UNAUTHORIZED, "unauthorized");
    const char *task_id = NULL;
    json_object *after = NULL, *types = NULL;
    session->subscription_task[0] = '\0';
    if (json_get_string(params, "task_id", &task_id) == 0 && task_id && *task_id) {
        char resolve_error[256] = "";
        if (db_resolve_task_id(session->rt, task_id, session->subscription_task, sizeof(session->subscription_task),
                               resolve_error, sizeof(resolve_error)) != 0)
            return rpc_error(id, RPC_NOT_FOUND, resolve_error[0] ? resolve_error : "task not found");
    }
    if (json_object_object_get_ex(params, "types", &types) && !json_object_is_type(types, json_type_array))
        return rpc_error(id, RPC_INVALID_PARAMS, "types must be an array of event type strings");
    if (json_object_object_get_ex(params, "after_id", &after) && !json_object_is_type(after, json_type_int))
        return rpc_error(id, RPC_INVALID_PARAMS, "after_id must be an integer event cursor");
    json_object_put(session->subscription_types);
    session->subscription_types = types ? json_object_get(types) : NULL;
    session->cursor = after ? json_object_get_int64(after) : db_events_last_id(session->rt);
    session->subscribed = true;
    json_object *response = rpc_response(id);
    json_object *result = json_object_new_object();
    json_object_object_add(result, "subscribed", json_object_new_boolean(true));
    json_object_object_add(result, "cursor", json_object_new_int64(session->cursor));
    json_object_object_add(response, "result", result);
    return response;
}

/* One JSON-RPC message; returns NULL for notifications (no id). */
static json_object *rpc_handle(RpcSession *session, json_object *message) {
    json_object *id = NULL, *version = NULL, *method_obj = NULL, *params = NULL;
    bool has_id = json_object_is_type(message, json_type_object) && json_object_object_get_ex(message, "id", &id);
    if (!json_object_is_type(message, json_type_object) ||
        !json_object_object_get_ex(message, "jsonrpc", &version) || !json_object_is_type(version, json_type_string) ||
        strcmp(json_object_get_string(version), "2.0") != 0 ||
        !json_object_object_get_ex(message, "method", &method_obj) || !json_object_is_type(method_obj, json_type_string) ||
        (id && !json_object_is_type(id, json_type_string) && !json_object_is_type(id, json_type_int)))
        return rpc_error(id, RPC_INVALID_REQUEST, "invalid JSON-RPC 2.0 request");
    if (json_object_object_get_ex(message, "params", &params) && !json_object_is_type(params, json_type_object))
        return rpc_error(id, RPC_INVALID_PARAMS, "params must be an object");
    const char *method = json_object_get_string(method_obj);

    json_object *response = NULL;
    bool bound = session->connector && connector_session_bound(session->connector);
    if (connector_method_known(method)) {
        /* The Connector protocol: hello, registrations (spec §10). */
        if (!session->connector && session->fd >= 0) session->connector = connector_session_open(session->rt, session->fd, NULL);
        bool handled = false;
        response = session->connector
            ? connector_session_handle(session->connector, id, method, params, session_authorized(session), &handled)
            : rpc_error(id, RPC_INTERNAL_ERROR, "Connector session unavailable");
        if (!response) response = rpc_error(id, RPC_METHOD_NOT_FOUND, "method not found");
        if (!has_id) { json_object_put(response); return NULL; }
        return response;
    }
    if (bound && strcmp(method, "session.authenticate") != 0 && strcmp(method, "system.methods") != 0 &&
        strcmp(method, "task.submit") != 0 && strcmp(method, "asgend.dispatch") != 0) {
        int code = 0;
        char why[256] = "";
        if (!connector_session_may(session->connector, method, NULL, &code, why, sizeof(why))) {
            response = rpc_error(id, code, why);
            if (!has_id) { json_object_put(response); return NULL; }
            return response;
        }
    }
    if (strcmp(method, "session.authenticate") == 0) {
        const char *token = NULL;
        (void)json_get_string(params, "token", &token);
        const char *expected = session->rt->config.auth_token;
        session->authenticated = !expected[0] || (token && constant_time_equal(token, expected));
        if (session->authenticated && token) (void)snprintf(session->token, sizeof(session->token), "%s", token);
        response = session->authenticated ? rpc_response(id) : rpc_error(id, RPC_UNAUTHORIZED, "unauthorized");
        if (session->authenticated) json_object_object_add(response, "result", json_object_new_boolean(true));
    } else if (strcmp(method, "events.subscribe") == 0) {
        if (bound) session->authenticated = true;   /* the Connector holds events.subscribe */
        response = rpc_subscribe(session, id, params);
    } else if (strcmp(method, "events.unsubscribe") == 0) {
        session->subscribed = false;
        response = rpc_response(id);
        json_object_object_add(response, "result", json_object_new_boolean(true));
    } else if (strcmp(method, "system.methods") == 0) {
        json_object *names = json_object_new_array();
        for (size_t i = 0; i < sizeof(RPC_METHODS) / sizeof(RPC_METHODS[0]); ++i)
            json_object_array_add(names, json_object_new_string(RPC_METHODS[i][0]));
        static const char *const extra[] = {"session.authenticate", "events.subscribe", "events.unsubscribe", "system.methods"};
        for (size_t i = 0; i < sizeof(extra) / sizeof(extra[0]); ++i) json_object_array_add(names, json_object_new_string(extra[i]));
        response = rpc_response(id);
        json_object *result = json_object_new_object();
        json_object_object_add(result, "methods", names);
        json_object_object_add(response, "result", result);
    } else {
        const char *op = NULL;
        for (size_t i = 0; !op && i < sizeof(RPC_METHODS) / sizeof(RPC_METHODS[0]); ++i)
            if (strcmp(method, RPC_METHODS[i][0]) == 0) op = RPC_METHODS[i][1];
        if (!op) {
            response = rpc_error(id, RPC_METHOD_NOT_FOUND, "method not found");
        } else {
            json_object *request = NULL;
            if (params && json_object_deep_copy(params, &request, NULL) != 0) request = NULL;
            if (!params) request = json_object_new_object();
            if (!request) {
                response = rpc_error(id, RPC_INTERNAL_ERROR, "out of memory");
            } else {
                json_object_object_del(request, "op");
                json_add_string(request, "op", op);
                if (bound) {
                    /* Permission checked per method; submissions get their source. */
                    json_object_object_del(request, "auth_token");
                    int code = 0;
                    char why[256] = "";
                    if ((!strcmp(method, "task.submit") || !strcmp(method, "asgend.dispatch")) &&
                        !connector_session_may(session->connector, method, request, &code, why, sizeof(why)))
                        response = rpc_error(id, code, why);
                    else response = rpc_from_reply(id, server_execute(session->rt, request));
                } else {
                    if (session->authenticated && session->token[0] && !json_object_object_get_ex(request, "auth_token", NULL))
                        json_add_string(request, "auth_token", session->token);
                    json_object_object_del(request, "source");   /* set by the host, never by the caller */
                    response = rpc_from_reply(id, server_handle_request(session->rt, request));
                }
                json_object_put(request);
            }
        }
    }
    if (!has_id) { json_object_put(response); return NULL; }
    return response;
}

/* A batch returns an array of responses; an all-notification batch returns nothing. */
static json_object *rpc_handle_message(RpcSession *session, json_object *message) {
    if (!json_object_is_type(message, json_type_array)) return rpc_handle(session, message);
    size_t count = json_object_array_length(message);
    if (count == 0) return rpc_error(NULL, RPC_INVALID_REQUEST, "empty batch");
    json_object *responses = json_object_new_array();
    for (size_t i = 0; i < count; ++i) {
        json_object *response = rpc_handle(session, json_object_array_get_idx(message, i));
        if (response) json_object_array_add(responses, response);
    }
    if (json_object_array_length(responses) == 0) { json_object_put(responses); return NULL; }
    return responses;
}

static bool event_type_selected(const RpcSession *session, json_object *event) {
    if (!session->subscription_types) return true;
    json_object *type = NULL;
    const char *name = json_object_object_get_ex(event, "type", &type) ? json_object_get_string(type) : "";
    for (size_t i = 0; i < json_object_array_length(session->subscription_types); ++i)
        if (strcmp(json_object_get_string(json_object_array_get_idx(session->subscription_types, i)), name) == 0) return true;
    return false;
}

/* Send durable events after the session cursor as events.event notifications. */
static int rpc_pump_events(RpcSession *session) {
    for (;;) {
        char err[256] = "";
        json_object *events = db_events_after(session->rt, session->subscription_task[0] ? session->subscription_task : NULL,
                                              session->cursor, 200, err, sizeof(err));
        if (!events) return -1;
        size_t count = json_object_array_length(events);
        int rc = 0;
        for (size_t i = 0; i < count && rc == 0; ++i) {
            json_object *event = json_object_array_get_idx(events, i);
            json_object *event_id = NULL;
            if (json_object_object_get_ex(event, "event_id", &event_id)) session->cursor = json_object_get_int64(event_id);
            if (!event_type_selected(session, event)) continue;
            json_object *notification = json_object_new_object();
            json_add_string(notification, "jsonrpc", "2.0");
            json_add_string(notification, "method", "events.event");
            json_object_object_add(notification, "params", json_object_get(event));
            rc = rpc_send(session, notification);
            json_object_put(notification);
        }
        json_object_put(events);
        if (rc != 0) return -1;
        if (count < 200) return 0;
    }
}

static void deadline_after_ms(struct timespec *deadline, long ms) {
    (void)clock_gettime(CLOCK_MONOTONIC, deadline);
    deadline->tv_sec += ms / 1000;
    deadline->tv_nsec += (ms % 1000) * 1000000L;
    if (deadline->tv_nsec >= 1000000000L) { deadline->tv_sec += 1; deadline->tv_nsec -= 1000000000L; }
}

/* Persistent JSON-RPC session: requests until the peer closes or goes idle;
   while subscribed, durable events are streamed between requests. */
/* A Connector's answer to a host request: an object with an id and a result
   or error, but no method. */
static bool is_rpc_response(json_object *message) {
    return json_object_is_type(message, json_type_object) && !json_object_object_get_ex(message, "method", NULL) &&
           json_object_object_get_ex(message, "id", NULL) &&
           (json_object_object_get_ex(message, "result", NULL) || json_object_object_get_ex(message, "error", NULL));
}

static void rpc_session_loop(RpcSession *session, LineReader *reader, json_object *first) {
    Runtime *rt = session->rt;
    json_object *message = first;
    const long idle_ms = (long)rt->config.request_timeout_seconds * 1000L * 10L;
    while (!rt->stopping) {
        if (message && session->connector && is_rpc_response(message)) {
            connector_session_deliver(session->connector, message);
        } else if (message) {
            json_object *response = rpc_handle_message(session, message);
            if (response) {
                int rc = rpc_send(session, response);
                json_object_put(response);
                if (rc != 0) break;
            }
        }
        json_object_put(message);
        message = NULL;
        if (session->subscribed && rpc_pump_events(session) != 0) break;
        /* Connector connections stay open: the host sends them requests. */
        bool persistent = session->subscribed || session->connector;
        struct timespec deadline;
        deadline_after_ms(&deadline, persistent ? 200L : idle_ms);
        char *line = NULL;
        int rc = line_reader_next(rt, session->fd, reader, &deadline, &line);
        if (rc < 0) break;
        if (rc == 0) { if (!persistent) break; continue; }
        message = parse_json_line(line);
        free(line);
        if (!message) {
            json_object *error = rpc_error(NULL, RPC_PARSE_ERROR, "parse error");
            int sent = rpc_send(session, error);
            json_object_put(error);
            if (sent != 0) break;
        }
    }
    json_object_put(message);
    json_object_put(session->subscription_types);
    session->subscription_types = NULL;
    if (session->connector) connector_session_close(session->connector);
    session->connector = NULL;
}

static void rpc_session_run(Runtime *rt, int fd, LineReader *reader, json_object *first) {
    RpcSession session = {.rt = rt, .fd = fd};
    rpc_session_loop(&session, reader, first);
}

/* Process Connector: the runtime started it on one end of a socketpair. */
void server_run_connector_connection(Runtime *rt, int fd, ConnectorSession *connector) {
    RpcSession session = {.rt = rt, .fd = fd, .connector = connector};
    LineReader reader = {0};
    rpc_session_loop(&session, &reader, NULL);
    free(reader.data);
    close(fd);
}

/* Library Connector: one message through the same handler, no socket. */
json_object *server_connector_message(Runtime *rt, ConnectorSession *connector, json_object *message) {
    RpcSession session = {.rt = rt, .fd = -1, .connector = connector};
    if (is_rpc_response(message)) return NULL;
    json_object *response = rpc_handle_message(&session, message);
    json_object_put(session.subscription_types);
    return response;
}

static bool is_jsonrpc_message(json_object *message) {
    if (json_object_is_type(message, json_type_array)) return true;
    return json_object_is_type(message, json_type_object) && json_object_object_get_ex(message, "jsonrpc", NULL);
}

static void *connection_main(void *arg) {
    ConnectionArgs args = *(ConnectionArgs *)arg;
    free(arg);
    Runtime *rt = args.runtime;
    struct timeval send_timeout = {.tv_sec = 5, .tv_usec = 0};
    (void)setsockopt(args.fd, SOL_SOCKET, SO_SNDTIMEO, &send_timeout, sizeof(send_timeout));
    if (args.http_mode) {
        http_handle_connection(rt, args.fd);
    } else {
        LineReader reader = {0};
        struct timespec deadline;
        deadline_after_ms(&deadline, (long)rt->config.request_timeout_seconds * 1000L);
        char *line = NULL;
        int rc = line_reader_next(rt, args.fd, &reader, &deadline, &line);
        json_object *message = rc == 1 ? parse_json_line(line) : NULL;
        free(line);
        if (message && is_jsonrpc_message(message)) {
            rpc_session_run(rt, args.fd, &reader, message);
        } else {
            json_object *reply = rc != 1 ? make_reply(false, "request timeout, empty request, or request too large")
                                         : handle_legacy_request(rt, message);
            if (reply) { (void)send_json(args.fd, reply); json_object_put(reply); }
            json_object_put(message);
        }
        free(reader.data);
    }
    connection_release(rt, args.fd);
    (void)shutdown(args.fd, SHUT_RDWR);
    close(args.fd);
    return NULL;
}

/* ------------------------------------------------------------------------- */
/* Task workers                                                              */
/* ------------------------------------------------------------------------- */

static void wake_workers(Runtime *rt, bool all) {
    pthread_mutex_lock(&rt->queue_mutex);
    if (all) pthread_cond_broadcast(&rt->queue_cond); else pthread_cond_signal(&rt->queue_cond);
    pthread_mutex_unlock(&rt->queue_mutex);
}

static void wait_for_queue_signal(Runtime *rt) {
    pthread_mutex_lock(&rt->queue_mutex);
    if (!rt->stopping) {
        struct timespec until;
        (void)clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec += 1;
        (void)pthread_cond_timedwait(&rt->queue_cond, &rt->queue_mutex, &until);
    }
    pthread_mutex_unlock(&rt->queue_mutex);
}

static void sleep_ms(long ms) {
    struct timespec pause = {.tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L};
    (void)nanosleep(&pause, NULL);
}

/* Execute one claimed task and persist its outcome. */
static void worker_run_claim(Runtime *rt, const ClaimedTask *claim) {
    if (db_task_cancelled(rt, claim->id)) {
        bool ignored_retry = false;
        char ignored_err[256] = {0};
        (void)db_finish(rt, claim->id, claim->attempt, false, NULL, "task cancelled before execution",
                        &ignored_retry, ignored_err, sizeof(ignored_err));
        return;
    }
    char *result_json = NULL;
    char status[64] = {0}, task_err[2048] = {0};
    bool success = false;
    if (orchestrator_execute(rt, claim->id, claim->task_json, &result_json, &success,
                             status, sizeof(status), task_err, sizeof(task_err)) != 0) success = false;

    /* Cancellation can interrupt a streamed LLM call before the orchestrator
       builds its result; persist a stable cancellation result in that case. */
    if (db_task_cancelled(rt, claim->id)) {
        char cancelled_json[256];
        (void)snprintf(cancelled_json, sizeof(cancelled_json), "{\"status\":\"cancelled\",\"task_id\":\"%s\"}", claim->id);
        free(result_json);
        result_json = strdup(cancelled_json);
        success = true;
        task_err[0] = '\0';
    } else if (!success && task_err[0]) {
        orchestrator_diagnose_failure(rt, claim->id, claim->task_json, task_err);
    }

    bool retry = false;
    char finish_err[512] = {0};
    const char *failure = success ? NULL : (task_err[0] ? task_err : "task execution failed");
    if (db_finish(rt, claim->id, claim->attempt, success, result_json, failure, &retry, finish_err, sizeof(finish_err)) != 0)
        fprintf(stderr, "worker could not persist result for %s: %s\n", claim->id, finish_err);
    if (retry) wake_workers(rt, false);
    if (!success && task_err[0]) fprintf(stderr, "task %s attempt %d failed: %s\n", claim->id, claim->attempt, task_err);
    if (!retry) {
        /* Sinks and on_complete/on_error hooks of Connectors. */
        json_object *result = result_json ? json_tokener_parse(result_json) : NULL;
        json_object *request = json_tokener_parse(claim->task_json);
        const char *final = success ? "completed" : "failed", *source = NULL;
        if (success && result) (void)json_get_string(result, "status", &final);
        if (!result) {
            result = json_object_new_object();
            if (failure) json_object_object_add(result, "error", json_object_new_string(failure));
        }
        (void)json_get_string(request, "source", &source);
        if (!final || strcmp(final, "waiting_input") != 0)
            connectors_task_finished(rt, claim->id, final ? final : "completed", source, result);
        json_object_put(result);
        json_object_put(request);
    }
    free(result_json);
}

static void *worker_main(void *arg) {
    Runtime *rt = arg;
    while (!rt->stopping) {
        ClaimedTask claim = {0};
        char db_err[512] = {0};
        int got = db_claim_next(rt, &claim, db_err, sizeof(db_err));
        if (got < 0) { fprintf(stderr, "worker: %s\n", db_err); sleep_ms(250); continue; }
        if (got == 0) { wait_for_queue_signal(rt); continue; }
        if (rt->stopping) {
            /* Return the claim without consuming an attempt. */
            if (db_release_claim(rt, claim.id, claim.attempt, db_err, sizeof(db_err)) < 0)
                fprintf(stderr, "worker could not release claim for %s during shutdown: %s\n", claim.id, db_err);
            db_claim_free(&claim);
            break;
        }
        worker_run_claim(rt, &claim);
        db_claim_free(&claim);
    }
    return NULL;
}

static int start_workers(Runtime *rt, char *err, size_t err_size) {
    rt->worker_count = rt->config.workers;
    rt->workers = calloc((size_t)rt->worker_count, sizeof(*rt->workers));
    if (!rt->workers) return listener_error(err, err_size, "out of memory creating workers");
    for (int i = 0; i < rt->worker_count; ++i) {
        int rc = pthread_create(&rt->workers[i], NULL, worker_main, rt);
        if (rc == 0) continue;
        listener_error(err, err_size, "cannot start worker %d: %s", i, strerror(rc));
        rt->stopping = 1;
        wake_workers(rt, true);
        for (int j = 0; j < i; ++j) pthread_join(rt->workers[j], NULL);
        free(rt->workers);
        rt->workers = NULL;
        rt->worker_count = 0;
        return -1;
    }
    return 0;
}

static void join_workers(Runtime *rt) {
    for (int i = 0; i < rt->worker_count; ++i) pthread_join(rt->workers[i], NULL);
    free(rt->workers);
    rt->workers = NULL;
    rt->worker_count = 0;
}

static void wait_for_connections_to_drain(Runtime *rt) {
    for (;;) {
        pthread_mutex_lock(&rt->connections_mutex);
        int active = rt->active_connections;
        pthread_mutex_unlock(&rt->connections_mutex);
        if (active == 0) return;
        sleep_ms(20);
    }
}

static void close_all_listeners(Runtime *rt) {
    close_listener(rt->listen_fd);
    close_listener(rt->unix_listen_fd);
    close_listener(rt->ui_listen_fd);
    if (rt->unix_listen_fd >= 0) remove_owned_unix_socket(rt->config.unix_socket_path);
    rt->listen_fd = rt->unix_listen_fd = rt->ui_listen_fd = -1;
}

static int open_listeners(Runtime *rt, char *err, size_t err_size) {
    rt->listen_fd = rt->unix_listen_fd = rt->ui_listen_fd = -1;
    if ((rt->listen_fd = create_tcp_listener(rt, err, err_size)) < 0) return -1;
    if (rt->config.unix_socket_enabled && (rt->unix_listen_fd = create_unix_listener(rt, err, err_size)) < 0) return -1;
    if (rt->config.ui_enabled && (rt->ui_listen_fd = create_ui_listener(rt, err, err_size)) < 0) return -1;
    return 0;
}

static void log_startup(const Runtime *rt) {
    const Config *c = &rt->config;
    fprintf(stderr, "agent-orchestrator-c TCP %s:%d; workers=%d; priority-aging=%ds\n",
            c->host, c->port, rt->worker_count, c->priority_aging_seconds);
    if (rt->unix_listen_fd >= 0) fprintf(stderr, "secure Unix socket: %s (mode 0600; same-UID peers only)\n", c->unix_socket_path);
    if (rt->ui_listen_fd >= 0) fprintf(stderr, "local web UI: http://127.0.0.1:%d/ (token required)\n", c->ui_port);
    if (c->sandbox_enabled)
        fprintf(stderr, "MCP sandbox: rlimits + no_new_privs + seccomp; Landlock %s; network %s\n",
                c->sandbox_require_landlock ? "required" : "best-effort", c->sandbox_allow_network ? "allowed" : "denied");
}

/* Poll all listeners until shutdown is requested. Returns -1 on listener failure. */
static int serve_until_stopped(Runtime *rt, char *err, size_t err_size) {
    struct { int fd; bool http; bool unix_socket; } listeners[] = {
        {rt->listen_fd, false, false}, {rt->unix_listen_fd, false, true}, {rt->ui_listen_fd, true, false},
    };
    struct pollfd fds[3];
    int owner[3];
    nfds_t count = 0;
    for (int i = 0; i < 3; ++i) {
        if (listeners[i].fd < 0) continue;
        fds[count] = (struct pollfd){.fd = listeners[i].fd, .events = POLLIN};
        owner[count++] = i;
    }
    while (!rt->stopping) {
        if (rt->reload_requested) {
            rt->reload_requested = 0;
            char reload_err[512] = {0};
            if (models_reload_planner(rt, reload_err, sizeof(reload_err)) != 0)
                fprintf(stderr, "config reload failed, keeping previous settings: %s\n", reload_err);
        }
        int ready = poll(fds, count, 250);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0) return listener_error(err, err_size, "poll listeners: %s", strerror(errno));
        for (nfds_t i = 0; ready > 0 && i < count && !rt->stopping; ++i) {
            if (fds[i].revents & (POLLERR | POLLNVAL)) return listener_error(err, err_size, "listener poll error");
            if (fds[i].revents & POLLIN)
                accept_ready_connections(rt, fds[i].fd, listeners[owner[i]].http, listeners[owner[i]].unix_socket);
        }
    }
    return 0;
}

int server_run(Runtime *rt, char *err, size_t err_size) {
    if (db_recover_running(rt, err, err_size) != 0) return -1;
    if (open_listeners(rt, err, err_size) != 0 || start_workers(rt, err, err_size) != 0) {
        close_all_listeners(rt);
        return -1;
    }
    log_startup(rt);

    int rc = serve_until_stopped(rt, err, err_size);
    rt->stopping = 1;
    fprintf(stderr, "shutdown: draining active workers; queued tasks remain durable for next startup\n");
    shutdown_active_connections(rt);
    wake_workers(rt, true);
    if (rt->plan_sync_initialized) {
        pthread_mutex_lock(&rt->plan_mutex);
        pthread_cond_broadcast(&rt->plan_cond);
        pthread_mutex_unlock(&rt->plan_mutex);
    }
    close_all_listeners(rt);
    join_workers(rt);
    wait_for_connections_to_drain(rt);
    (void)rc; /* A listener failure still performs a graceful shutdown; err carries the cause. */
    return 0;
}
