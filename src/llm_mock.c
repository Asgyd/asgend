/* Deterministic in-process mock LLM (api_type = "mock").
 *
 * Produces an OpenAI-compatible SSE body that the core feeds through the real
 * stream parser, so events, tokens, calls and questions behave exactly as with
 * a remote provider. Scenarios are selected by the orchestrator stage (system
 * prompt) and by markers in the conversation:
 *   MOCK_THINKING                 reasoning tokens before the answer
 *   MOCK_CALL:<name>              one call of an offered function, then an answer
 *   MOCK_ARGS=<compact JSON>      arguments for that call
 *   MOCK_AGENT_QUESTIONS          agent asks two questions at once
 *   NEEDS_CLARIFICATION           decomposition stage 1 asks one question
 *   NEEDS_MULTIPLE_CLARIFICATIONS decomposition stage 1 asks two questions
 *   MOCK_CLASS= MOCK_TYPE= MOCK_TIER=  classify_task answer (defaults medium/code_writing/medium)
 *   MOCK_INVALID_CLASSIFICATION   invalid class until the retry message
 *   MOCK_SELECT_INVALID           a select_* answer outside the catalog, valid on retry
 *   MOCK_SELECT_ALWAYS_INVALID    select_* answers stay invalid (BM25 fallback)
 *   MOCK_REPORT_CONTEXT           agent answers with the *_MARKER_* tokens of its system prompt
 *   MOCK_REPORT_DEPS              agent answers {solved, result, compaction} with the prerequisite count
 *   MOCK_INTELLECTUAL             formalize marks subtasks intellectual (downscale checks run;
 *                                 a subtask containing "Implement" is split in two)
 *   MOCK_INVALID_FORMALIZATION    invalid formalization until the retry message
 *   MOCK_VERIFY_FAIL              final verification reports gaps
 * select_* answers pick catalog paths whose name occurs in the task text.
 * Answers already given ("User clarifications:") suppress questions.
 */
#include "runtime.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define MOCK_CHUNK_BYTES 24U

typedef struct {
    char *data;
    size_t length;
    size_t capacity;
    bool failed;
} SseBuffer;

static void sse_append(SseBuffer *out, const char *text) {
    size_t n = strlen(text);
    if (out->failed) return;
    if (out->length + n + 1 > out->capacity) {
        size_t capacity = out->capacity ? out->capacity : 1024;
        while (capacity < out->length + n + 1) capacity *= 2;
        char *grown = realloc(out->data, capacity);
        if (!grown) { out->failed = true; return; }
        out->data = grown;
        out->capacity = capacity;
    }
    memcpy(out->data + out->length, text, n + 1);
    out->length += n;
}

/* Emit one SSE event: data: {"choices":[{"delta":<delta>}]} */
static void sse_delta(SseBuffer *out, json_object *delta) {
    json_object *event = json_object_new_object();
    json_object *choices = json_object_new_array();
    json_object *choice = json_object_new_object();
    json_object_object_add(choice, "index", json_object_new_int(0));
    json_object_object_add(choice, "delta", delta);
    json_object_array_add(choices, choice);
    json_object_object_add(event, "choices", choices);
    sse_append(out, "data: ");
    sse_append(out, json_object_to_json_string_ext(event, JSON_C_TO_STRING_PLAIN));
    sse_append(out, "\n\n");
    json_object_put(event);
}

/* Split text into UTF-8-safe chunks of about MOCK_CHUNK_BYTES under one delta key. */
static size_t sse_text(SseBuffer *out, const char *key, const char *text) {
    size_t chunks = 0;
    for (const char *p = text; *p;) {
        size_t n = strlen(p) < MOCK_CHUNK_BYTES ? strlen(p) : MOCK_CHUNK_BYTES;
        while (n < strlen(p) && ((unsigned char)p[n] & 0xC0U) == 0x80U) ++n;
        json_object *delta = json_object_new_object();
        json_object_object_add(delta, key, json_object_new_string_len(p, (int)n));
        sse_delta(out, delta);
        p += n;
        ++chunks;
    }
    return chunks;
}

