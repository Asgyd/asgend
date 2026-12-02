# Guide: a node with your own models

Goal: models that ASGEND can choose for agents, served by you.

Permission: `node.provide`.

## Protocol "connector": you answer every request

```python
conn = Connector("me.local-llm")

@conn.on("node.complete")
def complete(params):
    # params: model, messages (OpenAI chat format), functions (OpenAI tools), temperature
    reply = my_model.generate(params["messages"])
    return {"content": reply}                 # or {"content": "", "tool_calls": [...]}

conn.start()
conn.call("node.provide", {"node_id": "gpu0", "protocol": "connector",
                           "models": [{"id": "my-7b", "name": "My 7B", "tier": "fast", "context_tokens": 32768}]})
conn.wait()
```

## Protocol "openai": point ASGEND at an endpoint

```python
conn.call("node.provide", {"node_id": "remote", "protocol": "openai", "base_url": "https://llm.example.com/v1",
                           "api_key_env": "MY_LLM_KEY", "models": [{"id": "remote-70b", "model_name": "llama-70b", "tier": "high"}]})
```

The host reads the key from its own environment variable; the key never passes through the Connector protocol.

- `tier` decides which tasks the model serves (ultra-fast, fast, medium, small, large, high). Add `"decision": true` to register a decision model.
- Model ids must not clash with the host's other models (`-32009`).
- The models disappear (are disabled) when the Connector disconnects and return when it registers again.
- Answer within the model's request timeout (120 s by default).

Examples: `examples/python/echo_node`, `examples/c/upper_node`, `examples/typescript/reverse_node`.
