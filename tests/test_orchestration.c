/* Unit tests for the orchestration building blocks (spec §4.2–§4.3):
 * template rendering, JSON extraction, decision retries, heuristic
 * classification, catalogs with front matter and BM25 ranking.
 * The model and runtime services are stubbed below. */
#include "orchestration.h"

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* ---- stubs for the runtime services the modules use ---- */
static const char *const *stub_answers;
static size_t stub_answer_count, stub_calls;

json_object *llm_chat_model(Runtime *rt, const char *model_id, bool decision, json_object *messages,
                            json_object *tools, char *err, size_t err_size) {
    (void)rt; (void)model_id; (void)decision; (void)tools; (void)err; (void)err_size;
    const char *text = stub_calls < stub_answer_count ? stub_answers[stub_calls] : "{}";
    ++stub_calls;
    /* A retry must carry the previous answer and the reason. */
    if (stub_calls > 1) assert(json_object_array_length(messages) == 2 + 2 * (stub_calls - 1));
    json_object *reply = json_object_new_object();
    json_object_object_add(reply, "content", json_object_new_string(text));
    return reply;
}
bool model_configured_enabled(Runtime *rt, const char *id, bool decision) { (void)rt; (void)id; (void)decision; return true; }
int path_mkdirs(const char *path, unsigned mode) {
    char buf[AO_MAX_PATH];
    (void)snprintf(buf, sizeof(buf), "%s", path);
    for (char *p = buf + 1; *p; ++p) if (*p == '/') { *p = '\0'; (void)mkdir(buf, mode); *p = '/'; }
    return mkdir(buf, mode) == 0 || errno == EEXIST ? 0 : -1;
}
char *string_duplicate(const char *s) { return s ? strdup(s) : NULL; }
void llm_set_stream_context(const char *kind) { (void)kind; }

static void write_file(const char *dir, const char *rel, const char *text) {
    char path[AO_MAX_PATH];
    (void)snprintf(path, sizeof(path), "%s/%s", dir, rel);
    char *slash = strrchr(path, '/');
    *slash = '\0';
    assert(path_mkdirs(path, 0700) == 0);
    *slash = '/';
    FILE *f = fopen(path, "w");
    assert(f);
    fputs(text, f);
    fclose(f);
}

static void test_template(void) {
    const char *keys[] = {"TASK", "FILES"};
    const char *values[] = {"do {{FILES}} now", "a.md"};
    char *out = template_render("T={{TASK}} F={{FILES}} X={{UNKNOWN}} {{TASK", keys, values, 2);
    /* Values are inserted verbatim (no recursive expansion); unknown placeholders stay. */
    assert(!strcmp(out, "T=do {{FILES}} now F=a.md X={{UNKNOWN}} {{TASK"));
    free(out);
}

static void test_json_extraction(void) {
    json_object *o = json_object_from_model_text("  {\"a\":1}\n");
    assert(o && json_object_get_int(json_object_object_get(o, "a")) == 1);
    json_object_put(o);
    o = json_object_from_model_text("```json\n{\"b\":2}\n```");
    assert(o && json_object_get_int(json_object_object_get(o, "b")) == 2);
    json_object_put(o);
    assert(!json_object_from_model_text("Sure! {\"a\":1}"));     /* prose around JSON is rejected */
    assert(!json_object_from_model_text("[1,2]"));               /* not an object */
    assert(!json_object_from_model_text("{\"a\":1} trailing"));
}

static bool require_ok(json_object *answer, void *ctx, char *why, size_t why_size) {
    (void)ctx;
    json_object *ok = NULL;
    if (json_object_object_get_ex(answer, "ok", &ok) && json_object_get_boolean(ok)) return true;
    (void)snprintf(why, why_size, "ok must be true");
    return false;
}

static void test_decision_retries(void) {
    Runtime *rt = calloc(1, sizeof(*rt));
    static const char *const answers[] = {"not json", "{\"ok\":false}", "{\"ok\":true}"};
    stub_answers = answers; stub_answer_count = 3; stub_calls = 0;
    DecisionOutcome outcome;
    json_object *answer = decision_json(rt, "test", "prompt", 3, require_ok, NULL, &outcome);
    assert(answer && outcome.valid && outcome.attempts == 3 && outcome.model_used);
    json_object_put(answer);

    stub_calls = 0;
    answer = decision_json(rt, "test", "prompt", 2, require_ok, NULL, &outcome);
    assert(!answer && !outcome.valid && outcome.attempts == 2 && strstr(outcome.error, "ok must be true"));
    free(rt);
}

