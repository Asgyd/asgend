/* Formalization loop (spec §5.2), per-subtask routing and the downscale rule
 * (§4.2), final verification for high-class tasks.
 *
 * formalize.md      planning model: reviewed steps -> subtasks with contracts
 * route_agent.md    decision model, one call per subtask in parallel: tier
 * check_downscale.md planning model: an intellectual subtask routed below the
 *                   planner's tier is split until the weaker model can do it
 * final_verification.md planning model: results against the original goal
 * Every answer is validated; invalid answers are retried with the reason and
 * then replaced by a deterministic fallback, so the pipeline always proceeds.
 */
#include "orchestration.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_SUBTASKS 16
#define MAX_CONTRACT_ITEMS 8
#define MAX_TEXT 6000

static const char *const CONTRACT_KEYS[4] = {"inputs", "outputs", "acceptance", "constraints"};
static const char *const TIERS[4] = {"ultra-fast", "fast", "medium", "high"};

/* Length of an array; 0 for NULL or any other type (json-c asserts otherwise). */
static size_t array_len(json_object *array) {
    return json_object_is_type(array, json_type_array) ? json_object_array_length(array) : 0;
}

static void set_error(char *dst, size_t cap, const char *message) {
    if (dst && cap) (void)snprintf(dst, cap, "%s", message);
}

static const char *str(json_object *obj, const char *key) {
    json_object *value = NULL;
    return json_object_object_get_ex(obj, key, &value) && json_object_is_type(value, json_type_string)
         ? json_object_get_string(value) : NULL;
}

int tier_rank(const char *tier) {
    for (int i = 0; i < 4; ++i) if (tier && !strcmp(tier, TIERS[i])) return i;
    return -1;
}

static int attempts_for(Runtime *rt) { return rt->config.orchestrator_selection_retries + 1; }

static char *planner_system(const char *instruction) {
    char buffer[256];
    (void)snprintf(buffer, sizeof(buffer),
                   "You are the ASGEND planning model. Instruction: %s. Answer with one JSON object and nothing else.", instruction);
    return string_duplicate(buffer);
}

/* Render an instruction template; NULL when the template is missing. */
static char *render(Runtime *rt, const char *name, const char *task, const char *cls, const char *type,
                    const char *files, const char *schema) {
    char *text = instructions_load(rt, name);
    if (!text) return NULL;
    const char *keys[] = {"TASK", "TASK_CLASS", "TASK_TYPE", "FILES", "OUTPUT_SCHEMA"};
    const char *values[] = {task, cls, type, files ? files : "", schema};
    char *out = template_render(text, keys, values, 5);
    free(text);
    return out;
}

/* ---- contracts ---- */

static bool valid_string_array(json_object *array, size_t max_items, size_t max_len, bool allow_missing) {
    if (!array) return allow_missing;
    if (!json_object_is_type(array, json_type_array) || json_object_array_length(array) > max_items) return false;
    for (size_t i = 0; i < json_object_array_length(array); ++i) {
        json_object *item = json_object_array_get_idx(array, i);
        if (!json_object_is_type(item, json_type_string) || strlen(json_object_get_string(item)) > max_len) return false;
    }
    return true;
}

bool contract_valid(json_object *contract, char *why, size_t why_size) {
    if (!json_object_is_type(contract, json_type_object)) { set_error(why, why_size, "contract must be an object"); return false; }
    for (int i = 0; i < 4; ++i) {
        json_object *array = NULL;
        (void)json_object_object_get_ex(contract, CONTRACT_KEYS[i], &array);
        if (!valid_string_array(array, 32, 2000, true)) {
            if (why && why_size) (void)snprintf(why, why_size, "contract.%s must be an array of at most 32 strings", CONTRACT_KEYS[i]);
            return false;
        }
    }
    return true;
}

/* A normalized copy with all four arrays present. */
json_object *contract_normalize(json_object *contract) {
    json_object *out = json_object_new_object();
    for (int i = 0; out && i < 4; ++i) {
        json_object *array = NULL;
        (void)json_object_object_get_ex(contract, CONTRACT_KEYS[i], &array);
        json_object_object_add(out, CONTRACT_KEYS[i], array ? json_object_get(array) : json_object_new_array());
    }
    return out;
}

