/* Shared MCP server core of asgend-mcp and asgend-mcp-ui (spec §9.1).
 *
 * Protocol 2026-07-28 (server/discover, per-request _meta envelope,
 * resultType, ttlMs/cacheScope) and the handshake revisions through
 * initialize; transports stdio and Streamable HTTP (POST with JSON answers,
 * Origin check, optional bearer). A server supplies its functions and
 * resources as callbacks; the core does everything else.
 *
 * Also the JSON-RPC client of the ASGEND daemon (Unix socket or TCP, token
 * from the environment) both servers use.
 */
#ifndef ASGEND_MCP_SERVER_H
#define ASGEND_MCP_SERVER_H

#include <json-c/json.h>
#include <stdbool.h>

#define MCP_MODERN_VERSION "2026-07-28"

enum {
    MCP_PARSE_ERROR = -32700, MCP_INVALID_REQUEST = -32600, MCP_METHOD_NOT_FOUND = -32601, MCP_INVALID_PARAMS = -32602,
    MCP_INTERNAL_ERROR = -32603, MCP_HEADER_MISMATCH = -32020, MCP_UNSUPPORTED_PROTOCOL_VERSION = -32022,
};

typedef struct {
    const char *name;            /* serverInfo.name */
    const char *title;
    const char *version;
    const char *instructions;
    /* tools/list: the array of function descriptions. */
    json_object *(*functions_list)(void);
    /* tools/call: a CallToolResult, or NULL with *rpc_error and *rpc_message set. */
    json_object *(*functions_call)(json_object *params, int *rpc_error, const char **rpc_message);
    /* Resources; NULL resources_list = no resources capability. */
    json_object *(*resources_list)(void);
    json_object *(*templates_list)(void);
    json_object *(*resource_read)(const char *uri, int *rpc_error, const char **rpc_message);
    int catalog_ttl_ms;          /* ttlMs of tools/list and resources/list (default 60000) */
    /* Called by mcp_server_main after the options are parsed, before serving. */
    void (*on_ready)(void);
} McpServerSpec;

void mcp_server_init(const McpServerSpec *spec);
int mcp_server_run_stdio(void);
/* bearer: required Authorization token, NULL for none (loopback only). */
int mcp_server_run_http(const char *bind_address, int port, const char *bearer);

/* Options consumed by a server: return 0 and advance *index past a value it
   used, or -1 when the option is not the server's. */
typedef int (*McpExtraOption)(const char *flag, const char *value, int *index);
/* Parse the shared options (transport, daemon address, tokens) and run. */
int mcp_server_main(int argc, char **argv, const char *extra_usage, McpExtraOption extra);

/* ---- the ASGEND daemon ---- */
/* socket_path wins over host/port; token may be NULL. */
void mcp_daemon_configure(const char *socket_path, const char *host, const char *port, const char *token);
/* Sends {"op": ...} (consumed) and returns the reply object (never NULL). */
json_object *mcp_daemon_call(json_object *request, int timeout_seconds);
bool mcp_reply_ok(json_object *reply);

/* ---- helpers ---- */
json_object *mcp_str(const char *s);
const char *mcp_get_str(json_object *obj, const char *key);
/* CallToolResult with one text block (the JSON of structured) and structuredContent. */
json_object *mcp_call_result(json_object *structured, bool is_error);

#endif
