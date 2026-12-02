---
title: Connector SDK: a node that provides models
description: Writing an ASGEND Connector when the task asks to make my model / LLM / endpoint available to ASGEND.
---
<!-- Generated from docs/connector-sdk/agents/recipes/node_provider.md by scripts/gen_connector_docs.py. -->
# Recipe: a node that provides models

Use when the task says: make my model / LLM / endpoint available to ASGEND.

Permission: `node.provide`.

```json title=connector.json
{
  "id": "example.rules-model",
  "name": "Rules model",
  "description": "A tiny rule-based model that answers greetings.",
  "version": "1.0.0",
  "sdk_version": "1.0",
  "transport": {"type": "process", "command": "python3", "args": ["main.py"]},
  "permissions": ["node.provide"]
}
```

```python title=main.py
from asgend_connector import Connector

conn = Connector("example.rules-model")


def last_user_text(messages):
    for message in reversed(messages):
        if message.get("role") == "user" and isinstance(message.get("content"), str):
            return message["content"]
    return ""


@conn.on("node.complete")
def complete(params):
    text = last_user_text(params["messages"])
    answer = "Hello!" if "hello" in text.lower() else "I only answer greetings."
    return {"content": answer}


conn.start()
conn.call("node.provide", {"node_id": "rules", "protocol": "connector",
                           "models": [{"id": "rules-greeter", "name": "Rules greeter", "tier": "ultra-fast"}]})
conn.wait()
```

Expected `test` output includes `PASS node.complete rules-greeter: Hello!`.

For an OpenAI-compatible server use `"protocol": "openai", "base_url": "http://host:8000/v1", "api_key_env": "MY_KEY"` and no `node.complete` handler: the host calls the endpoint itself.

Notes:
- `messages` and `functions` use the OpenAI chat format; answer `{"content": ...}` or `{"content": "", "tool_calls": [...]}`.
- `tier`: `ultra-fast`, `fast`, `medium`, `small`, `large`, `high` — tasks of that tier may use the model.

Typical errors:
- `-32009 model id '...' is already used by another node` → choose a unique id.
- `-32602 /models/0/id must match the pattern` → letters, digits, `_`, `-` only.
- `protocol "openai" needs base_url` → add it.

Full SDK documentation for agents: docs/connector-sdk/agents/AGENTS.md (MCP resource asgend://docs/connector-sdk/agents/AGENTS.md).