static void sse_finish(SseBuffer *out, size_t tokens) {
    char usage[128];
    (void)snprintf(usage, sizeof(usage), "data: {\"choices\":[],\"usage\":{\"completion_tokens\":%zu}}\n\n", tokens);
    sse_append(out, usage);
    sse_append(out, "data: [DONE]\n\n");
}

static const char *message_text(json_object *message) {
    json_object *content = NULL;
    if (!json_object_object_get_ex(message, "content", &content) || !json_object_is_type(content, json_type_string)) return "";
    return json_object_get_string(content);
}

static const char *role_of(json_object *message) {
    json_object *role = NULL;
    return json_object_object_get_ex(message, "role", &role) ? json_object_get_string(role) : "";
}

static const char *first_text(json_object *messages, const char *role, bool last) {
    size_t n = json_object_array_length(messages);
    for (size_t k = 0; k < n; ++k) {
        json_object *message = json_object_array_get_idx(messages, last ? n - 1 - k : k);
        if (strcmp(role_of(message), role) == 0) return message_text(message);
    }
    return "";
}

static bool any_text_contains(json_object *messages, const char *needle) {
    for (size_t i = 0; i < json_object_array_length(messages); ++i)
        if (strstr(message_text(json_object_array_get_idx(messages, i)), needle)) return true;
    return false;
}

/* True when an assistant message already called `name`. */
static bool already_called(json_object *messages, const char *name) {
    for (size_t i = 0; i < json_object_array_length(messages); ++i) {
        json_object *calls = NULL;
        if (!json_object_object_get_ex(json_object_array_get_idx(messages, i), "tool_calls", &calls)) continue;
        for (size_t j = 0; j < json_object_array_length(calls); ++j) {
            json_object *function = NULL, *fname = NULL;
            if (json_object_object_get_ex(json_object_array_get_idx(calls, j), "function", &function) &&
                json_object_object_get_ex(function, "name", &fname) && strcmp(json_object_get_string(fname), name) == 0)
                return true;
        }
    }
    return false;
}

static bool function_offered(json_object *functions, const char *name) {
    for (size_t i = 0; functions && i < json_object_array_length(functions); ++i) {
        json_object *function = NULL, *fname = NULL;
        if (json_object_object_get_ex(json_object_array_get_idx(functions, i), "function", &function) &&
            json_object_object_get_ex(function, "name", &fname) && strcmp(json_object_get_string(fname), name) == 0)
            return true;
    }
    return false;
}

static json_object *mock_question(const char *text, const char *const *ids, const char *const *labels, size_t count) {
    json_object *question = json_object_new_object();
    json_object *options = json_object_new_array();
    json_object_object_add(question, "question", json_object_new_string(text));
    for (size_t i = 0; i < count; ++i) {
        json_object *option = json_object_new_object();
        json_object_object_add(option, "id", json_object_new_string(ids[i]));
        json_object_object_add(option, "label", json_object_new_string(labels[i]));
        json_object_array_add(options, option);
    }
    json_object_object_add(question, "options", options);
    return question;
}

static json_object *mock_questions(bool two) {
    static const char *const where_ids[] = {"local", "lan", "remote"};
    static const char *const where_labels[] = {"Locally on this device", "On a node in the local network", "On a remote server"};
    static const char *const level_ids[] = {"unit", "full"};
    static const char *const level_labels[] = {"Unit tests only", "Full integration tests"};
    json_object *questions = json_object_new_array();
    json_object_array_add(questions, mock_question("Where should this be deployed?", where_ids, where_labels, 3));
    if (two) json_object_array_add(questions, mock_question("Which verification level is required?", level_ids, level_labels, 2));
    return questions;
}

static json_object *string_array(const char *const *items, size_t count) {
    json_object *array = json_object_new_array();
    for (size_t i = 0; i < count; ++i) json_object_array_add(array, json_object_new_string(items[i]));
    return array;
}

