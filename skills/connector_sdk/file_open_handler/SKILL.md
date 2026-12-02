---
title: Connector SDK: open files of your type
description: Writing an ASGEND Connector when the task asks to open / preview / view files with extension X (or MIME type Y) in ASGEND.
---
<!-- Generated from docs/connector-sdk/agents/recipes/file_open_handler.md by scripts/gen_connector_docs.py. -->
# Recipe: open files of your type

Use when the task says: open / preview / view files with extension X (or MIME type Y) in ASGEND.

Permissions: `ui.panel`, `file.open_handler`.

```json title=connector.json
{
  "id": "example.csv-viewer",
  "name": "CSV viewer",
  "description": "Shows .csv files as a table in a tab.",
  "version": "1.0.0",
  "sdk_version": "1.0",
  "transport": {"type": "process", "command": "python3", "args": ["main.py"]},
  "permissions": ["ui.panel", "file.open_handler"]
}
```

```python title=main.py
import csv
import html
from pathlib import Path
from asgend_connector import Connector

conn = Connector("example.csv-viewer")


@conn.on("file.open")
def open_csv(params):
    path = Path(params["path"])
    with path.open(newline="", encoding="utf-8", errors="replace") as f:
        rows = list(csv.reader(f))[:200]
    body = "".join("<tr>" + "".join(f"<td>{html.escape(cell)}</td>" for cell in row) + "</tr>" for row in rows)
    return {"title": path.name, "html": f"<table>{body}</table>"}


conn.start()
conn.call("ui.panel.register", {"panel_id": "table", "title": "CSV", "kind": "html", "html": "<p>Open a .csv file.</p>"})
conn.call("file.open_handler.register", {"handler_id": "csv", "panel_id": "table",
                                         "extensions": [".csv"], "mime_types": ["text/csv"]})
conn.wait()
```

Expected `test` output includes `PASS file.open .csv`.

How it is used: a client calls `ui.file.open {path}`; the host finds your handler by extension (case-insensitive) or MIME type, sends you `file.open {handler_id, panel_id, path}`, applies your answer (`title`, and one of `text`, `html`, `url`) to the panel and shows it.

Typical errors:
- `-32004 register the panel before the handler` → call `ui.panel.register` first.
- `-32602 /extensions/0 must match the pattern` → extensions start with a dot: `".csv"`.
- Escape file content you put into HTML (`html.escape`): files are untrusted.

Full SDK documentation for agents: docs/connector-sdk/agents/AGENTS.md (MCP resource asgend://docs/connector-sdk/agents/AGENTS.md).
