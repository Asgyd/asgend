/* OAuth 2.x for Streamable HTTP MCP servers (src/mcp_oauth.c).
 *
 * Discovery: 401 WWW-Authenticate resource_metadata -> protected resource
 * metadata (RFC 9728) -> authorization server metadata (RFC 8414, or OpenID
 * configuration). Grants: client_credentials (automatic) and
 * authorization_code with PKCE S256 (started by the mcp.authorize RPC; the
 * redirect lands on a one-shot loopback listener). Tokens carry the resource
 * indicator (RFC 8707), are kept in <asgend_home>/oauth/<server>.json (0600)
 * and refreshed with refresh_token when they expire.
 */
#ifndef ASGEND_MCP_OAUTH_H
#define ASGEND_MCP_OAUTH_H

#include "runtime.h"

void mcp_oauth_init(Runtime *rt);
/* "Authorization: Bearer ..." for this server (caller frees), NULL with
   err empty when the server needs no authorization, NULL with err set on failure. */
char *mcp_oauth_authorization_header(MCPServer *server, char *err, size_t err_size);
/* After HTTP 401: discover and obtain a new token. Returns 0 when a retry may succeed. */
int mcp_oauth_on_unauthorized(MCPServer *server, const char *www_authenticate, char *err, size_t err_size);
/* Start the authorization_code flow; returns {authorization_url, redirect_uri, expires_in}. */
json_object *mcp_oauth_authorize(Runtime *rt, const char *server_name, char *err, size_t err_size);
/* {grant, authorized, expires_at, scope, authorization_server} for mcp_status. */
json_object *mcp_oauth_status(const MCPServer *server);

#endif