static json_object *mock_steps(void) {
    static const char *const steps[][3] = {
        {"Inspect inputs and constraints", "Review the task, inputs and constraints before changing anything.", "Requirements and assumptions are explicit."},
        {"Implement the requested change", "Implement the central requested behavior.", "The requested behavior is represented in the deliverable."},
        {"Run verification and report", "Run relevant checks, correct defects and describe remaining limitations.", "Checks have a recorded outcome and limitations are disclosed."},
    };
    json_object *array = json_object_new_array();
    for (size_t i = 0; i < 3; ++i) {
        json_object *step = json_object_new_object();
        json_object_object_add(step, "title", json_object_new_string(steps[i][0]));
        json_object_object_add(step, "instruction", json_object_new_string(steps[i][1]));
        json_object_object_add(step, "acceptance_criteria", json_object_new_string(steps[i][2]));
        json_object_array_add(array, step);
    }
    return array;
}

/* Text of a "## <name>" section of a rendered instruction, up to the next "## ". */
static char *section(const char *text, const char *name) {
    char header[64];
    (void)snprintf(header, sizeof(header), "## %s\n", name);
    const char *start = strstr(text, header);
    if (!start) return string_duplicate("");
    start += strlen(header);
    const char *end = strstr(start, "\n## ");
    size_t n = end ? (size_t)(end - start) : strlen(start);
    char *out = malloc(n + 1);
    if (!out) return NULL;
    memcpy(out, start, n);
    out[n] = '\0';
    return out;
}

static bool contains_ci(const char *haystack, const char *needle, size_t needle_len) {
    for (const char *p = haystack; *p; ++p)
        if (strncasecmp(p, needle, needle_len) == 0) return true;
    return false;
}

/* MARKER=value in the task text, e.g. MOCK_CLASS=high. */
static void marker_value(const char *text, const char *marker, char *out, size_t size, const char *fallback) {
    const char *at = strstr(text, marker);
    (void)snprintf(out, size, "%s", fallback);
    if (!at) return;
    at += strlen(marker);
    size_t n = strcspn(at, " \t\r\n,.;");
    if (n < size) { memcpy(out, at, n); out[n] = '\0'; }
}

/* classify_task.md: class/type/tier from MOCK_CLASS=, MOCK_TYPE=, MOCK_TIER= or defaults.
   MOCK_INVALID_CLASSIFICATION answers with an invalid class until it is told so. */
static json_object *mock_classification(json_object *messages) {
    const char *prompt = first_text(messages, "user", false);
    char *task = section(prompt, "Task");
    char task_class[16], type[64], tier[16];
    marker_value(task ? task : "", "MOCK_CLASS=", task_class, sizeof(task_class), "medium");
    marker_value(task ? task : "", "MOCK_TYPE=", type, sizeof(type), "code_writing");
    marker_value(task ? task : "", "MOCK_TIER=", tier, sizeof(tier), "medium");
    if (task && strstr(task, "MOCK_INVALID_CLASSIFICATION") && !any_text_contains(messages, "The previous answer was invalid"))
        (void)snprintf(task_class, sizeof(task_class), "enormous");
    free(task);
    json_object *out = json_object_new_object();
    json_object_object_add(out, "class", json_object_new_string(task_class));
    json_object_object_add(out, "type", json_object_new_string(type));
    json_object_object_add(out, "tier", json_object_new_string(tier));
    json_object_object_add(out, "rationale", json_object_new_string("mock classification"));
    return out;
}

/* select_*.md: every catalog path with a path component (3+ letters, not
   SKILL/README) that occurs in the task text, at most maxItems.
   MOCK_SELECT_INVALID: the first answer names a path outside the catalog.
   MOCK_SELECT_ALWAYS_INVALID: every answer does (forces the BM25 fallback). */
