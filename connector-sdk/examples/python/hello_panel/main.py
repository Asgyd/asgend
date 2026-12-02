#!/usr/bin/env python3
"""Hello panel: a tab, a file handler for .hello files, a /hello command, a status item."""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "python"))  # the SDK; vendor it in your own Connector
from asgend_connector import Connector

conn = Connector("example.hello-panel")


@conn.on("file.open")
def open_file(params):
    text = Path(params["path"]).read_text(encoding="utf-8", errors="replace")
    return {"title": Path(params["path"]).name, "text": f"Hello file:\n{text}"}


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
