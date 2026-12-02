---
title: Connector SDK: the user's selection and UI capture
description: Writing an ASGEND Connector when the task asks to react to what the user selected, or let ASGEND capture how a panel looks.
---
<!-- Generated from docs/connector-sdk/agents/recipes/selection_and_capture.md by scripts/gen_connector_docs.py. -->
# Recipe: the user's selection and UI capture

Use when the task says: react to what the user selected, or let ASGEND capture how a panel looks.

**Capture (SDK 1.0):** with the permission `ui.surface` your Connector answers two host requests:
- `ui.surface.describe {panel_id, width, height, theme}` → `{"kind": "text" | "html", "text" | "html", "title"?}` — what the tab looks like, rendered offscreen by the host (`asgend-mcp-ui`). Needed for `url` tabs.
- `ui.surface.capture {panel_id, width, height, theme}` → `{"mime_type": "image/png", "data": "<base64>", "tree"?}` — optional, your own image; nodes with `"masked": true` in `tree` are blacked out by the host.

How the result is used to check a layout: recipe `visual_check.md`.

**Selection (not in SDK 1.0):** `selection.*` events arrive with the clients' Cowork features; calling them answers `-32601`. Use command arguments as an explicit selection meanwhile (`/explain <text>`).

```json title=connector.json
{
  "id": "example.explain-selection",
  "name": "Explain selection",
  "description": "Explains the text the user passes to /explain in a tab, and describes the tab for snapshots.",
  "version": "1.0.0",
  "sdk_version": "1.0",
  "transport": {"type": "process", "command": "python3", "args": ["main.py"]},
  "permissions": ["ui.panel", "ui.command", "ui.surface"]
}
```

```python title=main.py
from asgend_connector import Connector

conn = Connector("example.explain-selection")
shown = {"text": "Use /explain <text>"}


@conn.on("ui.command.run")
def explain(params):
    selection = params["args"].strip() or "(nothing selected)"
    shown["text"] = f"Selected:\n{selection}\n\nWords: {len(selection.split())}"
    conn.call("ui.panel.update", {"panel_id": "explain", "text": shown["text"]})
    return {"text": "shown in the Explain tab"}


@conn.on("ui.surface.describe")
def describe(params):
    return {"kind": "text", "title": "Explain", "text": shown["text"]}


conn.start()
conn.call("ui.panel.register", {"panel_id": "explain", "title": "Explain", "kind": "text", "text": shown["text"]})
conn.call("ui.command.register", {"command": "/explain", "description": "Explain the given text", "args_hint": "<text>"})
conn.wait()
```

Expected `test` output includes `PASS ui.command.run /explain: shown in the Explain tab` and `PASS ui.surface.describe explain`.

Full SDK documentation for agents: docs/connector-sdk/agents/AGENTS.md (MCP resource asgend://docs/connector-sdk/agents/AGENTS.md).
