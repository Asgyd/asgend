/* Orchestrator building blocks (spec §4–§6): instruction templates, decision
 * calls with validated JSON, resource catalogs, task classification and the
 * flexible agent profile.
 */
#ifndef ASGEND_ORCHESTRATION_H
#define ASGEND_ORCHESTRATION_H

#include "runtime.h"

/* ---- Instruction templates (instructions.c) ---- */

/* Copy the built-in instruction templates into instructions_dir; existing
   files (user edits) are never overwritten. */
int instructions_seed(Runtime *rt, char *err, size_t err_size);
int instructions_seed_dir(const char *dir, char *err, size_t err_size);
/* Instruction text by relative name ("select_skills.md"): the user's file,
   else the built-in template. Caller frees; NULL if neither exists. */
char *instructions_load(Runtime *rt, const char *name);
/* Replace each {{KEY}} with its value; unknown placeholders stay as they are. */
char *template_render(const char *text, const char *const *keys, const char *const *values, size_t count);
/* First complete JSON object in model text (plain or inside a ```json fence). */
json_object *json_object_from_model_text(const char *text);

/* ---- Decision model calls (instructions.c) ---- */

/* Return false and explain in `why` when the answer violates the schema. */
typedef bool (*DecisionValidator)(json_object *answer, void *ctx, char *why, size_t why_size);

typedef struct {
    int attempts;         /* model calls made */
    bool model_used;      /* the decision model answered at least once */
    bool valid;           /* the returned object passed the validator */
    char error[384];      /* last failure: transport error or validation reason */
} DecisionOutcome;

bool decision_model_available(Runtime *rt);
/* Ask the decision model with `prompt` (a rendered instruction). Invalid
   answers are returned to the model with the reason, up to `max_attempts`
   calls. Returns the validated object (caller owns) or NULL. */
json_object *decision_json(Runtime *rt, const char *instruction, const char *prompt, int max_attempts,
                           DecisionValidator validate, void *ctx, DecisionOutcome *outcome);
/* The same loop for any model and system text (planning model stages). */
json_object *model_json(Runtime *rt, const char *model_id, bool decision, const char *system, const char *prompt,
                        int max_attempts, DecisionValidator validate, void *ctx, DecisionOutcome *outcome);

/* ---- Resource catalogs (resources.c) ---- */

typedef enum {
    CATALOG_SKILLS, CATALOG_SYSTEM_PROMPTS, CATALOG_MCP, CATALOG_KNOWLEDGE, CATALOG_TASK_TYPES, CATALOG_COUNT
} CatalogKind;

#define CATALOG_MAX_ENTRIES 512

typedef struct {
    char path[AO_MAX_PATH];     /* relative to the catalog directory; the selection id */
    char title[160];
    char description[400];
    char *preview;              /* first lines shown to the decision model */
    char *content;              /* full text (bounded) */
    char server[AO_MAX_NAME];   /* CATALOG_MCP: the MCP server this entry grants */
} CatalogEntry;

typedef struct {
    CatalogKind kind;
    CatalogEntry *entries;
    size_t count;
} Catalog;

const char *catalog_kind_name(CatalogKind kind);
/* Scan the live directory (and, for MCP, the running servers). */
int catalog_load(Runtime *rt, CatalogKind kind, Catalog *catalog, char *err, size_t err_size);
void catalog_free(Catalog *catalog);
ssize_t catalog_find(const Catalog *catalog, const char *path);
/* BM25 ranking of entries against `text`; writes up to `limit` indices,
   best first, of entries that match at least one term. Returns the count. */
size_t catalog_rank(const Catalog *catalog, const char *text, size_t *order, size_t limit);
/* {{FILES}}: "### FILE: path", title, description and preview of each entry in `order`. */
char *catalog_render_files(const Catalog *catalog, const size_t *order, size_t count);
json_object *resources_status_json(Runtime *rt);

/* ---- Task classification (classify.c) ---- */

typedef struct {
    char task_class[8];     /* low | medium | high */
    char task_type[64];     /* a file stem from instructions/task_types */
    char tier[16];          /* ultra-fast | fast | medium | high */
    char rationale[512];
    char mode[24];          /* model | fallback_heuristic | heuristic */
    int attempts;
} TaskClass;

/* Classify with classify_task.md; falls back to heuristics. Returns the
   classification record (caller owns). */
json_object *classify_task(Runtime *rt, const char *task, TaskClass *out);
void classify_heuristic(const char *task, TaskClass *out);
bool task_class_valid(const char *value);
bool task_tier_valid(const char *value);

/* ---- Flexible agent profile (profile.c) ---- */

/* Four parallel selections (skills, system prompts, MCP, knowledge) and the
   assembled agent. Returns the profile record (caller owns) or NULL. */
json_object *profile_build(Runtime *rt, const char *task_id, const char *task, const TaskClass *task_class,
                           Agent *agent, char *err, size_t err_size);
/* ---- Formalization, routing, downscale, verification (formalize.c) ---- */

/* 0..3 for ultra-fast..high, -1 when unknown. */
int tier_rank(const char *tier);
/* Contract {inputs, outputs, acceptance, constraints}: arrays of strings (spec §5.4). */
bool contract_valid(json_object *contract, char *why, size_t why_size);
json_object *contract_normalize(json_object *contract);
char *contract_render(json_object *contract);
/* Reviewed steps -> subtasks {subtask_id, title, task, kind, tier, depends_on,
   contract, routing, downscaled_from?}. `planner` is the planning model id
   ("" = legacy endpoint, NULL = none: deterministic fallback). */
json_object *formalize_task(Runtime *rt, const char *task_id, const char *task, const TaskClass *task_class,
                            json_object *steps, const char *planner, json_object **record);
/* {passed, summary, issues, mode, attempts} for a high-class task. */
json_object *verify_task(Runtime *rt, const char *task_id, const char *task, const TaskClass *task_class,
                         json_object *agent_results, const char *planner);

/* Rebuild the agent from a saved profile record without model calls. */
int profile_restore(Runtime *rt, json_object *profile, Agent *agent, char *err, size_t err_size);
/* Function schemas the model may call, and the call itself (MCP). */
json_object *agent_function_schemas(Runtime *rt, const Agent *agent);
/* Connector hooks (pre_select/post_select): add catalog paths to the
   selections, drop functions, change the model; the agent is rebuilt. */
int profile_adjust(Runtime *rt, json_object *profile, json_object *add, json_object *remove_functions, const char *model_id,
                   Agent *agent, char *err, size_t err_size);
char *agent_function_call(Runtime *rt, const Agent *agent, const char *name, json_object *arguments,
                          char *err, size_t err_size);

#endif
