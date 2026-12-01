/* Task classification (spec §4.2): class, type and model tier.
 * The decision model answers with classify_task.md; an invalid answer is
 * retried, then replaced by the keyword heuristic below.
 */
#include "orchestration.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static const char *const CLASSES[] = {"low", "medium", "high"};
static const char *const TIERS[] = {"ultra-fast", "fast", "medium", "high"};

static bool in_list(const char *value, const char *const *list, size_t count) {
    for (size_t i = 0; value && i < count; ++i) if (!strcmp(value, list[i])) return true;
    return false;
}

bool task_class_valid(const char *value) { return in_list(value, CLASSES, 3); }
bool task_tier_valid(const char *value) { return in_list(value, TIERS, 4); }

static bool has_any(const char *text, const char *const *words, size_t count) {
    for (size_t i = 0; i < count; ++i) if (strcasestr(text, words[i])) return true;
    return false;
}

/* Lower-case copy: ASCII via strcasestr later, Cyrillic А-Я/Ё mapped here
   (strcasestr does not fold non-ASCII letters). */
static char *fold_cyrillic(const char *text) {
    size_t n = strlen(text);
    unsigned char *out = malloc(n + 1);
    if (!out) return NULL;
    memcpy(out, text, n + 1);
    for (size_t i = 0; i + 1 < n; ++i) {
        unsigned char a = out[i], b = out[i + 1];
        if (a == 0xD0 && b >= 0x90 && b <= 0x9F) out[i + 1] = (unsigned char)(b + 0x20);          /* А-П -> а-п */
        else if (a == 0xD0 && b >= 0xA0 && b <= 0xAF) { out[i] = 0xD1; out[i + 1] = (unsigned char)(b - 0x20); } /* Р-Я -> р-я */
        else if (a == 0xD0 && b == 0x81) { out[i] = 0xD1; out[i + 1] = 0x91; }                    /* Ё -> ё */
    }
    return (char *)out;
}

void classify_heuristic(const char *task, TaskClass *out) {
    static const char *const summary_words[] = {"summarize", "summarise", "summary", "extract", "key points", "transcript",
                                                "tl;dr", "кратко", "резюм", "выдели главное", "сожми"};
    static const char *const planning_words[] = {"architecture", "plan", "design", "ambiguous", "strategy", "compare",
                                                 "trade-off", "tradeoff", "decompose", "multi-step", "requirements",
                                                 "архитектур", "спланир", "планир", "план ", "проектир", "декомпоз",
                                                 "требован", "сравни"};
    static const char *const reasoning_words[] = {"calculate", "compute", "equation", "prove", "evaluate", "analyze",
                                                  "analyse", "investigate", "research", "анализ", "исслед", "докаж"};
    static const char *const code_words[] = {"implement", "write", "create", "build", "modify", "patch", "refactor",
                                             "code", "function", "реализ", "напиш", "код", "функци"};
    static const char *const review_words[] = {"review", "audit", "ревью", "проверь код"};
    static const char *const test_words[] = {"test", "тест"};
    static const char *const error_words[] = {"error", "crash", "fails", "failing", "bug", "debug", "stack trace", "segfault",
                                              "ошибк", "падает", "сбой"};
    static const char *const verify_words[] = {"verify", "check that", "acceptance", "провер"};
    char *folded = fold_cyrillic(task ? task : "");
    const char *text = folded ? folded : (task ? task : "");
    size_t length = strlen(text), newlines = 0;
    for (const char *p = text; *p; ++p) newlines += *p == '\n';

    bool summary = has_any(text, summary_words, sizeof(summary_words) / sizeof(*summary_words));
    bool planning = has_any(text, planning_words, sizeof(planning_words) / sizeof(*planning_words));
    bool reasoning = has_any(text, reasoning_words, sizeof(reasoning_words) / sizeof(*reasoning_words));
    bool code = has_any(text, code_words, sizeof(code_words) / sizeof(*code_words));

    const char *type = "analysis";
    if (summary) type = "summary";
    else if (has_any(text, error_words, sizeof(error_words) / sizeof(*error_words))) type = "error_analysis";
    else if (has_any(text, review_words, sizeof(review_words) / sizeof(*review_words))) type = "code_review";
    else if (has_any(text, test_words, sizeof(test_words) / sizeof(*test_words))) type = "testing";
    else if (planning) type = strcasestr(text, "decompos") || strcasestr(text, "декомпоз") ? "decomposition" : "plan";
    else if (code) type = "code_writing";
    else if (has_any(text, verify_words, sizeof(verify_words) / sizeof(*verify_words))) type = "final_verification";

    const char *tier = "fast", *why = "A short, direct request.";
    if ((summary && length >= 1200) || length >= 12000) { tier = "ultra-fast"; why = "Long input to summarize or extract from."; }
    else if (planning || reasoning || length >= 700 || newlines >= 4) { tier = "high"; why = "Planning, reasoning or a structurally complex task."; }
    else if (summary) { tier = "ultra-fast"; why = "Summarization or extraction."; }
    else if (code || length >= 140 || newlines >= 2) { tier = "medium"; why = "Implementation or moderate detail."; }

    const char *task_class = "medium";
    if (!planning && !reasoning && length < 200 && newlines == 0) task_class = "low";
    else if ((planning && (length >= 400 || newlines >= 3)) || length >= 2000) task_class = "high";

    *out = (TaskClass){0};
    (void)snprintf(out->task_class, sizeof(out->task_class), "%s", task_class);
    (void)snprintf(out->task_type, sizeof(out->task_type), "%s", type);
    (void)snprintf(out->tier, sizeof(out->tier), "%s", tier);
    (void)snprintf(out->rationale, sizeof(out->rationale), "%s", why);
    (void)snprintf(out->mode, sizeof(out->mode), "heuristic");
    free(folded);
}

