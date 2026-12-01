/* Deterministic in-process mock LLM (api_type = "mock").
 *
 * Produces an OpenAI-compatible SSE body that the core feeds through the real
 * stream parser, so events, tokens, calls and questions behave exactly as with
 * a remote provider. Scenarios are selected by the orchestrator stage (system
 * prompt) and by markers in the conversation:
 *   MOCK_THINKING                 reasoning tokens before the answer
 *   MOCK_CALL:<name>              one call of an offered function, then an answer
 *   MOCK_AGENT_QUESTIONS          agent asks two questions at once
 *   NEEDS_CLARIFICATION           decomposition stage 1 asks one question
 *   NEEDS_MULTIPLE_CLARIFICATIONS decomposition stage 1 asks two questions
 * Answers already given ("User clarifications:") suppress questions.
 */
#include "runtime.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

/* Decision-model routing: choose the first agent ID listed as "{id=...,". */
static json_object *mock_routing(const char *user) {
    char agent_id[AO_MAX_ID] = "";
    const char *at = strstr(user, "{id=");
    if (at) {
        at += 4;
        size_t n = strcspn(at, ",}");
        if (n < sizeof(agent_id)) { memcpy(agent_id, at, n); agent_id[n] = '\0'; }
    }
    json_object *out = json_object_new_object();
    json_object_object_add(out, "agent_id", json_object_new_string(agent_id));
    json_object_object_add(out, "rationale", json_object_new_string("mock: first listed profile"));
    return out;
}

static json_object *mock_clarification(json_object *messages) {
    const char *user = first_text(messages, "user", true);
    bool answered = strstr(user, "User clarifications:") != NULL;
    bool two = strstr(user, "NEEDS_MULTIPLE_CLARIFICATIONS") && !answered;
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
            sse_call(out, name, strstr(name, "echo") ? "{\"text\":\"mock-call\"}" : "{}");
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
    if (strstr(system, "decision model routing"))
        tokens = sse_json_content(&out, mock_routing(first_text(messages, "user", true)));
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
