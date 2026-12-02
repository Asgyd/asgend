/* Internals shared by the sandbox library's translation units. */
#ifndef ASGEND_SB_INTERNAL_H
#define ASGEND_SB_INTERNAL_H

#include "asgend_sandbox.h"

#include <limits.h>
#include <pthread.h>
#include <stdarg.h>

typedef struct {
    char *path;            /* relative to the workspace, '/'-separated */
    char type;             /* 'f' file, 'd' directory, 'l' symlink */
    uint32_t mode;         /* permission bits */
    int64_t size;
    int64_t mtime_ns, ctime_ns;
    uint64_t ino;
    char sha[65];          /* file: content hash (object name) */
    char *target;          /* symlink target */
} SbEntry;

typedef struct {
    SbEntry *v;
    size_t n, cap;
    int64_t scanned_ns;    /* wall clock when the scan started (racy-clean guard) */
    int skipped;           /* special files not tracked */
} SbTree;

struct SbStore {
    char workspace[PATH_MAX];
    char state[PATH_MAX];
    int lock_fd;
    int lock_depth;
    pthread_mutex_t mutex;
    bool reflink;
    int retention;
    json_object *context;
};

void sb_err(char *err, size_t err_size, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
int64_t sb_now_ns(void);
int64_t sb_mono_ms(void);
void sb_iso_time(char out[32]);
void sb_lock(SbStore *store);
void sb_unlock(SbStore *store);
void sb_journal(SbStore *store, const char *file, json_object *record);  /* takes ownership */
void sb_audit(SbStore *store, const char *actor, const char *decision, const char *kind,
              const char *subject, const char *reason);
/* Writable cgroup directory for sandboxes (configured or the current one), "" when none. */
void sb_cgroup_detect(const char *configured, char *out, size_t out_size, bool *v2);

#endif
