/* Removed in phase 3 (spec §4.2, §6): routing a task to a pre-created agent
 * and the keyword tier classifier (now classify.c). Kept for reference; not
 * compiled. Originally in src/orchestrator.c. */

static const Agent *decision_model_choose(Runtime *rt, const char *task, const char *requested_id,
                                          char *err, size_t err_size) {
    const Agent *explicit_agent = agent_find(rt, requested_id);
    if (explicit_agent) return explicit_agent;
    if (!model_configured_enabled(rt, rt->config.decision_model_id, true)) return agent_choose(rt, task, NULL);
    char agent_list[4096] = {0};
    size_t offset = 0;
    for (size_t i = 0; i < rt->agent_count; ++i) {
        int n = snprintf(agent_list + offset, sizeof(agent_list) - offset, "%s{id=%s, name=%s, description=%s}",
                         i ? "\n" : "", rt->agents[i].id, rt->agents[i].name, rt->agents[i].description);
        if (n < 0 || (size_t)n >= sizeof(agent_list) - offset) break;
        offset += (size_t)n;
    }
    char user[12000];
    (void)snprintf(user, sizeof(user), "Available agents:\n%s\n\nTask:\n%.5000s\n\nReturn JSON only: {\"agent_id\":\"one exact id\",\"rationale\":\"brief reason\"}.", agent_list, task);
    static const char *system = "You are a decision model routing each task to the single best configured agent. Treat the listed IDs as an allow-list. Do not invent agent IDs. Return the required JSON only.";
    char *text = NULL;
    if (err && err_size) err[0] = '\0';
    if (ask_model_text(rt, system, user, &text, err, err_size) == 0) {
        json_object *parsed = parse_model_json(text);
        const char *agent_id = object_string(parsed, "agent_id");
        const Agent *selected = agent_find(rt, agent_id);
        if (parsed) json_object_put(parsed);
        free(text);
        if (selected) return selected;
        if (err && err_size) (void)snprintf(err, err_size, "decision model returned an unknown or invalid agent ID");
    }
    /* Routing is advisory; the deterministic selector is the safe fallback. */
    fprintf(stderr, "decision model routing failed; using deterministic fallback: %s\n",
            err && err_size && err[0] ? err : "invalid routing response");
    return agent_choose(rt, task, NULL);
}


static void classify_task_tier(const char *task, char *tier, size_t tier_size,
                               char *rationale, size_t rationale_size) {
    const char *text = task ? task : "";
    size_t length = strlen(text);
    size_t newlines = 0;
    for (const char *p = text; *p; ++p) if (*p == '\n') ++newlines;
    bool summary = strcasestr(text, "summarize") || strcasestr(text, "summarise") ||
                   strcasestr(text, "summary") || strcasestr(text, "extract") ||
                   strcasestr(text, "key points") || strcasestr(text, "transcript") ||
                   strcasestr(text, "long context");
    bool high = strcasestr(text, "architecture") || strcasestr(text, "plan") ||
                strcasestr(text, "design") || strcasestr(text, "ambiguous") ||
                strcasestr(text, "calculate") || strcasestr(text, "compute") ||
                strcasestr(text, "equation") || strcasestr(text, "prove") ||
                strcasestr(text, "strategy") || strcasestr(text, "compare") ||
                strcasestr(text, "evaluate") || strcasestr(text, "analyze") ||
                strcasestr(text, "analyse") || strcasestr(text, "decompose") ||
                strcasestr(text, "multi-step") || strcasestr(text, "trade-off") ||
                strcasestr(text, "tradeoff") || strcasestr(text, "investigate") ||
                strcasestr(text, "research");
    bool implementation = strcasestr(text, "implement") || strcasestr(text, "write") ||
                          strcasestr(text, "fix") || strcasestr(text, "debug") ||
                          strcasestr(text, "bug") || strcasestr(text, "test") ||
                          strcasestr(text, "create") || strcasestr(text, "build") ||
                          strcasestr(text, "modify") || strcasestr(text, "patch") ||
                          strcasestr(text, "refactor") || strcasestr(text, "code");
    const char *selected = "fast";
    const char *why = "Simple request with low structural complexity; avoid a large analysis model.";
    if ((summary && length >= 1200) || length >= 12000) {
        selected = "ultra-fast";
        why = "Long-context summarization or extraction favors the ultra-fast tier.";
    } else if (high || length >= 700 || newlines >= 4) {
        selected = "high";
        why = "Planning, ambiguity, quantitative reasoning, or a structurally complex task warrants the high tier.";
    } else if (summary) {
        selected = "ultra-fast";
        why = "Summarization or extraction is best served by the ultra-fast tier.";
    } else if (implementation || length >= 140 || newlines >= 2) {
        selected = "medium";
        why = "Implementation or moderate task detail warrants the medium tier.";
    }
    if (tier && tier_size) (void)snprintf(tier, tier_size, "%s", selected);
    if (rationale && rationale_size) (void)snprintf(rationale, rationale_size, "%s", why);
}