/* "Inputs:\n- a\n..." for the agent instruction; empty sections are omitted. */
char *contract_render(json_object *contract) {
    static const char *const labels[4] = {"Inputs", "Expected outputs", "Acceptance checks", "Constraints"};
    size_t cap = 64;
    for (int i = 0; i < 4; ++i) {
        json_object *array = json_object_object_get(contract, CONTRACT_KEYS[i]);
        for (size_t j = 0; j < array_len(array); ++j)
            cap += strlen(json_object_get_string(json_object_array_get_idx(array, j))) + 4;
        cap += 32;
    }
    char *out = malloc(cap);
    if (!out) return NULL;
    size_t used = 0;
    out[0] = '\0';
    for (int i = 0; i < 4; ++i) {
        json_object *array = json_object_object_get(contract, CONTRACT_KEYS[i]);
        if (!array_len(array)) continue;
        used += (size_t)snprintf(out + used, cap - used, "%s%s:\n", used ? "\n" : "", labels[i]);
        for (size_t j = 0; j < array_len(array); ++j)
            used += (size_t)snprintf(out + used, cap - used, "- %s\n", json_object_get_string(json_object_array_get_idx(array, j)));
    }
    return out;
}

/* ---- formalize.md ---- */

static const char *FORMALIZE_SCHEMA =
    "{\"type\":\"object\",\"required\":[\"subtasks\"],\"properties\":{\"subtasks\":{\"type\":\"array\",\"minItems\":1,"
    "\"maxItems\":12,\"items\":{\"type\":\"object\",\"required\":[\"title\",\"task\",\"kind\",\"depends_on\",\"contract\"],"
    "\"properties\":{\"title\":{\"type\":\"string\"},\"task\":{\"type\":\"string\"},"
    "\"kind\":{\"enum\":[\"intellectual\",\"routine\"]},\"depends_on\":{\"type\":\"array\",\"items\":{\"type\":\"integer\"}},"
    "\"contract\":{\"type\":\"object\",\"properties\":{\"inputs\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}},"
    "\"outputs\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}},\"acceptance\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}},"
    "\"constraints\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}}}}}}}}}";

static bool validate_formalization(json_object *answer, void *ctx, char *why, size_t why_size) {
    (void)ctx;
    json_object *subtasks = NULL;
    if (!json_object_object_get_ex(answer, "subtasks", &subtasks) || !json_object_is_type(subtasks, json_type_array) ||
        json_object_array_length(subtasks) < 1 || json_object_array_length(subtasks) > 12) {
        set_error(why, why_size, "subtasks must be an array of 1..12 objects"); return false;
    }
    for (size_t i = 0; i < json_object_array_length(subtasks); ++i) {
        json_object *item = json_object_array_get_idx(subtasks, i), *deps = NULL;
        const char *title = str(item, "title"), *task = str(item, "task"), *kind = str(item, "kind");
        if (!title || !*title || !task || !*task || strlen(task) > MAX_TEXT) {
            (void)snprintf(why, why_size, "subtask %zu needs a non-empty title and task (at most %d characters)", i, MAX_TEXT);
            return false;
        }
        if (!kind || (strcmp(kind, "intellectual") && strcmp(kind, "routine"))) {
            (void)snprintf(why, why_size, "subtask %zu: kind must be intellectual or routine", i); return false;
        }
        if (!json_object_object_get_ex(item, "depends_on", &deps) || !json_object_is_type(deps, json_type_array)) {
            (void)snprintf(why, why_size, "subtask %zu: depends_on must be an array", i); return false;
        }
        for (size_t d = 0; d < json_object_array_length(deps); ++d) {
            json_object *dep = json_object_array_get_idx(deps, d);
            if (!json_object_is_type(dep, json_type_int) || json_object_get_int(dep) < 0 || (size_t)json_object_get_int(dep) >= i) {
                (void)snprintf(why, why_size, "subtask %zu: depends_on may name only earlier subtasks", i); return false;
            }
        }
        json_object *contract = NULL;
        char reason[160];
        if (!json_object_object_get_ex(item, "contract", &contract) || !contract_valid(contract, reason, sizeof(reason))) {
            (void)snprintf(why, why_size, "subtask %zu: %s", i, json_object_object_get_ex(item, "contract", NULL) ? reason : "contract is required");
            return false;
        }
        for (int k = 0; k < 4; ++k)
            if (!valid_string_array(json_object_object_get(contract, CONTRACT_KEYS[k]), MAX_CONTRACT_ITEMS, 2000, true)) {
                (void)snprintf(why, why_size, "subtask %zu: contract.%s may hold at most %d items", i, CONTRACT_KEYS[k], MAX_CONTRACT_ITEMS);
                return false;
            }
    }
    return true;
}

