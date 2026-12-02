/* JSON Schema subset validator (src/jsonschema.c).
 *
 * Used by the Connector runtime, the asgend-connector checker and the docs
 * generator so that one set of schema files (connector-sdk/schemas/) is the
 * only description of the Connector protocol.
 *
 * Supported keywords: type (string or array), enum, const, properties,
 * required, additionalProperties (bool or schema), minProperties,
 * maxProperties, items, minItems, maxItems,
 * uniqueItems, minimum, maximum, minLength, maxLength (in code points),
 * pattern (POSIX extended regex), oneOf, anyOf, allOf, $ref to "#/..." in the
 * same document or to "<$id>#/..." of a document registered with
 * schema_register_document(). Annotations (title, description, default, examples, $id,
 * $schema, $comment, format) are ignored. The extension keyword "x-hint"
 * carries a fix suggestion that is attached to errors raised at that schema.
 */
#ifndef ASGEND_JSONSCHEMA_H
#define ASGEND_JSONSCHEMA_H

#include <json-c/json.h>
#include <stdbool.h>
#include <stddef.h>

typedef struct {
    char path[256];      /* JSON pointer into the instance, "" = root */
    char message[256];
    char hint[256];      /* from the nearest "x-hint", may be empty */
} SchemaError;

typedef struct {
    SchemaError *items;
    size_t count;
    size_t capacity;
    size_t limit;        /* 0 = 32 */
} SchemaErrors;

/* Validate `instance` against `schema`; `root` resolves "$ref": "#/..."
   (NULL: schema is the root). Appends errors; returns their number. */
size_t schema_validate(json_object *root, json_object *schema, json_object *instance, SchemaErrors *errors);
void schema_errors_free(SchemaErrors *errors);
/* True when valid; otherwise the first error as "path: message" in why. */
bool schema_check(json_object *root, json_object *schema, json_object *instance, char *why, size_t why_size);
/* The schema at a JSON pointer "#/a/b" (borrowed), or NULL. */
json_object *schema_resolve(json_object *root, const char *ref);
/* Make `doc` (borrowed; must outlive validation) reachable as "<id>#/...".
   Up to 8 documents; registering an id again replaces it. Not thread-safe:
   register at startup, before validating. */
int schema_register_document(const char *id, json_object *doc);

#endif
