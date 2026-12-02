# Guide: a hook in the orchestrator

Goal: take part in how ASGEND handles tasks — check, rewrite, re-route or block them.

Permissions: `hooks.<hook>` for each hook; `orchestrator.block` to block.

```python
conn = Connector("me.policy")

@conn.hook("pre_classify", priority=10, timeout_ms=500)
def policy(task_id, payload):
    if "password" in payload["task"].lower():
        return {"action": "block", "reason": "tasks must not contain passwords"}
    return None                                    # continue unchanged

@conn.hook("post_classify")
def route(task_id, payload):
    if payload["task"].startswith("[quick]"):
        return {"action": "modify", "patch": {"class": "low", "tier": "fast"}}

@conn.hook("pre_select")
def always_review(task_id, payload):
    return {"action": "modify", "patch": {"add": {"skills": ["review/SKILL.md"]}}}   # paths in the skills catalog

@conn.hook("post_agent")
def sign(task_id, payload):
    return {"action": "modify", "patch": {"result": payload["result"] + "\n-- checked"}}

conn.start()
conn.wait()
```

Answers: `{"action": "continue"}`, `{"action": "modify", "patch": {...}}` or `{"action": "block", "reason": "..."}`. Each hook's payload and allowed patch are in the [protocol reference](../reference/protocol.md#hooks); a patch outside its schema is rejected and the hook counts as failed.

Rules the host enforces:
- order: priority (higher first), then Connector id; patches apply in that order;
- objects in patches merge, arrays append without duplicates, other values replace;
- a timeout (default 2000 ms) or an error skips the hook (`connector_hook_failed`) — the task goes on;
- a block needs `orchestrator.block` and a hook that can block; the task fails with "blocked by Connector …" and is not retried.

Examples: `examples/python/task_guard`, `examples/typescript/prefix_hook`, `examples/c/signature_hook` (in-process).