static json_object *mock_selection(json_object *messages) {
    const char *prompt = first_text(messages, "user", false);
    char *task = section(prompt, "Task");
    const char *max_marker = strstr(prompt, "\"maxItems\":");
    size_t max_items = max_marker ? (size_t)strtoul(max_marker + 11, NULL, 10) : 8;
    json_object *selected = json_object_new_array();
    bool invalid = task && (strstr(task, "MOCK_SELECT_ALWAYS_INVALID") ||
                            (strstr(task, "MOCK_SELECT_INVALID") && !any_text_contains(messages, "The previous answer was invalid")));
    if (invalid) json_object_array_add(selected, json_object_new_string("not-in-the-catalog.md"));
    for (const char *p = strstr(prompt, "### FILE: "); p && task && !invalid && json_object_array_length(selected) < max_items;
         p = strstr(p, "### FILE: ")) {
        p += strlen("### FILE: ");
        size_t length = strcspn(p, "\n");
        char path[512];
        if (length >= sizeof(path)) continue;
        memcpy(path, p, length);
        path[length] = '\0';
        bool match = false;
        for (const char *word = path; *word && !match;) {
            size_t n = strcspn(word, "/.");
            if (n >= 3 && strncmp(word, "SKILL", n) != 0 && strncmp(word, "README", n) != 0 && strncmp(word, "md", n) != 0)
                match = contains_ci(task, word, n);
            word += n;
            while (*word == '/' || *word == '.') ++word;
        }
        if (match) json_object_array_add(selected, json_object_new_string(path));
    }
    free(task);
    json_object *out = json_object_new_object();
    json_object_object_add(out, "selected", selected);
    json_object_object_add(out, "reason", json_object_new_string("mock: catalog paths named in the task"));
    return out;
}

/* formalize.md: one subtask per reviewed step (parsed from "## Reviewed steps").
   MOCK_INTELLECTUAL marks every subtask intellectual; MOCK_INVALID_FORMALIZATION
   answers with a forward dependency until it is told so. */
static json_object *mock_formalization(json_object *messages) {
    const char *prompt = first_text(messages, "user", false);
    char *task = section(prompt, "Task");
    char *steps_text = section(prompt, "Reviewed steps");
    json_object *steps = steps_text ? json_tokener_parse(steps_text) : NULL;
    bool intellectual = task && strstr(task, "MOCK_INTELLECTUAL");
    bool invalid = task && strstr(task, "MOCK_INVALID_FORMALIZATION") && !any_text_contains(messages, "The previous answer was invalid");
    json_object *subtasks = json_object_new_array();
    size_t step_count = json_object_is_type(steps, json_type_array) ? json_object_array_length(steps) : 0;
    for (size_t i = 0; i < step_count; ++i) {
        json_object *step = json_object_array_get_idx(steps, i), *item = json_object_new_object();
        json_object *deps = json_object_new_array(), *contract = json_object_new_object(), *value = NULL;
        const char *title = json_object_object_get_ex(step, "title", &value) ? json_object_get_string(value) : "Step";
        const char *instruction = json_object_object_get_ex(step, "instruction", &value) ? json_object_get_string(value) : title;
        const char *criteria = json_object_object_get_ex(step, "acceptance_criteria", &value) ? json_object_get_string(value) : "Done.";
        json_object_object_add(item, "title", json_object_new_string(title));
        json_object_object_add(item, "task", json_object_new_string(instruction));
        json_object_object_add(item, "kind", json_object_new_string(intellectual ? "intellectual" : "routine"));
        if (i > 0) json_object_array_add(deps, json_object_new_int((int)i - 1));
        if (invalid && i == 0) json_object_array_add(deps, json_object_new_int(5));
        json_object_object_add(item, "depends_on", deps);
        json_object *outputs = json_object_new_array(), *acceptance = json_object_new_array();
        json_object_array_add(outputs, json_object_new_string(title));
        json_object_array_add(acceptance, json_object_new_string(criteria));
        json_object_object_add(contract, "inputs", json_object_new_array());
        json_object_object_add(contract, "outputs", outputs);
        json_object_object_add(contract, "acceptance", acceptance);
        json_object_object_add(contract, "constraints", json_object_new_array());
        json_object_object_add(item, "contract", contract);
        json_object_array_add(subtasks, item);
    }
    json_object_put(steps);
    free(steps_text);
    free(task);
    json_object *out = json_object_new_object();
    json_object_object_add(out, "subtasks", subtasks);
    return out;
}

