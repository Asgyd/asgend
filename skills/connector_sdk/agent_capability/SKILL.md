---
title: Connector SDK: a function for agents (capability)
description: Writing an ASGEND Connector when the task asks to agents should be able to call X; give the agent a new ability.
---
<!-- Generated from docs/connector-sdk/agents/recipes/agent_capability.md by scripts/gen_connector_docs.py. -->
# Recipe: a function for agents (capability)

Use when the task says: agents should be able to call X; give the agent a new ability.

Permission: `capability.provide`; the manifest needs `agent_description`.

```json title=connector.json
{
  "id": "example.unit-converter",
  "name": "Unit converter",
  "description": "Converts lengths between units for agents.",
  "agent_description": "Converts lengths exactly between millimetres, centimetres, metres, kilometres, inches and feet. Use it whenever a task needs a unit conversion.",
  "version": "1.0.0",
  "sdk_version": "1.0",
  "transport": {"type": "process", "command": "python3", "args": ["main.py"]},
  "permissions": ["capability.provide"]
}
```

```python title=main.py
from asgend_connector import Connector

conn = Connector("example.unit-converter")
METRES = {"mm": 0.001, "cm": 0.01, "m": 1.0, "km": 1000.0, "in": 0.0254, "ft": 0.3048}


@conn.on("capability.invoke")
def invoke(params):
    args = params["arguments"]
    if params["name"] != "convert_length":
        return {"ok": False, "error": "unknown function"}
    if args["from_unit"] not in METRES or args["to_unit"] not in METRES:
        return {"ok": False, "error": "units must be one of " + ", ".join(METRES)}
    value = args["value"] * METRES[args["from_unit"]] / METRES[args["to_unit"]]
    return {"ok": True, "result": {"value": round(value, 6), "unit": args["to_unit"]}}


conn.start()
conn.call("capability.provide", {
    "name": "convert_length",
    "description": "Convert a length. Returns {value, unit}.",
    "input_schema": {
        "type": "object",
        "properties": {"value": {"type": "number"},
                       "from_unit": {"type": "string", "enum": list(METRES)},
                       "to_unit": {"type": "string", "enum": list(METRES)}},
        "required": ["value", "from_unit", "to_unit"]}})
conn.wait()
```

Expected `test` output includes `PASS capability.invoke convert_length`.

How agents get it: the decision model sees your Connector in the MCP catalog as `connector/example.unit-converter.md` (from `agent_description` and the function list) and selects it when it fits; the agent then has the function `cap__example_unit_converter__convert_length`.

Typical errors:
- `check`: `a Connector that provides capabilities needs agent_description` → add it.
- `-32602 cap__<connector>__<name> must fit in 64 characters` → shorten the name.
- `arguments do not match the schema` (seen by the agent) → the schema is enforced before your handler; make it say what you need.

Full SDK documentation for agents: docs/connector-sdk/agents/AGENTS.md (MCP resource asgend://docs/connector-sdk/agents/AGENTS.md).
