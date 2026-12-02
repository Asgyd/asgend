# Guide: a function for agents

Goal: agents can call your function when it fits their task.

Permission: `capability.provide`; the manifest needs `agent_description`.

```python
conn = Connector("me.weather")

@conn.on("capability.invoke")
def invoke(params):
    if params["name"] == "forecast":
        return {"ok": True, "result": {"city": params["arguments"]["city"], "forecast": "sunny"}}
    return {"ok": False, "error": "unknown function"}

conn.start()
conn.call("capability.provide", {
    "name": "forecast",
    "description": "Weather forecast for a city for the next three days.",
    "input_schema": {"type": "object", "properties": {"city": {"type": "string"}}, "required": ["city"]}})
conn.wait()
```

How an agent gets it: ASGEND assembles each agent from four selections (skills, system prompts, MCP, knowledge). Your Connector appears in the MCP catalog as `connector/me.weather.md`, described by `agent_description` and the function list. When the decision model selects it, the agent receives the function `cap__me_weather__forecast` (dots and dashes become `_`; the whole name must fit in 64 characters).

- Arguments are validated against `input_schema` before your handler runs.
- Return `{"ok": true, "result": <any JSON>}` or `{"ok": false, "error": "..."}`; the agent sees it as the function's output.
- Write `description` and `agent_description` for a model: what it does, when to use it, what it returns.

Example: `examples/python/word_tools`.
