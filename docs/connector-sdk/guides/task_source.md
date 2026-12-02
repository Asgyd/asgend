# Guide: an external source of tasks

Goal: tasks arrive from outside (a queue, a webhook, a chat) and go into ASGEND's queue, marked with where they came from.

Permissions: `source.register`, `task.submit` (and `task.read` to follow them).

```python
conn = Connector("me.inbox")
conn.start()
conn.call("source.register", {"source_id": "mail", "description": "Tasks from the support mailbox"})

def on_new_mail(subject, body):
    accepted = conn.call("task.submit", {"task": f"{subject}\n\n{body}", "source": "mail", "priority": 5})
    return accepted["task_id"]
```

- `source` must be a `source_id` you registered; the task is stored with source `me.inbox/mail`. Without `source` the task carries your Connector id.
- `task.submit` takes the same parameters as for any client: `task`, `session_id`, `priority` (0–9), `idempotency_key` (use it to avoid duplicates when your source redelivers).
- Follow progress with `task.status` / `task.events`, or subscribe to the event stream (`events.subscribe`, permission `events.subscribe`).
- Results go back out through a sink: [sink_chain.md](sink_chain.md).

Example: `examples/python/word_tools` (the `/count` command submits a task from the `inbox` source).