static void test_heuristic(void) {
    TaskClass c;
    classify_heuristic("Summarize these meeting notes", &c);
    assert(!strcmp(c.task_type, "summary") && !strcmp(c.tier, "ultra-fast") && !strcmp(c.task_class, "low"));
    classify_heuristic("Fix the crash in parser.c", &c);
    assert(!strcmp(c.task_type, "error_analysis") && task_class_valid(c.task_class) && task_tier_valid(c.tier));
    classify_heuristic("Design the architecture of a distributed queue: compare designs,\nlist trade-offs,\nplan the rollout,\nand define requirements for each component.", &c);
    assert(!strcmp(c.task_type, "plan") && !strcmp(c.tier, "high") && !strcmp(c.task_class, "high"));
    classify_heuristic("Напиши функцию сортировки на C", &c);
    assert(!strcmp(c.task_type, "code_writing") && !strcmp(c.tier, "medium"));
    assert(!task_class_valid("huge") && !task_tier_valid("slow"));
}

static void test_catalog(const char *root) {
    Runtime *rt = calloc(1, sizeof(*rt));
    (void)snprintf(rt->config.skills_dir, sizeof(rt->config.skills_dir), "%s/skills", root);
    rt->config.orchestrator_preview_lines = 2;
    write_file(rt->config.skills_dir, "c/testing/unit.md",
               "---\ntitle: C unit tests\ndescription: Write assert-based unit tests.\n---\nline one\nline two\nline three\n");
    write_file(rt->config.skills_dir, "finance/npv.md", "# NPV\nDiscount cash flows of a project.\n");
    write_file(rt->config.skills_dir, "notes.txt", "ignored: not Markdown\n");
    write_file(rt->config.skills_dir, ".hidden/x.md", "# hidden\n");
    Catalog catalog;
    assert(catalog_load(rt, CATALOG_SKILLS, &catalog, NULL, 0) == 0);
    assert(catalog.count == 2);
    assert(!strcmp(catalog.entries[0].path, "c/testing/unit.md"));    /* sorted by path */
    assert(!strcmp(catalog.entries[0].title, "C unit tests"));
    assert(!strcmp(catalog.entries[0].description, "Write assert-based unit tests."));
    assert(!strcmp(catalog.entries[0].preview, "line one\nline two"));   /* body after front matter */
    assert(!strcmp(catalog.entries[1].title, "NPV") && strstr(catalog.entries[1].description, "cash flows"));
    assert(catalog_find(&catalog, "finance/npv.md") == 1 && catalog_find(&catalog, "nope.md") == -1);

    size_t order[4];
    assert(catalog_rank(&catalog, "evaluate project cash flows", order, 4) == 1 && order[0] == 1);
    assert(catalog_rank(&catalog, "unit tests for the C parser", order, 4) >= 1 && order[0] == 0);
    assert(catalog_rank(&catalog, "zzz qqq", order, 4) == 0);

    char *files = catalog_render_files(&catalog, order, 1);
    assert(strstr(files, "### FILE: c/testing/unit.md\ntitle: C unit tests\n"));
    free(files);
    catalog_free(&catalog);
    free(rt);
}

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

/* Benchmark: a full catalog (500 skills) is loaded and ranked per selection. */
static void bench_catalog(const char *root) {
    Runtime *rt = calloc(1, sizeof(*rt));
    (void)snprintf(rt->config.skills_dir, sizeof(rt->config.skills_dir), "%s/bench", root);
    rt->config.orchestrator_preview_lines = 12;
    for (int i = 0; i < 500; ++i) {
        char rel[64], text[512];
        (void)snprintf(rel, sizeof(rel), "area_%02d/type_%d/skill_%03d.md", i % 25, i % 4, i);
        (void)snprintf(text, sizeof(text), "---\ntitle: Skill %d\ndescription: Narrow instruction %d about topic%d.\n---\n"
                       "Step one for topic%d.\nStep two checks the result.\nExample: input %d gives output %d.\n", i, i, i % 50, i % 50, i, i * 2);
        write_file(rt->config.skills_dir, rel, text);
    }
    Catalog catalog;
    size_t order[48];
    double start = now_ms();
    const int rounds = 10;
    size_t found = 0;
    for (int r = 0; r < rounds; ++r) {
        assert(catalog_load(rt, CATALOG_SKILLS, &catalog, NULL, 0) == 0 && catalog.count == 500);
        found = catalog_rank(&catalog, "write the narrow instruction for topic7 and check the result", order, 48);
        char *files = catalog_render_files(&catalog, order, found);
        free(files);
        catalog_free(&catalog);
    }
    double per_round = (now_ms() - start) / rounds;
    assert(found == 48);
    printf("bench: load + BM25 rank + render of a 500-file catalog: %.1f ms per selection\n", per_round);
    assert(per_round < 1000.0);
    free(rt);
}

int main(void) {
    char root[] = "/tmp/asgend-orch-XXXXXX";
    assert(mkdtemp(root));
    test_template();
    test_json_extraction();
    test_decision_retries();
    test_heuristic();
    test_catalog(root);
    bench_catalog(root);
    char command[128];
    (void)snprintf(command, sizeof(command), "rm -rf '%s'", root);
    if (system(command) != 0) return 1;
    puts("orchestration unit tests passed");
    return 0;
}
