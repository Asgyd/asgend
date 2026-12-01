/* Unit tests for the TOML configuration reader/writer (src/toml.c). */
#include "runtime.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static json_object *parse_ok(const char *text) {
    char err[256] = "";
    json_object *doc = toml_parse(text, strlen(text), err, sizeof(err));
    if (!doc) fprintf(stderr, "unexpected parse error: %s\n", err);
    assert(doc);
    return doc;
}

static void parse_fails(const char *text, const char *expected) {
    char err[256] = "";
    json_object *doc = toml_parse(text, strlen(text), err, sizeof(err));
    if (doc || !strstr(err, expected)) fprintf(stderr, "for %s got: %s\n", text, err);
    assert(!doc && strstr(err, expected));
}

static json_object *at(json_object *obj, const char *path) {
    char copy[256];
    (void)snprintf(copy, sizeof(copy), "%s", path);
    for (char *part = strtok(copy, "."); part && obj; part = strtok(NULL, ".")) {
        json_object *next = NULL;
        if (json_object_is_type(obj, json_type_array)) next = json_object_array_get_idx(obj, (size_t)atoi(part));
        else (void)json_object_object_get_ex(obj, part, &next);
        obj = next;
    }
    return obj;
}

static void test_document(void) {
    json_object *doc = parse_ok(
        "# comment\n"
        "title = \"ASGEND\" # trailing\n"
        "count = 1_000\n"
        "hex = 0xff\noct = 0o17\nbin = 0b101\n"
        "neg = -42\nratio = 0.25\nexp = 1e3\n"
        "flag = true\noff = false\n"
        "literal = 'C:\\path'\n"
        "escaped = \"tab\\there \\u00e9\"\n"
        "multi = \"\"\"\nline one\nline two\"\"\"\n"
        "folded = \"\"\"one \\\n   two\"\"\"\n"
        "raw = '''\nkeep \\n as is'''\n"
        "list = [1, 2,\n  3, # comment inside\n]\n"
        "nested = [[1, 2], [\"a\"]]\n"
        "inline = { a = 1, b.c = \"x\" }\n"
        "when = 1979-05-27T07:32:00Z\n"
        "dotted.key = \"v\"\n"
        "\"quoted key\" = 5\n"
        "[server]\nhost = \"127.0.0.1\"\n"
        "[server.unix_socket]\nenabled = true\n"
        "[[models]]\nid = \"a\"\n"
        "[[models]]\nid = \"b\"\n[models.extra]\nx = 1\n");
    assert(!strcmp(json_object_get_string(at(doc, "title")), "ASGEND"));
    assert(json_object_get_int64(at(doc, "count")) == 1000);
    assert(json_object_get_int64(at(doc, "hex")) == 255);
    assert(json_object_get_int64(at(doc, "oct")) == 15);
    assert(json_object_get_int64(at(doc, "bin")) == 5);
    assert(json_object_get_int64(at(doc, "neg")) == -42);
    assert(json_object_get_double(at(doc, "ratio")) == 0.25);
    assert(json_object_get_double(at(doc, "exp")) == 1000.0);
    assert(json_object_get_boolean(at(doc, "flag")) && !json_object_get_boolean(at(doc, "off")));
    assert(!strcmp(json_object_get_string(at(doc, "literal")), "C:\\path"));
    assert(!strcmp(json_object_get_string(at(doc, "escaped")), "tab\there \xc3\xa9"));
    assert(!strcmp(json_object_get_string(at(doc, "multi")), "line one\nline two"));
    assert(!strcmp(json_object_get_string(at(doc, "folded")), "one two"));
    assert(!strcmp(json_object_get_string(at(doc, "raw")), "keep \\n as is"));
    assert(json_object_array_length(at(doc, "list")) == 3);
    assert(!strcmp(json_object_get_string(at(doc, "nested.1.0")), "a"));
    assert(json_object_get_int64(at(doc, "inline.a")) == 1 && !strcmp(json_object_get_string(at(doc, "inline.b.c")), "x"));
    assert(!strcmp(json_object_get_string(at(doc, "when")), "1979-05-27T07:32:00Z"));
    assert(!strcmp(json_object_get_string(at(doc, "dotted.key")), "v"));
    assert(json_object_get_int64(at(doc, "quoted key")) == 5);
    assert(!strcmp(json_object_get_string(at(doc, "server.host")), "127.0.0.1"));
    assert(json_object_get_boolean(at(doc, "server.unix_socket.enabled")));
    assert(json_object_array_length(at(doc, "models")) == 2);
    assert(!strcmp(json_object_get_string(at(doc, "models.1.id")), "b"));
    assert(json_object_get_int64(at(doc, "models.1.extra.x")) == 1);

    /* Round trip: serialize, parse again, compare as JSON. */
    char *text = toml_serialize(doc);
    assert(text);
    json_object *again = parse_ok(text);
    assert(json_object_equal(doc, again));
    free(text);
    json_object_put(again);
    json_object_put(doc);
}

static void test_errors(void) {
    parse_fails("a = 1\na = 2\n", "duplicate key 'a'");
    parse_fails("a = \n", "1:5: expected a value");  /* reported with line:column */
    parse_fails("a = \"open\n", "newline in single-line string");
    parse_fails("a = [1, 2\n", "expected ',' or ']'");
    parse_fails("[table\n", "unterminated table header");
    parse_fails("a = 1 b = 2\n", "expected end of line");
    parse_fails("a = 01\n", "leading zeros");
    parse_fails("a = inf\n", "inf/nan");
    parse_fails("a = \"\\q\"\n", "invalid escape");
    parse_fails("x = 1\n[x]\n", "already defined as a value");
    parse_fails("a = 1__0\n", "'_' must be between digits");
}

int main(void) {
    test_document();
    test_errors();
    puts("toml tests passed");
    return 0;
}
