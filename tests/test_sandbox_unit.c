/* Unit tests of the shared execution library (src/sandbox): text diff,
 * checkpoint dedup and reuse, rollback identity through the API, retention
 * and garbage collection, id validation, path selection of reject. */
#include "asgend_sandbox.h"

#include <assert.h>
#include <ftw.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void write_file(const char *dir, const char *name, const char *text) {
    char path[8300];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    FILE *f = fopen(path, "w");
    assert(f);
    fputs(text, f);
    fclose(f);
}

static char *read_file(const char *dir, const char *name) {
    static char buf[4096];
    char path[8300];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    buf[n] = '\0';
    fclose(f);
    return buf;
}

static int rm_entry(const char *path, const struct stat *st, int flag, struct FTW *ftw) {
    (void)st; (void)ftw;
    return flag == FTW_DP ? rmdir(path) : unlink(path);
}

static int64_t jint(json_object *o, const char *key) {
    json_object *v = NULL;
    return json_object_object_get_ex(o, key, &v) ? json_object_get_int64(v) : -1;
}

static bool jbool(json_object *o, const char *key) {
    json_object *v = NULL;
    return json_object_object_get_ex(o, key, &v) && json_object_get_boolean(v);
}

static void test_text_diff(void) {
    const char *a = "one\ntwo\nthree\nfour\nfive\nsix\nseven\neight\nnine\nten\n";
    const char *b = "one\ntwo\nTHREE\nfour\nfive\nsix\nseven\neight\nnine\nten\neleven\n";
    char *d = sb_text_diff(a, strlen(a), b, strlen(b), "a/x", "b/x");
    assert(d);
    assert(strstr(d, "--- a/x\n+++ b/x\n"));
    assert(strstr(d, "@@ -1,6 +1,6 @@\n one\n two\n-three\n+THREE\n four\n"));
    assert(strstr(d, "@@ -8,3 +8,4 @@\n eight\n nine\n ten\n+eleven\n"));
    free(d);
    d = sb_text_diff("x", 1, "x\n", 2, "a", "b");
    assert(d && strstr(d, "-x\n\\ No newline at end of file\n+x\n"));
    free(d);
    d = sb_text_diff("", 0, "new\n", 4, "/dev/null", "b/n");
    assert(d && strstr(d, "@@ -0,0 +1,1 @@\n+new\n"));
    free(d);
    assert(sb_text_diff("a\0b", 3, "ab", 2, "a", "b") == NULL);   /* binary */
    puts("text diff: ok");
}

