---
title: Connector SDK: the user's selection and UI capture
description: Writing an ASGEND Connector when the task asks to react to what the user selected, or capture how a panel looks.
---
<!-- Generated from docs/connector-sdk/agents/recipes/selection_and_capture.md by scripts/gen_connector_docs.py. -->
# Recipe: the user's selection and UI capture

Use when the task says: react to what the user selected, or capture how a panel looks.

**Status in SDK 1.0:** `selection.*` events and `ui.surface.describe` / `ui.surface.capture` are not part of SDK 1.0. Selections arrive with the clients' Cowork features; panel snapshots arrive with `asgend-mcp-ui`. Do not call these methods: the host answers `-32601`.

What works today:

- **The user opens a file** → `file.open` (recipe `file_open_handler.md`) gives you the path; read the file and show it.
- **The user runs a command with an argument** → `ui.command.run` gives you `args`; use it as the "selection" the user passes explicitly (for example `/explain lines 10-20`).
- **Follow what tasks do** → `events.subscribe` (permission `events.subscribe`) streams every event, including `connector.panel_*`.

Minimal pattern (command arguments as the selection):

```json title=connector.json
{
  "id": "example.explain-selection",
  "name": "Explain selection",
  "description": "Explains the text the user passes to /explain in a tab.",
  "version": "1.0.0",
  "sdk_version": "1.0",
  "transport": {"type": "process", "command": "python3", "args": ["main.py"]},
  "permissions": ["ui.panel", "ui.command"]
}
```

```python title=main.py
from asgend_connector import Connector

conn = Connector("example.explain-selection")


@conn.on("ui.command.run")
def explain(params):
    selection = params["args"].strip() or "(nothing selected)"
    conn.call("ui.panel.update", {"panel_id": "explain", "text": f"Selected:\n{selection}\n\nWords: {len(selection.split())}"})
    return {"text": "shown in the Explain tab"}


conn.start()
conn.call("ui.panel.register", {"panel_id": "explain", "title": "Explain", "kind": "text", "text": "Use /explain <text>"})
conn.call("ui.command.register", {"command": "/explain", "description": "Explain the given text", "args_hint": "<text>"})
conn.wait()
```

Expected `test` output includes `PASS ui.command.run /explain: shown in the Explain tab`.

Full SDK documentation for agents: docs/connector-sdk/agents/AGENTS.md (MCP resource asgend://docs/connector-sdk/agents/AGENTS.md).