/* route_agent.md: "fast" unless the subtask names a tier with MOCK_TIER_<tier>. */
static json_object *mock_route(json_object *messages) {
    const char *prompt = first_text(messages, "user", false);
    const char *tier = strstr(prompt, "MOCK_TIER_HIGH") ? "high" : strstr(prompt, "MOCK_TIER_MEDIUM") ? "medium" : "fast";
    json_object *out = json_object_new_object();
    json_object_object_add(out, "tier", json_object_new_string(tier));
    json_object_object_add(out, "rationale", json_object_new_string("mock routing"));
    return out;
}

/* check_downscale.md: a subtask whose text contains "Implement" is split in two. */
static json_object *mock_downscale(json_object *messages) {
    const char *prompt = first_text(messages, "user", false);
    char *subtask = section(prompt, "Subtask");
    bool split = subtask && strstr(subtask, "Implement");
    json_object *out = json_object_new_object();
    json_object_object_add(out, "feasible", json_object_new_boolean(!split));
    json_object_object_add(out, "reason", json_object_new_string(split ? "mock: too large for the weaker model" : "mock: feasible"));
    if (split) {
        json_object *steps = json_object_new_array();
        static const char *const parts[2][3] = {
            {"Implement the core change", "Implement only the central behavior.", "The central behavior exists."},
            {"Wire and document the change", "Connect the change and document it.", "The change is connected and documented."},
        };
        for (int i = 0; i < 2; ++i) {
            json_object *step = json_object_new_object();
            json_object_object_add(step, "title", json_object_new_string(parts[i][0]));
            json_object_object_add(step, "task", json_object_new_string(parts[i][1]));
            json_object_object_add(step, "acceptance", json_object_new_string(parts[i][2]));
            json_object_array_add(steps, step);
        }
        json_object_object_add(out, "steps", steps);
    }
    free(subtask);
    return out;
}

/* final_verification.md: passes unless the task contains MOCK_VERIFY_FAIL. */
static json_object *mock_verification(json_object *messages) {
    const char *prompt = first_text(messages, "user", false);
    char *task = section(prompt, "Task");
    bool fail = task && strstr(task, "MOCK_VERIFY_FAIL");
    free(task);
    json_object *out = json_object_new_object(), *issues = json_object_new_array();
    if (fail) json_object_array_add(issues, json_object_new_string("mock: the acceptance checks are not met"));
    json_object_object_add(out, "passed", json_object_new_boolean(!fail));
    json_object_object_add(out, "summary", json_object_new_string(fail ? "mock verification found gaps" : "mock verification passed"));
    json_object_object_add(out, "issues", issues);
    return out;
}

static json_object *mock_clarification(json_object *messages) {
    const char *user = first_text(messages, "user", true);
    bool answered = strstr(user, "User clarifications:") != NULL;
    /* Dense questioning (high class) asks the whole batch at once. */
    bool dense = strstr(first_text(messages, "system", false), "Dense questioning") != NULL;
    bool two = (strstr(user, "NEEDS_MULTIPLE_CLARIFICATIONS") || (dense && strstr(user, "NEEDS_CLARIFICATION"))) && !answered;
    bool one = (strstr(user, "NEEDS_CLARIFICATION") && !answered) || two;
    static const char *const known[] = {"Task text is available", "Execution is asynchronous"};
    static const char *const assumptions[] = {"Use repository-local conventions"};
    static const char *const constraints[] = {"Do not claim external deployment"};
    json_object *out = json_object_new_object();
    json_object_object_add(out, "title", json_object_new_string("Mock task"));
    json_object_object_add(out, "goal", json_object_new_string("Complete the supplied task"));
    json_object_object_add(out, "known_information", string_array(known, 2));
    json_object_object_add(out, "questions", one ? mock_questions(two) : json_object_new_array());
    json_object_object_add(out, "assumptions", string_array(assumptions, 1));
    json_object_object_add(out, "constraints", string_array(constraints, 1));
    return out;
}

