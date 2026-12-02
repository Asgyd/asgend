#!/usr/bin/env python3
"""Hello panel: a tab, a file handler for .hello files, a /hello command, a status item."""
import html
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "python"))  # the SDK; vendor it in your own Connector
from asgend_connector import Connector

conn = Connector("example.hello-panel")


@conn.on("file.open")
def open_file(params):
    text = Path(params["path"]).read_text(encoding="utf-8", errors="replace")
    state.update(title=Path(params["path"]).name, text=f"Hello file:\n{text}")
    return {"title": state["title"], "text": state["text"]}


state = {"text": "Open a .hello file.", "title": "Hello"}


@conn.on("ui.surface.describe")
def describe(params):
    # What the tab shows, for offscreen rendering (asgend-mcp-ui) without a client.
    return {"kind": "html", "title": state["title"],
            "html": f"<h2>{html.escape(state['title'])}</h2><pre>{html.escape(state['text'])}</pre><p>Rendered offscreen.</p>"}


@conn.on("ui.command.run")
def hello(params):
    name = params["args"].strip() or "world"
    return {"text": f"Hello, {name}!"}


conn.start()
conn.call("ui.panel.register", {"panel_id": "main", "title": "Hello", "kind": "text", "text": "Open a .hello file."})
conn.call("file.open_handler.register", {"handler_id": "hello-files", "panel_id": "main",
                                         "extensions": [".hello"], "mime_types": ["text/x-hello"]})
conn.call("ui.command.register", {"command": "/hello", "description": "Say hello", "args_hint": "[name]"})
conn.call("ui.status.set", {"item_id": "state", "text": "hello ready", "tone": "success"})
conn.wait()
