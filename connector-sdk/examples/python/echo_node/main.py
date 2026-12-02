#!/usr/bin/env python3
"""Echo node: registers a model whose answers come from this Connector (node.complete)."""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "python"))
from asgend_connector import Connector

conn = Connector("example.echo-node")


@conn.on("node.complete")
def complete(params):
    users = [m for m in params["messages"] if m.get("role") == "user"]
    last = users[-1]["content"] if users else ""
    if isinstance(last, list):  # content parts
        last = " ".join(part.get("text", "") for part in last if isinstance(part, dict))
    first_line = last.strip().splitlines()[0] if last.strip() else ""
    return {"content": f"echo-node[{params['model']}]: {first_line[:120]}"}


conn.start()
conn.call("node.provide", {"node_id": "echo", "protocol": "connector",
                           "models": [{"id": "connector-echo", "name": "Echo model", "tier": "fast"}]})
conn.wait()