static json_object *string_list(const char *one) {
    json_object *array = json_object_new_array();
    if (array && one && *one) json_object_array_add(array, json_object_new_string(one));
    return array;
}

/* Deterministic formalization: one subtask per reviewed step, in order. */
static json_object *fallback_subtasks(json_object *steps) {
    json_object *subtasks = json_object_new_array();
    for (size_t i = 0; subtasks && i < array_len(steps); ++i) {
        json_object *step = json_object_array_get_idx(steps, i), *item = json_object_new_object(), *deps = json_object_new_array();
        json_object *contract = json_object_new_object();
        const char *title = str(step, "title"), *instruction = str(step, "instruction"), *criteria = str(step, "acceptance_criteria");
        json_object_object_add(item, "title", json_object_new_string(title ? title : "Step"));
        json_object_object_add(item, "task", json_object_new_string(instruction && *instruction ? instruction : (title ? title : "Step")));
        json_object_object_add(item, "kind", json_object_new_string("routine"));
        if (i > 0) json_object_array_add(deps, json_object_new_int((int)i - 1));
        json_object_object_add(item, "depends_on", deps);
        json_object_object_add(contract, "inputs", json_object_new_array());
        json_object_object_add(contract, "outputs", string_list(title));
        json_object_object_add(contract, "acceptance", string_list(criteria ? criteria : "The output satisfies the instruction."));
        json_object_object_add(contract, "constraints", json_object_new_array());
        json_object_object_add(item, "contract", contract);
        json_object_array_add(subtasks, item);
    }
    return subtasks;
}

/* ---- route_agent.md (decision model, parallel) ---- */

typedef struct {
    Runtime *rt;
    const char *task_id;
    json_object *subtask;
    const TaskClass *parent;
    char tier[16];
    char mode[24];
    int attempts;
} Route;

static bool validate_route(json_object *answer, void *ctx, char *why, size_t why_size) {
    (void)ctx;
    if (tier_rank(str(answer, "tier")) < 0) { set_error(why, why_size, "tier must be ultra-fast, fast, medium or high"); return false; }
    return true;
}

static char *subtask_text(json_object *subtask) {
    char *contract = contract_render(json_object_object_get(subtask, "contract"));
    const char *title = str(subtask, "title"), *task = str(subtask, "task");
    size_t cap = strlen(title ? title : "") + strlen(task ? task : "") + strlen(contract ? contract : "") + 16;
    char *out = malloc(cap);
    if (out) (void)snprintf(out, cap, "%s\n%s\n\n%s", title ? title : "", task ? task : "", contract ? contract : "");
    free(contract);
    return out;
}

static void *run_route(void *arg) {
    Route *r = arg;
    if (r->task_id) llm_set_active_task(r->task_id);
    (void)snprintf(r->tier, sizeof(r->tier), "%s", r->parent->tier);
    (void)snprintf(r->mode, sizeof(r->mode), "inherited");
    if (!decision_model_available(r->rt)) return NULL;
    char *text = subtask_text(r->subtask);
    char *prompt = text ? render(r->rt, "route_agent.md", text, str(r->subtask, "kind"), r->parent->task_type, NULL,
        "{\"type\":\"object\",\"required\":[\"tier\",\"rationale\"],\"properties\":{\"tier\":{\"enum\":[\"ultra-fast\",\"fast\",\"medium\",\"high\"]},\"rationale\":{\"type\":\"string\"}}}") : NULL;
    DecisionOutcome outcome = {0};
    json_object *answer = prompt ? decision_json(r->rt, "route_agent", prompt, attempts_for(r->rt), validate_route, NULL, &outcome) : NULL;
    r->attempts = outcome.attempts;
    if (answer) {
        (void)snprintf(r->tier, sizeof(r->tier), "%s", str(answer, "tier"));
        (void)snprintf(r->mode, sizeof(r->mode), "model");
        json_object_put(answer);
    } else {
        (void)snprintf(r->mode, sizeof(r->mode), "fallback_inherited");
    }
    free(prompt);
    free(text);
    return NULL;
}

