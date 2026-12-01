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
static bool stub_decision_enabled = true;
bool model_configured_enabled(Runtime *rt, const char *id, bool decision) { (void)rt; (void)id; (void)decision; return stub_decision_enabled; }
void llm_set_active_task(const char *task_id) { (void)task_id; }
int json_to_string(json_object *obj, char **out) {
    const char *text = json_object_to_json_string_ext(obj, JSON_C_TO_STRING_PLAIN);
    *out = text ? strdup(text) : NULL;
    return *out ? 0 : -1;
}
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
    /* Cyrillic capitals are folded: "Планирование" is planning, not a low request. */
    classify_heuristic("Планирование и проверка устойчивой очереди", &c);
    assert(!strcmp(c.task_type, "plan") && !strcmp(c.task_class, "medium") && !strcmp(c.tier, "high"));
    classify_heuristic("НАПИШИ ТЕСТЫ", &c);
    assert(!strcmp(c.task_type, "testing"));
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

static void test_contracts(void) {
    char why[160];
    json_object *ok = json_tokener_parse("{\"inputs\":[\"diff\"],\"acceptance\":[\"tests pass\",\"documented\"]}");
    assert(contract_valid(ok, why, sizeof(why)));
    json_object *full = contract_normalize(ok);
    assert(json_object_array_length(json_object_object_get(full, "outputs")) == 0);      /* missing arrays are added */
    assert(json_object_array_length(json_object_object_get(full, "constraints")) == 0);
    char *text = contract_render(full);
    assert(!strcmp(text, "Inputs:\n- diff\n\nAcceptance checks:\n- tests pass\n- documented\n"));   /* empty sections omitted */
    free(text);
    json_object *bad = json_tokener_parse("{\"outputs\":\"one\"}");
    assert(!contract_valid(bad, why, sizeof(why)) && strstr(why, "contract.outputs"));
    json_object *not_object = json_tokener_parse("[1]");
    assert(!contract_valid(not_object, why, sizeof(why)));
    json_object_put(ok); json_object_put(full); json_object_put(bad); json_object_put(not_object);
    assert(tier_rank("ultra-fast") == 0 && tier_rank("high") == 3 && tier_rank("huge") == -1 && tier_rank(NULL) == -1);
}

/* Without a planner or decision model the formalization falls back to one
   subtask per reviewed step, chained, inheriting the task tier. */
static void test_formalize_fallback(void) {
    Runtime *rt = calloc(1, sizeof(*rt));
    rt->config.orchestrator_selection_retries = 1;
    stub_decision_enabled = false;
    json_object *steps = json_tokener_parse(
        "[{\"title\":\"Read\",\"instruction\":\"Read the input.\",\"acceptance_criteria\":\"Input listed.\"},"
        " {\"title\":\"Write\",\"instruction\":\"Write the output.\",\"acceptance_criteria\":\"Output saved.\"}]");
    TaskClass tc;
    classify_heuristic("Implement a small exporter", &tc);
    json_object *record = NULL;
    json_object *subtasks = formalize_task(rt, NULL, "Implement a small exporter", &tc, steps, NULL, &record);
    assert(json_object_array_length(subtasks) == 2);
    json_object *second = json_object_array_get_idx(subtasks, 1);
    assert(!strcmp(json_object_get_string(json_object_object_get(second, "subtask_id")), "step-2"));
    assert(!strcmp(json_object_get_string(json_object_array_get_idx(json_object_object_get(second, "depends_on"), 0)), "step-1"));
    assert(!strcmp(json_object_get_string(json_object_object_get(second, "tier")), tc.tier));
    json_object *acceptance = json_object_object_get(json_object_object_get(second, "contract"), "acceptance");
    assert(!strcmp(json_object_get_string(json_object_array_get_idx(acceptance, 0)), "Output saved."));
    assert(!strcmp(json_object_get_string(json_object_object_get(record, "mode")), "fallback_steps"));
    json_object *verification = verify_task(rt, NULL, "x", &tc, json_tokener_parse("[{\"subtask_id\":\"step-1\",\"solved\":false}]"), NULL);
    assert(!json_object_get_boolean(json_object_object_get(verification, "passed")));
    assert(json_object_array_length(json_object_object_get(verification, "issues")) == 1);
    json_object_put(verification); json_object_put(subtasks); json_object_put(record); json_object_put(steps);
    stub_decision_enabled = true;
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
    test_contracts();
    test_formalize_fallback();
    bench_catalog(root);
    char command[128];
    (void)snprintf(command, sizeof(command), "rm -rf '%s'", root);
    if (system(command) != 0) return 1;
    puts("orchestration unit tests passed");
    return 0;
}