typedef struct { const Catalog *types; } ClassifyContext;

static bool type_known(const Catalog *types, const char *type) {
    if (!types->count) return true; /* no reference available: accept any identifier */
    char path[96];
    (void)snprintf(path, sizeof(path), "%.80s.md", type);
    return catalog_find(types, path) >= 0;
}

static bool validate_classification(json_object *answer, void *ctx_ptr, char *why, size_t why_size) {
    const ClassifyContext *ctx = ctx_ptr;
    json_object *value = NULL;
    const char *fields[] = {"class", "type", "tier"};
    for (size_t i = 0; i < 3; ++i)
        if (!json_object_object_get_ex(answer, fields[i], &value) || !json_object_is_type(value, json_type_string)) {
            (void)snprintf(why, why_size, "field \"%s\" must be a string", fields[i]);
            return false;
        }
    const char *task_class = json_object_get_string(json_object_object_get(answer, "class"));
    const char *type = json_object_get_string(json_object_object_get(answer, "type"));
    const char *tier = json_object_get_string(json_object_object_get(answer, "tier"));
    if (!task_class_valid(task_class)) { (void)snprintf(why, why_size, "class must be low, medium or high"); return false; }
    if (!task_tier_valid(tier)) { (void)snprintf(why, why_size, "tier must be ultra-fast, fast, medium or high"); return false; }
    if (!*type || strlen(type) >= 64 || strchr(type, '/') || !type_known(ctx->types, type)) {
        (void)snprintf(why, why_size, "type \"%.60s\" is not one of the listed task types", type);
        return false;
    }
    return true;
}