static void route_all(Runtime *rt, const char *task_id, json_object *subtasks, const TaskClass *parent) {
    size_t n = json_object_array_length(subtasks);
    Route routes[MAX_SUBTASKS];
    pthread_t threads[MAX_SUBTASKS];
    bool started[MAX_SUBTASKS] = {false};
    if (n > MAX_SUBTASKS) n = MAX_SUBTASKS;
    for (size_t i = 0; i < n; ++i) {
        routes[i] = (Route){.rt = rt, .task_id = task_id, .subtask = json_object_array_get_idx(subtasks, i), .parent = parent};
        started[i] = pthread_create(&threads[i], NULL, run_route, &routes[i]) == 0;
    }
    for (size_t i = 0; i < n; ++i) {
        if (started[i]) (void)pthread_join(threads[i], NULL);
        else (void)run_route(&routes[i]);
        json_object *item = routes[i].subtask;
        json_object_object_add(item, "tier", json_object_new_string(routes[i].tier));
        json_object *routing = json_object_new_object();
        json_object_object_add(routing, "mode", json_object_new_string(routes[i].mode));
        json_object_object_add(routing, "attempts", json_object_new_int(routes[i].attempts));
        json_object_object_add(item, "routing", routing);
    }
}

/* ---- check_downscale.md ---- */

static bool validate_downscale(json_object *answer, void *ctx, char *why, size_t why_size) {
    (void)ctx;
    json_object *feasible = NULL, *steps = NULL;
    if (!json_object_object_get_ex(answer, "feasible", &feasible) || !json_object_is_type(feasible, json_type_boolean)) {
        set_error(why, why_size, "feasible must be a boolean"); return false;
    }
    if (json_object_get_boolean(feasible)) return true;
    if (!json_object_object_get_ex(answer, "steps", &steps) || !json_object_is_type(steps, json_type_array) ||
        json_object_array_length(steps) < 2 || json_object_array_length(steps) > 5) {
        set_error(why, why_size, "when not feasible, steps must hold 2..5 smaller steps"); return false;
    }
    for (size_t i = 0; i < json_object_array_length(steps); ++i) {
        json_object *step = json_object_array_get_idx(steps, i);
        const char *title = str(step, "title"), *task = str(step, "task"), *acceptance = str(step, "acceptance");
        if (!title || !*title || !task || !*task || strlen(task) > MAX_TEXT || !acceptance) {
            (void)snprintf(why, why_size, "step %zu needs title, task and acceptance strings", i); return false;
        }
    }
    return true;
}

static const char *DOWNSCALE_SCHEMA =
    "{\"type\":\"object\",\"required\":[\"feasible\",\"reason\"],\"properties\":{\"feasible\":{\"type\":\"boolean\"},"
    "\"reason\":{\"type\":\"string\"},\"steps\":{\"type\":\"array\",\"minItems\":2,\"maxItems\":5,\"items\":{\"type\":\"object\","
    "\"required\":[\"title\",\"task\",\"acceptance\"],\"properties\":{\"title\":{\"type\":\"string\"},\"task\":{\"type\":\"string\"},"
    "\"acceptance\":{\"type\":\"string\"}}}}}}";

/* Split subtasks that a weaker model cannot do. Returns the new array; the
   dependents of a split subtask then depend on its last part. */
