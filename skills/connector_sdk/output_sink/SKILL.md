---
title: Connector SDK: send results somewhere (sink)
description: Writing an ASGEND Connector when the task asks to when a task finishes, send / save / post the result somewhere; chain tasks.
---
<!-- Generated from docs/connector-sdk/agents/recipes/output_sink.md by scripts/gen_connector_docs.py. -->
# Recipe: send results somewhere (sink)

Use when the task says: when a task finishes, send / save / post the result somewhere; chain tasks.

Permission: `sink.register`.

```json title=connector.json
{
  "id": "example.result-log",
  "name": "Result log",
  "description": "Appends every finished task to a JSON-lines file.",
  "version": "1.0.0",
  "sdk_version": "1.0",
  "transport": {"type": "process", "command": "python3", "args": ["main.py"]},
  "permissions": ["sink.register"]
}
```

```python title=main.py
import json
import os
from asgend_connector import Connector

conn = Connector("example.result-log")
LOG = os.environ.get("RESULT_LOG", "/tmp/asgend-results.jsonl")


@conn.on("sink.deliver")
def deliver(params):
    results = (params.get("result") or {}).get("agent_results") or []
    row = {"task_id": params["task_id"], "status": params["status"], "source": params.get("source", ""),
           "result": results[0].get("result", "") if results else ""}
    with open(LOG, "a", encoding="utf-8") as f:
        f.write(json.dumps(row) + "\n")
    return {}


conn.start()
conn.call("sink.register", {"sink_id": "log", "statuses": ["completed", "failed"]})
conn.wait()
```

Expected `test` output includes `PASS sink.deliver log`.

Notes:
- Filters: `sources` (list of `<connector>/<source_id>`) and `statuses`; without them every finished task arrives.
- Answer within 10 s; do slow delivery in a background thread.
- To chain: inside `deliver`, call `task.submit` (needs `task.submit`) with the next step.

Typical errors:
- `-32602 /statuses/0 must be one of [...]` → use completed, completed_without_model, failed, cancelled.

Full SDK documentation for agents: docs/connector-sdk/agents/AGENTS.md (MCP resource asgend://docs/connector-sdk/agents/AGENTS.md).
