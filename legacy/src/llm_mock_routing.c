/* Removed in phase 3: mock answer for routing to a pre-created agent.
 * Not compiled. Originally in src/llm_mock.c. */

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