static json_object *mock_review(void) {
    json_object *review = json_object_new_object();
    json_object_object_add(review, "score", json_object_new_int(8));
    json_object_object_add(review, "summary", json_object_new_string("Coverage and verification criteria are explicit."));
    json_object_object_add(review, "issues", json_object_new_array());
    json_object_object_add(review, "changes", json_object_new_array());
    json_object *out = json_object_new_object();
    json_object_object_add(out, "steps", mock_steps());
    json_object_object_add(out, "review", review);
    return out;
}

/* Emit a structured JSON answer as content tokens. */
static size_t sse_json_content(SseBuffer *out, json_object *value) {
    size_t chunks = sse_text(out, "content", json_object_to_json_string_ext(value, JSON_C_TO_STRING_PLAIN));
    json_object_put(value);
    return chunks;
}

/* A streamed call: name first, then the arguments in a second delta. */
static void sse_call(SseBuffer *out, const char *name, const char *arguments) {
    json_object *delta = json_object_new_object(), *calls = json_object_new_array(), *call = json_object_new_object();
    json_object *function = json_object_new_object();
    json_object_object_add(call, "index", json_object_new_int(0));
    json_object_object_add(call, "id", json_object_new_string("mock-call-1"));
    json_object_object_add(call, "type", json_object_new_string("function"));
    json_object_object_add(function, "name", json_object_new_string(name));
    json_object_object_add(function, "arguments", json_object_new_string(""));
    json_object_object_add(call, "function", function);
    json_object_array_add(calls, call);
    json_object_object_add(delta, "tool_calls", calls);
    sse_delta(out, delta);

    delta = json_object_new_object(), calls = json_object_new_array(), call = json_object_new_object();
    function = json_object_new_object();
    json_object_object_add(call, "index", json_object_new_int(0));
    json_object_object_add(function, "arguments", json_object_new_string(arguments));
    json_object_object_add(call, "function", function);
    json_object_array_add(calls, call);
    json_object_object_add(delta, "tool_calls", calls);
    sse_delta(out, delta);
}

