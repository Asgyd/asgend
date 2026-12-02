# Guide: a panel in the Cowork right-hand panel

Goal: a tab that shows your content, opens files of your type and reacts to a command.

Permissions: `ui.panel`, `file.open_handler`, `ui.command` (and `ui.status` for a status item).

```python
from asgend_connector import Connector
from pathlib import Path

conn = Connector("me.notes")

@conn.on("file.open")                      # a client opened a .note file
def open_file(params):
    text = Path(params["path"]).read_text(encoding="utf-8", errors="replace")
    return {"title": Path(params["path"]).name, "text": text}   # becomes the panel's content

@conn.on("ui.command.run")
def command(params):
    conn.call("ui.panel.update", {"panel_id": "main", "badge": "new"})
    return {"text": "Panel updated"}

conn.start()
conn.call("ui.panel.register", {"panel_id": "main", "title": "Notes", "kind": "text", "text": "Open a .note file"})
conn.call("file.open_handler.register", {"handler_id": "notes", "panel_id": "main", "extensions": [".note"]})
conn.call("ui.command.register", {"command": "/notes", "description": "Refresh the notes panel"})
conn.call("ui.status.set", {"item_id": "state", "text": "notes ready", "tone": "success"})
conn.wait()
```

- Panel kinds: `text` (plain), `html` (shown sanitized), `url` (a page you serve; `http(s)://` or `asgend://`).
- The panel id seen by clients is `<connector id>/<panel_id>`. Clients list panels with `ui.panels.list` and follow `connector.panel_added/updated/removed` events.
- A client opens a file with `ui.file.open {path}`; the host picks the handler by extension or MIME type, calls your `file.open`, applies your answer to the panel and returns the panel.
- Update the panel at any time with `ui.panel.update` (title, content, badge).

Examples: `examples/python/hello_panel`, `examples/c/hello_panel`, `examples/typescript/hello_panel`.

Check how the tab looks without a client: `asgend-mcp-ui` renders it offscreen (`ui_render_headless` on the Connector directory, `ui_capture` on a running host) — see [../../MCP-UI.md](../../MCP-UI.md) and the agents' recipe `visual_check.md`. Add `ui.surface` and answer `ui.surface.describe` when the tab is a `url` page or shows state the panel content does not hold.