static json_object *apply_downscale(Runtime *rt, const char *planner, const char *planner_tier, json_object *subtasks,
                                    json_object *checks) {
    size_t n = json_object_array_length(subtasks);
    json_object *out = json_object_new_array();
    int last_index[MAX_SUBTASKS * 5];
    char *system = planner_system("check_downscale");
    for (size_t i = 0; out && i < n; ++i) {
        json_object *item = json_object_array_get_idx(subtasks, i);
        json_object *split = NULL;
        const char *kind = str(item, "kind"), *tier = str(item, "tier");
        if (planner && system && kind && !strcmp(kind, "intellectual") && tier_rank(tier) < tier_rank(planner_tier)) {
            char *text = subtask_text(item);
            char *prompt = text ? render(rt, "check_downscale.md", text, tier, kind, NULL, DOWNSCALE_SCHEMA) : NULL;
            DecisionOutcome outcome = {0};
            json_object *answer = prompt ? model_json(rt, planner, false, system, prompt, attempts_for(rt),
                                                       validate_downscale, NULL, &outcome) : NULL;
            json_object *check = json_object_new_object();
            json_object_object_add(check, "subtask", json_object_new_string(str(item, "title")));
            json_object_object_add(check, "tier", json_object_new_string(tier));
            json_object_object_add(check, "mode", json_object_new_string(answer ? "model" : "fallback_keep"));
            json_object_object_add(check, "attempts", json_object_new_int(outcome.attempts));
            bool feasible = !answer || json_object_get_boolean(json_object_object_get(answer, "feasible"));
            json_object_object_add(check, "feasible", json_object_new_boolean(feasible));
            const char *reason = answer ? str(answer, "reason") : outcome.error;
            json_object_object_add(check, "reason", json_object_new_string(reason ? reason : ""));
            json_object_array_add(checks, check);
            if (answer && !feasible) split = json_object_get(json_object_object_get(answer, "steps"));
            json_object_put(answer);
            free(prompt);
            free(text);
        }
        /* Remap dependencies to the new positions. */
        json_object *deps = json_object_new_array();
        json_object *old_deps = json_object_object_get(item, "depends_on");
        for (size_t d = 0; d < array_len(old_deps); ++d) {
            int dep = json_object_get_int(json_object_array_get_idx(old_deps, d));
            if (dep >= 0 && (size_t)dep < i) json_object_array_add(deps, json_object_new_int(last_index[dep]));
        }
        if (!split) {
            json_object *copy = NULL;
            (void)json_object_deep_copy(item, &copy, NULL);
            json_object_object_add(copy, "depends_on", deps);
            json_object_array_add(out, copy);
        } else {
            size_t parts = json_object_array_length(split);
            for (size_t p = 0; p < parts; ++p) {
                json_object *step = json_object_array_get_idx(split, p), *part = json_object_new_object();
                json_object *contract = NULL;
                (void)json_object_deep_copy(json_object_object_get(item, "contract"), &contract, NULL);
                json_object_object_add(contract, "acceptance", string_list(str(step, "acceptance")));
                json_object_object_add(part, "title", json_object_new_string(str(step, "title")));
                json_object_object_add(part, "task", json_object_new_string(str(step, "task")));
                json_object_object_add(part, "kind", json_object_new_string("routine"));
                json_object_object_add(part, "tier", json_object_new_string(tier));
                json_object_object_add(part, "routing", json_object_get(json_object_object_get(item, "routing")));
                json_object_object_add(part, "downscaled_from", json_object_new_string(str(item, "title")));
                json_object_object_add(part, "contract", contract);
                if (p == 0) json_object_object_add(part, "depends_on", json_object_get(deps));
                else {
                    json_object *chain = json_object_new_array();
                    json_object_array_add(chain, json_object_new_int((int)json_object_array_length(out) - 1));
                    json_object_object_add(part, "depends_on", chain);
                }
                json_object_array_add(out, part);
            }
            json_object_put(deps);
            json_object_put(split);
        }
        last_index[i] = (int)json_object_array_length(out) - 1;
    }
    free(system);
    return out;
}

/* ---- entry point ---- */

json_object *formalize_task(Runtime *rt, const char *task_id, const char *task, const TaskClass *task_class,
                            json_object *steps, const char *planner, json_object **record) {
    *record = json_object_new_object();
    json_object *subtasks = NULL;
    DecisionOutcome outcome = {0};
    if (planner) {
        char *files = NULL, *system = planner_system("formalize");
        (void)json_to_string(steps, &files);
        char *prompt = files ? render(rt, "formalize.md", task, task_class->task_class, task_class->task_type, files, FORMALIZE_SCHEMA) : NULL;
        json_object *answer = prompt && system ? model_json(rt, planner, false, system, prompt, attempts_for(rt),
                                                            validate_formalization, NULL, &outcome) : NULL;
        if (answer) {
            subtasks = json_object_get(json_object_object_get(answer, "subtasks"));
            /* The schema lets the model omit empty contract arrays; store all four. */
            for (size_t i = 0; i < array_len(subtasks); ++i) {
                json_object *item = json_object_array_get_idx(subtasks, i);
                json_object_object_add(item, "contract", contract_normalize(json_object_object_get(item, "contract")));
            }
        }
        json_object_put(answer);
        free(prompt); free(files); free(system);
    }
    json_object_object_add(*record, "mode", json_object_new_string(subtasks ? "model" : "fallback_steps"));
    json_object_object_add(*record, "attempts", json_object_new_int(outcome.attempts));
    if (!subtasks) {
        if (planner && outcome.error[0]) {
            json_object_object_add(*record, "error", json_object_new_string(outcome.error));
            fprintf(stderr, "formalization failed; one subtask per reviewed step: %s\n", outcome.error);
        }
        subtasks = fallback_subtasks(steps);
    }
    while (json_object_array_length(subtasks) > MAX_SUBTASKS) (void)json_object_array_del_idx(subtasks, MAX_SUBTASKS, 1);

    route_all(rt, task_id, subtasks, task_class);
    json_object *checks = json_object_new_array();
    json_object *expanded = apply_downscale(rt, planner, "high", subtasks, checks);
    json_object_put(subtasks);
    while (json_object_array_length(expanded) > MAX_SUBTASKS) (void)json_object_array_del_idx(expanded, MAX_SUBTASKS, 1);
    json_object_object_add(*record, "downscale_checks", checks);

    for (size_t i = 0; i < json_object_array_length(expanded); ++i) {
        json_object *item = json_object_array_get_idx(expanded, i);
        char id[32];
        (void)snprintf(id, sizeof(id), "step-%zu", i + 1);
        json_object_object_add(item, "subtask_id", json_object_new_string(id));
        json_object *deps = json_object_object_get(item, "depends_on"), *ids = json_object_new_array();
        for (size_t d = 0; d < array_len(deps); ++d) {
            (void)snprintf(id, sizeof(id), "step-%d", json_object_get_int(json_object_array_get_idx(deps, d)) + 1);
            json_object_array_add(ids, json_object_new_string(id));
        }
        json_object_object_add(item, "depends_on", ids);
    }
    json_object_object_add(*record, "subtask_count", json_object_new_int((int)json_object_array_length(expanded)));
    return expanded;
}