static size_t mock_agent(SseBuffer *out, json_object *messages, json_object *functions) {
    size_t tokens = 0;
    bool answered = any_text_contains(messages, "User clarifications:");
    if (any_text_contains(messages, "MOCK_THINKING"))
        tokens += sse_text(out, "reasoning_content", "Analyzing the task. Checking constraints. Planning the answer step by step.");

    const char *marker = NULL;
    for (size_t i = 0; i < json_object_array_length(messages) && !marker; ++i)
        marker = strstr(message_text(json_object_array_get_idx(messages, i)), "MOCK_CALL:");
    if (marker) {
        char name[128] = "";
        marker += strlen("MOCK_CALL:");
        size_t n = strcspn(marker, " \t\r\n,.;");
        if (n < sizeof(name)) { memcpy(name, marker, n); name[n] = '\0'; }
        if (name[0] && function_offered(functions, name) && !already_called(messages, name)) {
            /* MOCK_ARGS=<compact JSON> supplies the arguments; echo gets a default text. */
            char args[512] = "";
            const char *given = NULL;
            for (size_t i = 0; i < json_object_array_length(messages) && !given; ++i)
                given = strstr(message_text(json_object_array_get_idx(messages, i)), "MOCK_ARGS=");
            if (given) {
                given += strlen("MOCK_ARGS=");
                size_t args_len = strcspn(given, " \t\r\n");
                if (args_len < sizeof(args)) { memcpy(args, given, args_len); args[args_len] = '\0'; }
            }
            sse_call(out, name, args[0] ? args : strstr(name, "echo") ? "{\"text\":\"mock-call\"}" : "{}");
            return tokens + 2;
        }
        if (name[0] && already_called(messages, name)) {
            char answer[1200];
            (void)snprintf(answer, sizeof(answer), "Mock agent received the result of %s: %.900s", name, first_text(messages, "tool", true));
            return tokens + sse_text(out, "content", answer);
        }
    }
    if (any_text_contains(messages, "MOCK_AGENT_QUESTIONS") && !answered) {
        json_object *question = json_object_new_object();
        json_object_object_add(question, "type", json_object_new_string("question"));
        json_object_object_add(question, "questions", mock_questions(true));
        return tokens + sse_json_content(out, question);
    }
    if (any_text_contains(messages, "MOCK_REPORT_DEPS")) {
        /* Structured result {solved, result, compaction}; reports how many
           prerequisite results the instruction carried. */
        const char *instruction = first_text(messages, "user", true);
        const char *at = strstr(instruction, "Subtask ");
        char subtask[64] = "unknown";
        if (at) { at += 8; size_t n = strcspn(at, ":"); if (n < sizeof(subtask)) { memcpy(subtask, at, n); subtask[n] = '\0'; } }
        int prerequisites = 0;
        const char *deps = strstr(instruction, "Results of prerequisite subtasks:");
        for (const char *p = deps; p && (p = strstr(p, "\n- ")) != NULL; ++p) ++prerequisites;
        char answer[512];
        (void)snprintf(answer, sizeof(answer),
                       "{\"solved\":true,\"result\":\"%s finished; prerequisites seen: %d; contract: %s\",\"compaction\":\"compact-%s\"}",
                       subtask, prerequisites, strstr(instruction, "\nContract:\n") ? "yes" : "no", subtask);
        return tokens + sse_text(out, "content", answer);
    }
    if (any_text_contains(messages, "MOCK_REPORT_CONTEXT")) {
        /* Report which *_MARKER_* tokens the system prompt carries. */
        const char *system = first_text(messages, "system", false);
        char answer[1024] = "Context markers:";
        for (const char *p = strstr(system, "_MARKER_"); p; p = strstr(p + 8, "_MARKER_")) {
            const char *start = p;
            while (start > system && (start[-1] == '_' || (start[-1] >= 'A' && start[-1] <= 'Z'))) --start;
            size_t n = (size_t)(p - start) + 8 + strspn(p + 8, "ABCDEFGHIJKLMNOPQRSTUVWXYZ_");
            size_t used = strlen(answer);
            if (used + n + 2 < sizeof(answer)) { answer[used] = ' '; memcpy(answer + used + 1, start, n); answer[used + 1 + n] = '\0'; }
        }
        return tokens + sse_text(out, "content", answer);
    }
    const char *instruction = first_text(messages, "user", true);
    char answer[512];
    (void)snprintf(answer, sizeof(answer), "Mock agent result: %.300s", instruction);
    for (char *c = answer; *c; ++c) if (*c == '\n') *c = ' ';
    return tokens + sse_text(out, "content", answer);
}

char *llm_mock_sse_body(json_object *messages, json_object *functions) {
    if (!messages || !json_object_is_type(messages, json_type_array)) return NULL;
    SseBuffer out = {0};
    const char *system = first_text(messages, "system", false);
    size_t tokens;
    if (strstr(system, "Instruction: classify_task"))
        tokens = sse_json_content(&out, mock_classification(messages));
    else if (strstr(system, "Instruction: route_agent"))
        tokens = sse_json_content(&out, mock_route(messages));
    else if (strstr(system, "Instruction: formalize"))
        tokens = sse_json_content(&out, mock_formalization(messages));
    else if (strstr(system, "Instruction: check_downscale"))
        tokens = sse_json_content(&out, mock_downscale(messages));
    else if (strstr(system, "Instruction: final_verification"))
        tokens = sse_json_content(&out, mock_verification(messages));
    else if (strstr(system, "Instruction: select_"))
        tokens = sse_json_content(&out, mock_selection(messages));
    else if (strstr(system, "clarification stage of a task decomposition loop"))
        tokens = sse_json_content(&out, mock_clarification(messages));
    else if (strstr(system, "stage 2 of a task decomposition loop")) {
        json_object *steps = json_object_new_object();
        json_object_object_add(steps, "steps", mock_steps());
        tokens = sse_json_content(&out, steps);
    } else if (strstr(system, "independent quality reviewer"))
        tokens = sse_json_content(&out, mock_review());
    else
        tokens = mock_agent(&out, messages, functions);
    sse_finish(&out, tokens);
    if (out.failed) { free(out.data); return NULL; }
    return out.data;
}
