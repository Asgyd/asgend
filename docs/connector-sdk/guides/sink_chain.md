# Guide: sinks and chains

Goal: results of finished tasks go somewhere else — another application, a file, a chat, or the next task.

Permission: `sink.register` (and `task.submit` to chain).

```python
conn = Connector("me.outbox")

@conn.on("sink.deliver")
def deliver(params):
    # params: sink_id, task_id, status, source, result (the task result object)
    results = params["result"].get("agent_results", [])
    send_somewhere(params["task_id"], params["status"], results)
    if params["status"] == "completed" and params.get("source") == "me.outbox/first-step":
        conn.call("task.submit", {"task": "Review the previous result: " + results[0]["result"], "source": "second-step"})
    return {}

conn.start()
conn.call("source.register", {"source_id": "first-step", "description": "First step of the chain"})
conn.call("source.register", {"source_id": "second-step", "description": "Second step of the chain"})
conn.call("sink.register", {"sink_id": "main", "sources": ["me.outbox/first-step", "me.outbox/second-step"],
                            "statuses": ["completed", "failed"]})
conn.wait()
```

- Without `sources` and `statuses` a sink receives every finished task.
- Delivery happens after the task's final status is stored; answer within 10 s.
- A chain is a sink that submits the next task; mark each step with a `source` so the sink can tell them apart.

Example: `examples/python/word_tools` (the `outbox` sink shows finished tasks in a tab).
