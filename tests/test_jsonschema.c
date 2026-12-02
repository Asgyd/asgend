/* Unit tests of the JSON Schema subset validator against the Connector
   schemas (connector-sdk/schemas). Usage: test-jsonschema <schemas dir> */
#include "jsonschema.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static json_object *manifest_schema, *protocol;

static json_object *load(const char *dir, const char *name) {
    char path[1024];
    (void)snprintf(path, sizeof(path), "%s/%s", dir, name);
    json_object *doc = json_object_from_file(path);
    if (!doc) { fprintf(stderr, "cannot read %s\n", path); return NULL; }
    return doc;
}

static size_t errors_of(json_object *schema, const char *instance_text, SchemaErrors *out) {
    json_object *instance = json_tokener_parse(instance_text);
    assert(instance && "test instance must be valid JSON");
    size_t n = schema_validate(NULL, schema, instance, out);
    json_object_put(instance);
    return n;
}

static bool has_error(const SchemaErrors *e, const char *path, const char *fragment) {
    for (size_t i = 0; i < e->count; ++i)
        if (!strcmp(e->items[i].path, path) && strstr(e->items[i].message, fragment)) return true;
    return false;
}

static void dump(const SchemaErrors *e) {
    for (size_t i = 0; i < e->count; ++i) fprintf(stderr, "  %s: %s [%s]\n", e->items[i].path, e->items[i].message, e->items[i].hint);
}

static void test_manifest(void) {
    SchemaErrors e = {0};
    const char *good = "{\"id\":\"example.hello\",\"version\":\"1.0.0\",\"sdk_version\":\"1.0\","
                       "\"transport\":{\"type\":\"process\",\"command\":\"./hello.py\",\"args\":[\"--x\"]},"
                       "\"permissions\":[\"ui.panel\",\"hooks.pre_classify\"]}";
    if (errors_of(manifest_schema, good, &e)) dump(&e);
    assert(e.count == 0);

    schema_errors_free(&e);
    const char *bad = "{\"id\":\"Hello\",\"version\":\"1.0\",\"sdk_version\":\"2.0\","
                      "\"transport\":{\"type\":\"process\"},\"permissions\":[\"ui.panel\",\"ui.panel\",\"root\"],\"extra\":1}";
    errors_of(manifest_schema, bad, &e);
    assert(has_error(&e, "/id", "pattern"));
    assert(has_error(&e, "/version", "pattern"));
    assert(has_error(&e, "/sdk_version", "pattern"));
    assert(has_error(&e, "/transport", "missing required property \"command\""));
    assert(has_error(&e, "/permissions", "unique"));
    assert(has_error(&e, "/permissions/2", "must be one of"));
    assert(has_error(&e, "/extra", "unknown property"));
    /* Hints come from x-hint, including through the cross-document $ref. */
    for (size_t i = 0; i < e.count; ++i) {
        if (!strcmp(e.items[i].path, "/id")) assert(strstr(e.items[i].hint, "example.hello"));
        if (!strcmp(e.items[i].path, "/permissions/2")) assert(strstr(e.items[i].hint, "permissions table"));
    }
    schema_errors_free(&e);

    /* oneOf reports the closest branch: a library transport without a .so. */
    errors_of(manifest_schema, "{\"id\":\"a.b\",\"version\":\"1.0.0\",\"sdk_version\":\"1\","
              "\"transport\":{\"type\":\"library\",\"library\":\"x.dll\"},\"permissions\":[]}", &e);
    assert(e.count == 1 && has_error(&e, "/transport/library", "pattern"));
    schema_errors_free(&e);

    errors_of(manifest_schema, "[]", &e);
    assert(e.count == 1 && has_error(&e, "", "expected object, got array"));
    schema_errors_free(&e);
}

