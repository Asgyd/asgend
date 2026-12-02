---
title: Connector SDK: an external source of tasks
description: Writing an ASGEND Connector when the task asks to tasks come from a mailbox, a queue, a webhook, a chat, a file drop.
---
<!-- Generated from docs/connector-sdk/agents/recipes/task_source.md by scripts/gen_connector_docs.py. -->
# Recipe: an external source of tasks

Use when the task says: tasks come from a mailbox, a queue, a webhook, a chat, a file drop.

Permissions: `source.register`, `task.submit`, and `ui.command` here to trigger it by hand.

```json title=connector.json
{
  "id": "example.drop-folder",
  "name": "Drop folder",
  "description": "Turns text files dropped into a folder into tasks.",
  "version": "1.0.0",
  "sdk_version": "1.0",
  "transport": {"type": "process", "command": "python3", "args": ["main.py"]},
  "permissions": ["source.register", "task.submit", "ui.command"]
}
```

```python title=main.py
import os
from pathlib import Path
from asgend_connector import Connector

conn = Connector("example.drop-folder")
FOLDER = Path(os.environ.get("DROP_FOLDER", "/tmp/asgend-drop"))


def submit_new_files():
    submitted = []
    FOLDER.mkdir(parents=True, exist_ok=True)
    for path in sorted(FOLDER.glob("*.txt")):
        text = path.read_text(encoding="utf-8", errors="replace").strip()
        if text:
            accepted = conn.call("task.submit", {"task": text, "source": "folder", "idempotency_key": path.name})
            submitted.append(accepted["task_id"])
        path.rename(path.with_suffix(".done"))
    return submitted


@conn.on("ui.command.run")
def scan(params):
    return {"text": f"submitted {len(submit_new_files())} task(s)"}


conn.start()
conn.call("source.register", {"source_id": "folder", "description": "Text files dropped into the folder"})
conn.call("ui.command.register", {"command": "/scan-drop", "description": "Submit the dropped files as tasks"})
conn.wait()
```

Expected `test` output includes `PASS ui.command.run /scan-drop: submitted 0 task(s)`.

Notes:
- Tasks carry the source `example.drop-folder/folder`; sinks can filter on it.
- `idempotency_key` makes a re-submitted file a no-op.
- For continuous polling run a background thread that calls `submit_new_files()` periodically.

Typical errors:
- `-32004 source "x" is not registered` → call `source.register` with that `source_id` first.
- `-32003 permission denied: this needs "task.submit"` → add `task.submit`.

Full SDK documentation for agents: docs/connector-sdk/agents/AGENTS.md (MCP resource asgend://docs/connector-sdk/agents/AGENTS.md).