static void test_store(const char *root) {
    char ws[4200], st[4200], err[512];
    snprintf(ws, sizeof(ws), "%s/ws", root);
    snprintf(st, sizeof(st), "%s/state", root);
    SbStore *s = sb_open(ws, st, err, sizeof(err));
    assert(s);
    assert(!sb_open(ws, ws, err, sizeof(err)));             /* state inside the workspace */
    write_file(ws, "a.txt", "alpha\n");
    write_file(ws, "b.txt", "alpha\n");                      /* same content: one object */
    char id1[SB_ID_MAX], id2[SB_ID_MAX], id3[SB_ID_MAX];
    json_object *info = NULL;
    assert(sb_checkpoint(s, "one", "test", id1, &info, err, sizeof(err)) == 0);
    assert(!strcmp(id1, "cp-000001") && jint(info, "new_objects") == 1);
    json_object_put(info);
    assert(sb_checkpoint(s, "two", "test", id2, &info, err, sizeof(err)) == 0);
    assert(jint(info, "new_objects") == 0);                  /* nothing new stored */
    json_object_put(info);

    /* actions reuse the head when nothing changed in between */
    char act[SB_ID_MAX];
    assert(sb_action_begin(s, "edit", "edit a", "test", act, err, sizeof(err)) == 0);
    write_file(ws, "a.txt", "beta\n");
    json_object *touched = NULL;
    assert(sb_action_end(s, act, 0, NULL, &touched, err, sizeof(err)) == 0);
    assert(json_object_array_length(touched) == 1);
    json_object_put(touched);
    json_object *list = sb_list(s);
    json_object *actions = NULL;
    json_object_object_get_ex(list, "actions", &actions);
    json_object *before = NULL;
    json_object_object_get_ex(json_object_array_get_idx(actions, 0), "before", &before);
    assert(!strcmp(json_object_get_string(before), id2));
    json_object_put(list);

    /* rollback identity through the API */
    json_object *report = NULL;
    assert(sb_rollback(s, id1, "test", &report, err, sizeof(err)) == 0);
    assert(jbool(report, "identical"));
    json_object_put(report);
    assert(!strcmp(read_file(ws, "a.txt"), "alpha\n"));

    /* invalid ids never reach the file system */
    assert(sb_rollback(s, "../../etc", "test", NULL, err, sizeof(err)) != 0 && strstr(err, "invalid"));
    assert(sb_action_revert(s, "act-1/../x", false, "test", NULL, err, sizeof(err)) != 0);

    /* retention: older checkpoints and their unique objects go */
    sb_set_retention(s, 2);
    char content[32];
    for (int i = 0; i < 12; ++i) {
        snprintf(content, sizeof(content), "version %d\n", i);
        write_file(ws, "a.txt", content);
        assert(sb_checkpoint(s, "loop", "test", id3, NULL, err, sizeof(err)) == 0);
    }
    json_object *gc = sb_gc(s);
    assert(gc && jint(gc, "objects_removed") >= 0);
    json_object_put(gc);
    list = sb_list(s);
    json_object *cps = NULL;
    json_object_object_get_ex(list, "checkpoints", &cps);
    assert(json_object_array_length(cps) <= 3);              /* 2 kept + head */
    json_object_put(list);
    assert(sb_rollback(s, id3, "test", NULL, err, sizeof(err)) == 0);
    assert(!strcmp(read_file(ws, "a.txt"), "version 11\n"));
    sb_close(s);
    puts("store: dedup, reuse, rollback, ids, retention: ok");
}

static void test_reject_selection(const char *root) {
    char ws[4200], st[4200], host[4200], err[512];
    snprintf(ws, sizeof(ws), "%s/ws2", root);
    snprintf(st, sizeof(st), "%s/state2", root);
    snprintf(host, sizeof(host), "%s/host", root);
    mkdir(host, 0700);
    char sub[4400];
    snprintf(sub, sizeof(sub), "%s/dir", host);
    mkdir(sub, 0700);
    write_file(host, "dir/x", "x\n");
    write_file(host, "y", "y\n");
    SbStore *s = sb_open(ws, st, err, sizeof(err));
    assert(s && sb_import(s, host, "test", NULL, err, sizeof(err)) == 0);
    write_file(ws, "dir/x", "changed\n");
    write_file(ws, "dir/z", "new\n");
    write_file(ws, "y", "changed\n");
    json_object *paths = json_object_new_array();
    json_object_array_add(paths, json_object_new_string("dir/"));   /* a directory selects its subtree */
    json_object *report = NULL;
    assert(sb_reject(s, paths, "test", &report, err, sizeof(err)) == 0);
    json_object_put(report);
    json_object_put(paths);
    assert(!strcmp(read_file(ws, "dir/x"), "x\n") && !read_file(ws, "dir/z") && !strcmp(read_file(ws, "y"), "changed\n"));
    sb_close(s);
    puts("reject: path selection: ok");
}

int main(void) {
    test_text_diff();
    char root[] = "/tmp/asgend-sandbox-unit.XXXXXX";
    assert(mkdtemp(root));
    test_store(root);
    test_reject_selection(root);
    nftw(root, rm_entry, 16, FTW_DEPTH | FTW_PHYS);
    puts("sandbox unit tests passed");
    return 0;
}
