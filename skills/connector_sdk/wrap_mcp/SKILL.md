---
title: Connector SDK: wrap an MCP server in a Connector
description: Writing an ASGEND Connector when the task asks to an existing MCP server should become a Connector (to add a tab, hooks or a node around it).
---
<!-- Generated from docs/connector-sdk/agents/recipes/wrap_mcp.md by scripts/gen_connector_docs.py. -->
# Recipe: wrap an MCP server in a Connector

Use when the task says: an existing MCP server should become a Connector (to add a tab, hooks or a node around it).

If you only need the MCP server's functions for agents, do not write a Connector: add the server to `[mcp] servers` in the configuration. Wrap it when the server must live together with Connector features.

Permission: `capability.provide` (plus whatever else you add).

The Connector starts the MCP server over stdio, lists its tools and re-offers each one as a capability; `capability.invoke` becomes `tools/call`. The handshake below uses `initialize`, which servers of the 2024-11-05 … 2025-11-25 revisions and the official SDK servers accept.

```json title=connector.json
{
  "id": "example.mcp-wrapper",
  "name": "MCP wrapper",
  "description": "Offers the functions of an MCP server (started over stdio) as Connector capabilities.",
  "agent_description": "Functions of the wrapped MCP server; see each function's description.",
  "version": "1.0.0",
  "sdk_version": "1.0",
  "transport": {"type": "process", "command": "python3", "args": ["main.py"]},
  "permissions": ["capability.provide"]
}
```

```python title=main.py
import json
import os
import shlex
import subprocess
import threading
from asgend_connector import Connector

# The MCP server to wrap; with MCP_SERVER unset this recipe wraps nothing (useful for the test).
COMMAND = shlex.split(os.environ.get("MCP_SERVER", ""))
conn = Connector("example.mcp-wrapper")


class McpClient:
    def __init__(self, command):
        self.proc = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        self.lock, self.next_id = threading.Lock(), 0

    def request(self, method, params):
        with self.lock:
            self.next_id += 1
            self.proc.stdin.write(json.dumps({"jsonrpc": "2.0", "id": self.next_id, "method": method, "params": params}) + "\n")
            self.proc.stdin.flush()
            while True:
                message = json.loads(self.proc.stdout.readline())
                if message.get("id") == self.next_id:
                    if "error" in message:
                        raise RuntimeError(message["error"].get("message", "MCP error"))
                    return message["result"]

    def notify(self, method):
        with self.lock:
            self.proc.stdin.write(json.dumps({"jsonrpc": "2.0", "method": method}) + "\n")
            self.proc.stdin.flush()


mcp = McpClient(COMMAND) if COMMAND else None


@conn.on("capability.invoke")
def invoke(params):
    try:
        result = mcp.request("tools/call", {"name": params["name"], "arguments": params["arguments"]})
    except Exception as exc:
        return {"ok": False, "error": str(exc)}
    text = "".join(block.get("text", "") for block in result.get("content", []) if block.get("type") == "text")
    return {"ok": not result.get("isError", False), "result": text}


conn.start()
if mcp:
    mcp.request("initialize", {"protocolVersion": "2025-11-25", "capabilities": {},
                               "clientInfo": {"name": "asgend-mcp-wrapper", "version": "1.0.0"}})
    mcp.notify("notifications/initialized")
    for tool in mcp.request("tools/list", {}).get("tools", []):
        conn.call("capability.provide", {"name": tool["name"][:48].lower().replace("-", "_"),
                                         "description": tool.get("description") or tool["name"],
                                         "input_schema": tool.get("inputSchema") or {"type": "object"}})
conn.wait()
```

Run it with `"env": {"MCP_SERVER": "python3 /path/to/server.py"}` in the manifest's transport.

Notes:
- Tool names must fit `^[a-z][a-z0-9_]{0,47}$`; the recipe lower-cases them; rename tools that still do not fit.
- The MCP server runs inside your Connector's process group: it stops when the Connector stops.

Typical errors:
- `-32602 /name must match the pattern` → normalize the tool name as above.

Full SDK documentation for agents: docs/connector-sdk/agents/AGENTS.md (MCP resource asgend://docs/connector-sdk/agents/AGENTS.md).
