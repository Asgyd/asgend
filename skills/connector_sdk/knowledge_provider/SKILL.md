---
title: Connector SDK: knowledge and skills for agents
description: Writing an ASGEND Connector when the task asks to agents should know about X (reference text, a style guide, a how-to).
---
<!-- Generated from docs/connector-sdk/agents/recipes/knowledge_provider.md by scripts/gen_connector_docs.py. -->
# Recipe: knowledge and skills for agents

Use when the task says: agents should know about X (reference text, a style guide, a how-to).

Permissions: `knowledge.provide` and/or `skills.provide`.

```json title=connector.json
{
  "id": "example.style-guide",
  "name": "Style guide",
  "description": "Gives agents the team's writing style guide and a review skill.",
  "version": "1.0.0",
  "sdk_version": "1.0",
  "transport": {"type": "process", "command": "python3", "args": ["main.py"]},
  "permissions": ["knowledge.provide", "skills.provide"]
}
```

```python title=main.py
from asgend_connector import Connector

conn = Connector("example.style-guide")

conn.start()
conn.call("knowledge.provide", {
    "name": "writing-style",
    "title": "Team writing style",
    "description": "Rules for tone, headings and terminology in customer-facing texts.",
    "content": "# Team writing style\n\n- Plain words, short sentences.\n- Headings in sentence case.\n- Say 'workspace', never 'project folder'.\n"})
conn.call("skills.provide", {
    "name": "style-review",
    "title": "Review a text against the style guide",
    "description": "Steps to review a customer-facing text for tone and terminology.",
    "content": "1. Read the text once for meaning.\n2. Mark sentences over 25 words.\n3. Replace forbidden terms.\n4. Report the changes as a list.\n"})
conn.wait()
```

Expected `test` output: `PASS registrations: {"knowledge.provide":1,"skills.provide":1}`.

Notes:
- Entries join the catalogs the decision model chooses from (`connector/<id>/<name>.md` for knowledge, `connector/<id>/<name>` for skills). Write `title` and `description` so the right tasks pick them.
- Calling `provide` again with the same `name` replaces the entry; entries disappear when the Connector stops.
- Content is limited to 60 000 characters; knowledge goes into the agent's prompt as reference data.

Typical errors:
- `-32602 /description must be at most 390 characters` → shorten it.

Full SDK documentation for agents: docs/connector-sdk/agents/AGENTS.md (MCP resource asgend://docs/connector-sdk/agents/AGENTS.md).
