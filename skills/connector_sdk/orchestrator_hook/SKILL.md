---
title: Connector SDK: an orchestrator hook
description: Writing an ASGEND Connector when the task asks to check, rewrite, re-route or block tasks; enforce a policy; add something to every result.
---
<!-- Generated from docs/connector-sdk/agents/recipes/orchestrator_hook.md by scripts/gen_connector_docs.py. -->
# Recipe: an orchestrator hook

Use when the task says: check, rewrite, re-route or block tasks; enforce a policy; add something to every result.

Permissions: `hooks.<hook>` for each hook you register; `orchestrator.block` if you answer `block`.

```json title=connector.json
{
  "id": "example.secret-guard",
  "name": "Secret guard",
  "description": "Blocks tasks that contain secrets and marks urgent tasks as fast.",
  "version": "1.0.0",
  "sdk_version": "1.0",
  "transport": {"type": "process", "command": "python3", "args": ["main.py"]},
  "permissions": ["hooks.pre_classify", "hooks.post_classify", "orchestrator.block"],
  "limits": {"hook_timeout_ms": 1000}
}
```

```python title=main.py
import re
from asgend_connector import Connector

conn = Connector("example.secret-guard")
SECRET = re.compile(r"(api[_-]?key|password)\s*[:=]\s*\S+", re.IGNORECASE)


@conn.hook("pre_classify", priority=100, timeout_ms=500)
def guard(task_id, payload):
    if SECRET.search(payload.get("task", "")):
        return {"action": "block", "reason": "the task contains a secret; remove it and submit again"}
    return None


@conn.hook("post_classify")
def urgent(task_id, payload):
    if "URGENT" in payload.get("task", ""):
        return {"action": "modify", "patch": {"tier": "fast"}}
    return None


conn.start()
conn.wait()
```

Expected `test` output includes `PASS hook pre_classify: continue (1 ms)` and `PASS hook post_classify: continue (1 ms)`.

Hooks, payloads and allowed patches:

| Hook | Payload | Patch | Block |
|---|---|---|---|
| `pre_classify` | task, session_id, source | task | yes |
| `post_classify` | task, classification | class, type, tier | yes |
| `pre_select` | task, classification | add {skills, knowledge, system_prompts, mcp} | yes |
| `post_select` | task, profile | add, remove_functions, model_id | yes |
| `pre_dispatch` | subtask_id, title, task, tier, contract | task | yes |
| `post_agent` | subtask_id, solved, result, compaction | result, solved, compaction | no |
| `on_error` / `on_complete` | error / status, agent_results | — | no |

Typical errors:
- `-32003 permission denied: this needs "hooks.post_classify"` → add the hook's permission.
- `connector_hook_failed: invalid patch` → the patch has a field the hook does not allow (see the table).
- `block needs the permission orchestrator.block` → add it, or answer `modify` instead.
- `no answer within 500 ms` → the hook was skipped; make it faster or raise `timeout_ms` (max 10000).

Full SDK documentation for agents: docs/connector-sdk/agents/AGENTS.md (MCP resource asgend://docs/connector-sdk/agents/AGENTS.md).