static void test_protocol(void) {
    json_object *params = schema_resolve(protocol, "#/methods/ui.panel.register/params");
    assert(params);
    char why[512];
    json_object *ok = json_tokener_parse("{\"panel_id\":\"preview\",\"title\":\"Preview\",\"kind\":\"text\",\"text\":\"hi\"}");
    assert(schema_check(protocol, params, ok, why, sizeof(why)));
    json_object *bad = json_tokener_parse("{\"panel_id\":\"Bad Id\",\"title\":\"\",\"kind\":\"video\"}");
    assert(!schema_check(protocol, params, bad, why, sizeof(why)));
    assert(strstr(why, "/panel_id") && strstr(why, "pattern"));
    json_object_put(ok);
    json_object_put(bad);

    /* Hook patches and observe-only hooks. */
    json_object *patch = schema_resolve(protocol, "#/hooks/on_complete/patch");
    json_object *nonempty = json_tokener_parse("{\"x\":1}"), *empty = json_tokener_parse("{}");
    assert(!schema_check(protocol, patch, nonempty, why, sizeof(why)) && strstr(why, "at most 0"));
    assert(schema_check(protocol, patch, empty, why, sizeof(why)));
    json_object_put(nonempty);
    json_object_put(empty);

    /* Every method, hook and event carries the parts the docs generator needs. */
    json_object *methods = json_object_object_get(protocol, "methods");
    json_object_object_foreach(methods, name, method) {
        assert(json_object_object_get(method, "description") && json_object_object_get(method, "params") &&
               json_object_object_get(method, "result") && json_object_object_get(method, "direction"));
        (void)name;
    }
    json_object *hooks = json_object_object_get(protocol, "hooks");
    json_object *hook_enum = schema_resolve(protocol, "#/$defs/hook_name/enum");
    assert((size_t)json_object_object_length(hooks) == json_object_array_length(hook_enum));
}

static void test_keywords(void) {
    json_object *schema = json_tokener_parse(
        "{\"type\":\"object\",\"properties\":{"
        "\"n\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":3},"
        "\"s\":{\"type\":\"string\",\"maxLength\":3},"
        "\"t\":{\"type\":[\"string\",\"null\"]},"
        "\"a\":{\"anyOf\":[{\"type\":\"string\"},{\"type\":\"integer\"}]},"
        "\"c\":{\"const\":\"x\"},"
        "\"r\":{\"$ref\":\"#/$defs/small\"}},"
        "\"$defs\":{\"small\":{\"type\":\"integer\",\"maximum\":2}}}");
    SchemaErrors e = {0};
    json_object *v = json_tokener_parse("{\"n\":2.0,\"s\":\"абв\",\"t\":null,\"a\":5,\"c\":\"x\",\"r\":2}");
    assert(schema_validate(NULL, schema, v, &e) == 0);   /* 2.0 is an integer; 3 code points */
    json_object_put(v);
    v = json_tokener_parse("{\"n\":4,\"s\":\"abcd\",\"t\":1,\"a\":true,\"c\":\"y\",\"r\":3}");
    assert(schema_validate(NULL, schema, v, &e) == 6);
    assert(has_error(&e, "/n", ">= ") == false && has_error(&e, "/n", "<= 3"));
    assert(has_error(&e, "/t", "string or null"));
    assert(has_error(&e, "/r", "<= 2"));
    json_object_put(v);
    schema_errors_free(&e);
    json_object_put(schema);
}

static void benchmark(void) {
    json_object *instance = json_tokener_parse(
        "{\"id\":\"example.bench\",\"version\":\"1.2.3\",\"sdk_version\":\"1.0\","
        "\"transport\":{\"type\":\"process\",\"command\":\"run\"},"
        "\"permissions\":[\"ui.panel\",\"file.open_handler\",\"hooks.pre_classify\",\"node.provide\",\"task.read\"]}");
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    const int rounds = 2000;
    for (int i = 0; i < rounds; ++i) {
        SchemaErrors e = {0};
        assert(schema_validate(NULL, manifest_schema, instance, &e) == 0);
        schema_errors_free(&e);
    }
    clock_gettime(CLOCK_MONOTONIC, &b);
    double us = ((double)(b.tv_sec - a.tv_sec) * 1e9 + (double)(b.tv_nsec - a.tv_nsec)) / 1e3 / rounds;
    printf("benchmark: manifest validation %.1f us\n", us);
    json_object_put(instance);
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: test-jsonschema <schemas dir>\n"); return 2; }
    manifest_schema = load(argv[1], "manifest.schema.json");
    protocol = load(argv[1], "protocol.json");
    if (!manifest_schema || !protocol) return 1;
    assert(schema_register_document("asgend://connector-sdk/schemas/protocol.json", protocol) == 0);
    test_manifest();
    test_protocol();
    test_keywords();
    benchmark();
    json_object_put(manifest_schema);
    json_object_put(protocol);
    puts("jsonschema tests passed");
    return 0;
}
