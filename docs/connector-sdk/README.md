# ASGEND Connector SDK

A **Connector** extends ASGEND from the inside: it adds tabs to the clients, opens files of its own type, takes part in the orchestrator's pipeline, brings its own models, offers functions to agents, feeds tasks in and takes results out. An MCP server only offers functions; a Connector can do that and everything above. ASGEND's own terminal client is a Connector (`builtin.cli`) and can be replaced by yours.

SDK version: **1.0** · protocol: JSON-RPC 2.0, one JSON object per line.

| Document | For |
|---|---|
| [concepts.md](concepts.md) | what a Connector is, transports, permissions, lifecycle |
| [quickstart.md](quickstart.md) | a working Connector in 15 minutes |
| [reference/protocol.md](reference/protocol.md) | every method, hook, event, error code, permission (generated) |
| [reference/manifest.md](reference/manifest.md) | `connector.json` (generated) |
| [guides/](guides/) | a Cowork panel, a task source, a node, an orchestrator hook, a capability for agents, sinks and chains |
| [lifecycle.md](lifecycle.md) | start, health, restart, reload, debugging, logs, testing |
| [security.md](security.md) | permissions, approval, isolation, integrity, publishing |
| [examples.md](examples.md) | the 11 example Connectors (Python, C, TypeScript) |
| [versioning.md](versioning.md) | versions, compatibility, deprecations, migration |
| [agents/AGENTS.md](agents/AGENTS.md) | the compact set for an LLM agent that writes a Connector |

SDK files: `connector-sdk/` — `schemas/` (the protocol, used by the host itself), `python/asgend_connector.py`, `typescript/asgend_connector.ts`, `c/asgend_connector_client.{c,h}`, `include/asgend_connector.h` (in-process C ABI), `examples/`, and the `asgend-connector` program (`new`, `check`, `test`).
