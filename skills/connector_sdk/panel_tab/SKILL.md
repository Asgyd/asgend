---
title: Connector SDK: a tab in the right-hand panel
description: Writing an ASGEND Connector when the task asks to show something in a tab, panel or sidebar of ASGEND.
---
<!-- Generated from docs/connector-sdk/agents/recipes/panel_tab.md by scripts/gen_connector_docs.py. -->
# Recipe: a tab in the right-hand panel

Use when the task says: show something in a tab, panel or sidebar of ASGEND.

Permissions: `ui.panel` (plus `ui.command` for a command that refreshes it).

```json title=connector.json
{
  "id": "example.clock-tab",
  "name": "Clock tab",
  "description": "A tab that shows the time when /clock runs.",
  "version": "1.0.0",
  "sdk_version": "1.0",
  "transport": {"type": "process", "command": "python3", "args": ["main.py"]},
  "permissions": ["ui.panel", "ui.command"]
}
```

```python title=main.py
import time
from asgend_connector import Connector

conn = Connector("example.clock-tab")


@conn.on("ui.command.run")
def refresh(params):
    now = time.strftime("%H:%M:%S")
    conn.call("ui.panel.update", {"panel_id": "clock", "text": f"Time: {now}", "badge": "new"})
    return {"text": f"Clock updated: {now}"}


conn.start()
conn.call("ui.panel.register", {"panel_id": "clock", "title": "Clock", "kind": "text", "text": "Run /clock"})
conn.call("ui.command.register", {"command": "/clock", "description": "Show the time in the Clock tab"})
conn.wait()
```

Steps: put `asgend_connector.py` next to `main.py`, then `asgend-connector check .` and `asgend-connector test .`.

Expected `test` output:

```
PASS connector.hello
PASS start and register
PASS connector.ping
PASS ui.command.run /clock: Clock updated: 12:00:00
PASS connector.shutdown
PASS exits after shutdown
PASS registrations: {"ui.panel.register":1,"ui.command.register":1,"ui.panel.update":1}
test example.clock-tab: ok
```

Notes:
- `kind`: `text`, `html` (shown sanitized) or `url` (`http(s)://` or `asgend://`). The field named by `kind` is required.
- `panel_id`: lowercase letters, digits, `-`, `_`; clients see `<connector id>/<panel_id>`.

Typical errors:
- `-32602 /kind must be one of ["url","html","text"]` → use one of these.
- `-32602 a panel of kind "text" needs the field "text"` → add the content field.
- `-32004 no such panel` on `ui.panel.update` → register the panel first, same `panel_id`.

Full SDK documentation for agents: docs/connector-sdk/agents/AGENTS.md (MCP resource asgend://docs/connector-sdk/agents/AGENTS.md).
