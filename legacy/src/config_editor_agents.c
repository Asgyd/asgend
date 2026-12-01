/* Removed in phase 3 (spec §6): editing of pre-created agent profiles in
 * the configuration editor. Kept for reference; not compiled. Originally in
 * src/config_editor.c. */

static json_object *agents_read_json(Runtime *rt, char *err, size_t err_size) {
    json_object *array = json_object_new_array();
    if (!array) { set_error(err, err_size, "out of memory reading agents"); return NULL; }
    DIR *dir = opendir(rt->config.agents_dir);
    if (!dir) {
        if (err && err_size) snprintf(err, err_size, "cannot open agents directory: %s", strerror(errno));
        json_object_put(array); return NULL;
    }
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        size_t n = strlen(entry->d_name);
        if (n < 6 || strcmp(entry->d_name + n - 5, ".json") != 0) continue;
        char path[AO_MAX_PATH];
        if (snprintf(path, sizeof(path), "%s/%s", rt->config.agents_dir, entry->d_name) >= (int)sizeof(path)) continue;
        struct stat st;
        if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 || st.st_size > 128 * 1024) continue;
        json_object *agent = json_object_from_file(path);
        if (!agent || json_object_get_type(agent) != json_type_object) {
            if (agent) json_object_put(agent);
            closedir(dir); json_object_put(array);
            if (err && err_size) snprintf(err, err_size, "invalid agent JSON on disk: %s", entry->d_name);
            return NULL;
        }
        const char *agent_id = get_string(agent, "id");
        if (legacy_fixed_role_id(agent_id)) {
            /* Hide legacy fixed roles from clients; a subsequent save removes these files. */
            json_object_put(agent);
            continue;
        }
        json_object_array_add(array, agent);
    }
    closedir(dir);
    return array;
}


static int validate_agents(json_object *agents, char *err, size_t err_size) {
    if (!agents || json_object_get_type(agents) != json_type_array || json_object_array_length(agents) == 0 ||
        json_object_array_length(agents) > AO_MAX_AGENTS) {
        set_error(err, err_size, "agents must be an array with 1..64 entries"); return -1;
    }
    for (size_t i = 0; i < json_object_array_length(agents); ++i) {
        json_object *a = json_object_array_get_idx(agents, i);
        const char *id = get_string(a, "id");
        const char *name = get_string(a, "name");
        if (!a || json_object_get_type(a) != json_type_object || !valid_id(id) || !name || !*name) {
            set_error(err, err_size, "each execution profile needs a valid id and a non-empty name"); return -1;
        }
        if (legacy_fixed_role_id(id)) {
            set_error(err, err_size, "fixed-role profiles coder/planner/reviewer are obsolete; use a flexible execution profile"); return -1;
        }
        for (size_t j = 0; j < i; ++j) {
            json_object *prev = json_object_array_get_idx(agents, j);
            const char *prev_id = get_string(prev, "id");
            if (prev_id && strcmp(id, prev_id) == 0) { if (err && err_size) snprintf(err, err_size, "duplicate agent id '%s'", id); return -1; }
        }
        const char *prompt = get_string(a, "system_prompt");
        if (prompt && strlen(prompt) >= AO_MAX_TEXT) { if (err && err_size) snprintf(err, err_size, "system_prompt for agent '%s' exceeds %d bytes", id, AO_MAX_TEXT - 1); return -1; }
        const char *array_keys[] = {"tools", "skills"};
        const size_t limits[] = {AO_MAX_TOOLS, AO_MAX_SKILLS};
        for (size_t k = 0; k < 2; ++k) {
            json_object *array = NULL;
            if (!json_object_object_get_ex(a, array_keys[k], &array)) continue;
            if (!array || json_object_get_type(array) != json_type_array || json_object_array_length(array) > limits[k]) {
                if (err && err_size) (void)snprintf(err, err_size, "%s for agent '%s' must be an array within size limits", array_keys[k], id);
                return -1;
            }
            for (size_t j = 0; j < json_object_array_length(array); ++j) {
                json_object *v = json_object_array_get_idx(array, j);
                if (!v || json_object_get_type(v) != json_type_string || strlen(json_object_get_string(v)) >= AO_MAX_NAME) {
                    if (err && err_size) (void)snprintf(err, err_size, "%s values for agent '%s' must be strings shorter than %d bytes", array_keys[k], id, AO_MAX_NAME);
                    return -1;
                }
            }
        }
    }
    return 0;
}

static void build_preview_agents(Runtime *preview, json_object *agents) {
    preview->agent_count = 0;
    for (size_t i = 0; i < json_object_array_length(agents) && i < AO_MAX_AGENTS; ++i) {
        json_object *item = json_object_array_get_idx(agents, i);
        Agent *a = &preview->agents[preview->agent_count++];
        const char *id = get_string(item, "id"), *model_id = get_string(item, "model_id");
        if (id) (void)snprintf(a->id, sizeof(a->id), "%s", id);
        if (model_id && strlen(model_id) < sizeof(a->model_id)) (void)snprintf(a->model_id, sizeof(a->model_id), "%s", model_id);
    }
}


static bool id_in_agent_array(json_object *agents, const char *id) {
    for (size_t i = 0; i < json_object_array_length(agents); ++i) {
        const char *value = get_string(json_object_array_get_idx(agents, i), "id");
        if (value && strcmp(value, id) == 0) return true;
    }
    return false;
}


    for (size_t i = 0; i < json_object_array_length(agents); ++i) {
        json_object *agent = json_object_array_get_idx(agents, i);
        const char *id = get_string(agent, "id");
        char destination[AO_MAX_PATH];
        if (snprintf(destination, sizeof(destination), "%s/%s.json", rt->config.agents_dir, id) >= (int)sizeof(destination)) {
            set_error(err, err_size, "agent config path too long"); goto fail;
        }
        if (stage_json(destination, agent, &stages[staged], err, err_size) != 0) goto fail;
        staged++;
    }

    DIR *dir = opendir(rt->config.agents_dir);
    if (dir) {
        struct dirent *entry;
        while ((entry = readdir(dir)) != NULL) {
            size_t n = strlen(entry->d_name);
            if (n < 6 || strcmp(entry->d_name + n - 5, ".json") != 0) continue;
            char id[AO_MAX_ID]; size_t id_len = n - 5;
            if (id_len == 0 || id_len >= sizeof(id)) continue;
            memcpy(id, entry->d_name, id_len); id[id_len] = '\0';
            /* Legacy fixed-role profiles are intentionally hidden from config_get.
               Never delete a file merely because it is omitted from that response. */
            if (valid_id(id) && !legacy_fixed_role_id(id) && !id_in_agent_array(agents, id)) {
                char remove_path[AO_MAX_PATH];
                if (snprintf(remove_path, sizeof(remove_path), "%s/%s", rt->config.agents_dir, entry->d_name) < (int)sizeof(remove_path)) (void)unlink(remove_path);
            }
        }
        closedir(dir);
    }