/* ---- final_verification.md ---- */

static bool validate_verification(json_object *answer, void *ctx, char *why, size_t why_size) {
    (void)ctx;
    json_object *passed = NULL;
    if (!json_object_object_get_ex(answer, "passed", &passed) || !json_object_is_type(passed, json_type_boolean)) {
        set_error(why, why_size, "passed must be a boolean"); return false;
    }
    if (!str(answer, "summary")) { set_error(why, why_size, "summary must be a string"); return false; }
    if (!valid_string_array(json_object_object_get(answer, "issues"), 16, 2000, false)) {
        set_error(why, why_size, "issues must be an array of strings"); return false;
    }
    return true;
}

json_object *verify_task(Runtime *rt, const char *task_id, const char *task, const TaskClass *task_class,
                         json_object *agent_results, const char *planner) {
    (void)task_id;
    json_object *answer = NULL;
    DecisionOutcome outcome = {0};
    if (planner) {
        char *files = NULL, *system = planner_system("final_verification");
        (void)json_to_string(agent_results, &files);
        char *prompt = files ? render(rt, "final_verification.md", task, task_class->task_class, task_class->task_type, files,
            "{\"type\":\"object\",\"required\":[\"passed\",\"summary\",\"issues\"],\"properties\":{\"passed\":{\"type\":\"boolean\"},"
            "\"summary\":{\"type\":\"string\"},\"issues\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}}}}") : NULL;
        answer = prompt && system ? model_json(rt, planner, false, system, prompt, attempts_for(rt), validate_verification, NULL, &outcome) : NULL;
        free(prompt); free(files); free(system);
    }
    if (!answer) {
        /* Deterministic check: every subtask reports that it solved its part. */
        bool all_solved = array_len(agent_results) > 0;
        json_object *issues = json_object_new_array();
        for (size_t i = 0; i < array_len(agent_results); ++i) {
            json_object *row = json_object_array_get_idx(agent_results, i), *solved = NULL;
            if (!json_object_object_get_ex(row, "solved", &solved) || !json_object_get_boolean(solved)) {
                all_solved = false;
                char issue[160];
                (void)snprintf(issue, sizeof(issue), "%s is not reported as solved", str(row, "subtask_id") ? str(row, "subtask_id") : "a subtask");
                json_object_array_add(issues, json_object_new_string(issue));
            }
        }
        answer = json_object_new_object();
        json_object_object_add(answer, "passed", json_object_new_boolean(all_solved));
        json_object_object_add(answer, "summary", json_object_new_string(all_solved
            ? "Deterministic check: every subtask reports a solved result." : "Deterministic check: some subtasks are not solved."));
        json_object_object_add(answer, "issues", issues);
    }
    json_object_object_add(answer, "mode", json_object_new_string(outcome.valid ? "model" : "deterministic"));
    json_object_object_add(answer, "attempts", json_object_new_int(outcome.attempts));
    if (!outcome.valid && outcome.error[0]) json_object_object_add(answer, "model_error", json_object_new_string(outcome.error));
    return answer;
}
