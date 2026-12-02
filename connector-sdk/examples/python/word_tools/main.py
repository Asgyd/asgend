#!/usr/bin/env python3
"""Word tools: capability.provide, source.register + task.submit, sink.register."""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "python"))
from asgend_connector import Connector

conn = Connector("example.word-tools")
delivered = []


@conn.on("capability.invoke")
def invoke(params):
    if params["name"] != "word_count":
        return {"ok": False, "error": "unknown capability"}
    return {"ok": True, "result": {"words": len(params["arguments"]["text"].split())}}


@conn.on("ui.command.run")
def count(params):
    accepted = conn.call("task.submit", {"task": f"Count the words: {params['args']}", "source": "inbox"})
    return {"text": f"submitted {accepted['task_id']}"}


@conn.on("sink.deliver")
def deliver(params):
    delivered.append(f"{params['task_id']} {params['status']} {params.get('source', '')}")
    conn.call("ui.panel.update", {"panel_id": "outbox", "text": "\n".join(delivered[-20:])})
    return {}


conn.start()
conn.call("capability.provide", {"name": "word_count", "description": "Count the words of a text.",
                                 "input_schema": {"type": "object", "properties": {"text": {"type": "string"}},
                                                  "required": ["text"], "additionalProperties": False}})
conn.call("source.register", {"source_id": "inbox", "description": "Texts sent with /count"})
conn.call("sink.register", {"sink_id": "outbox", "sources": ["example.word-tools/inbox"]})
conn.call("ui.panel.register", {"panel_id": "outbox", "title": "Counted", "kind": "text", "text": ""})
conn.call("ui.command.register", {"command": "/count", "description": "Count the words of a text", "args_hint": "<text>"})
conn.wait()