static char *classification_schema(const Catalog *types) {
    size_t cap = 1024;
    for (size_t i = 0; i < types->count; ++i) cap += strlen(types->entries[i].path) + 4;
    char *schema = malloc(cap);
    if (!schema) return NULL;
    size_t used = (size_t)snprintf(schema, cap,
        "{\"type\":\"object\",\"required\":[\"class\",\"type\",\"tier\",\"rationale\"],\"properties\":{"
        "\"class\":{\"enum\":[\"low\",\"medium\",\"high\"]},\"type\":{\"enum\":[");
    for (size_t i = 0; i < types->count; ++i) {
        int n = snprintf(schema + used, cap - used, "%s\"%.*s\"", i ? "," : "",
                         (int)strlen(types->entries[i].path) - 3, types->entries[i].path);
        if (n > 0) used += (size_t)n;
    }
    (void)snprintf(schema + used, cap - used,
                   "]},\"tier\":{\"enum\":[\"ultra-fast\",\"fast\",\"medium\",\"high\"]},\"rationale\":{\"type\":\"string\"}}}");
    return schema;
}

static json_object *record_for(const TaskClass *c, const char *error) {
    json_object *record = json_object_new_object();
    if (!record) return NULL;
    json_object_object_add(record, "class", json_object_new_string(c->task_class));
    json_object_object_add(record, "type", json_object_new_string(c->task_type));
    json_object_object_add(record, "tier", json_object_new_string(c->tier));
    json_object_object_add(record, "rationale", json_object_new_string(c->rationale));
    json_object_object_add(record, "mode", json_object_new_string(c->mode));
    json_object_object_add(record, "attempts", json_object_new_int(c->attempts));
    if (error && *error) json_object_object_add(record, "model_error", json_object_new_string(error));
    return record;
}

json_object *classify_task(Runtime *rt, const char *task, TaskClass *out) {
    classify_heuristic(task, out);
    if (!decision_model_available(rt)) return record_for(out, NULL);

    Catalog types;
    if (catalog_load(rt, CATALOG_TASK_TYPES, &types, NULL, 0) != 0) return record_for(out, NULL);
    char *instruction = instructions_load(rt, "classify_task.md");
    size_t *all = calloc(types.count + 1, sizeof(size_t));
    for (size_t i = 0; all && i < types.count; ++i) all[i] = i;
    char *files = all ? catalog_render_files(&types, all, types.count) : NULL;
    char *schema = classification_schema(&types);
    const char *keys[] = {"TASK", "TASK_CLASS", "TASK_TYPE", "FILES", "OUTPUT_SCHEMA"};
    const char *values[] = {task, "", "", files, schema};
    char *prompt = instruction && files && schema ? template_render(instruction, keys, values, 5) : NULL;

    DecisionOutcome outcome = {0};
    ClassifyContext ctx = {.types = &types};
    int attempts = rt->config.orchestrator_selection_retries + 1;
    json_object *answer = prompt ? decision_json(rt, "classify_task", prompt, attempts, validate_classification, &ctx, &outcome) : NULL;
    bool answered = answer != NULL;
    if (answered) {
        (void)snprintf(out->task_class, sizeof(out->task_class), "%s", json_object_get_string(json_object_object_get(answer, "class")));
        (void)snprintf(out->task_type, sizeof(out->task_type), "%s", json_object_get_string(json_object_object_get(answer, "type")));
        (void)snprintf(out->tier, sizeof(out->tier), "%s", json_object_get_string(json_object_object_get(answer, "tier")));
        json_object *why = NULL;
        out->rationale[0] = '\0';
        if (json_object_object_get_ex(answer, "rationale", &why) && json_object_is_type(why, json_type_string))
            (void)snprintf(out->rationale, sizeof(out->rationale), "%s", json_object_get_string(why));
        (void)snprintf(out->mode, sizeof(out->mode), "model");
        json_object_put(answer);
    } else {
        (void)snprintf(out->mode, sizeof(out->mode), "fallback_heuristic");
        fprintf(stderr, "decision model classification failed; using heuristics: %s\n",
                outcome.error[0] ? outcome.error : "instruction unavailable");
    }
    out->attempts = outcome.attempts;
    free(prompt); free(schema); free(files); free(all); free(instruction);
    catalog_free(&types);
    return record_for(out, answered ? NULL : (outcome.error[0] ? outcome.error : "classification instruction unavailable"));
}
