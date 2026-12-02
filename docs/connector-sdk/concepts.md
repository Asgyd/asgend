# Concepts

## What a Connector is

A Connector is a program (or a shared library) with a manifest, `connector.json`. The ASGEND host discovers manifests in the directories of `[connectors] dirs` (default `~/.config/asgend/connectors`, one sub-directory per Connector), the user approves the permissions the manifest asks for, and the host starts the Connector. From then on the two talk JSON-RPC 2.0 over one connection: the Connector calls host methods (register a tab, a hook, a node...), the host calls Connector methods (run a hook, open a file, complete a chat...).

## Transports

| `transport.type` | Who starts it | Connection |
|---|---|---|
| `process` (default choice) | the host | the Connector's stdin/stdout; `ASGEND_CONNECTOR_TRANSPORT=stdio` is set |
| `external` | you | the host's Unix socket (`server.unix_socket.path`) or TCP port; `connector.hello` carries the token printed at approval |
| `library` | the host, in process | the C ABI in `asgend_connector.h`; the same JSON-RPC messages as text |

All three speak the same messages, so the code moves between transports unchanged. Use `process` unless the Connector must run elsewhere (`external`) or a hook must answer in microseconds (`library`; a crash takes the daemon down).

## What a Connector can do

| Extension point | Methods | Permission |
|---|---|---|
| Tabs of the right-hand panel | `ui.panel.register/update/unregister` | `ui.panel` |
| Slash commands, status items | `ui.command.register`, `ui.status.set` | `ui.command`, `ui.status` |
| Offscreen rendering and snapshots of tabs | host calls `ui.surface.describe` / `ui.surface.capture` | `ui.surface` |
| Open files of its type | `file.open_handler.register` → host calls `file.open` | `file.open_handler` |
| Orchestrator hooks | `hooks.register` → host calls `hook.invoke` | `hooks.<hook>`, to block also `orchestrator.block` |
| Models | `node.provide` → host calls `node.complete` (or uses your OpenAI-compatible URL) | `node.provide` |
| Functions for agents | `capability.provide` → host calls `capability.invoke` | `capability.provide` |
| Knowledge and skills for agents | `knowledge.provide`, `skills.provide` | same names |
| Task sources and result sinks | `source.register` + `task.submit`, `sink.register` → host calls `sink.deliver` | `source.register`, `task.submit`, `sink.register` |
| Act as a client | `task.*`, `events.subscribe`, `workspace.*`, `ui.panels.list`, ... | `task.submit`, `task.read`, `events.subscribe`, `files.read`, `ui.client`, ... |

## Orchestrator hooks

| Hook | When | May change | May block |
|---|---|---|---|
| `pre_classify` | before classification | the task text | yes |
| `post_classify` | after classification | class, type, tier | yes |
| `pre_select` | before the agent's four resource selections | add skills, knowledge, system prompts, MCP entries | yes |
| `post_select` | after the profile is assembled | add resources, remove functions, change the model | yes |
| `pre_dispatch` | before each subtask reaches its agent | the subtask text | yes |
| `post_agent` | after an agent answered | result, solved, compaction | no |
| `on_error`, `on_complete` | the task finished | — (observe) | no |

Hooks run in priority order (higher first, ties by Connector id); each sees the payload as changed by the previous ones. A hook that fails, answers outside the schema or exceeds its timeout (default 2000 ms, capped by `[connectors] hook_timeout_max_ms` and the manifest's `limits.hook_timeout_ms`) is skipped: it never stops a task. A block stops the task with the reason; it is not retried.

## Permissions: deny by default

Every method needs a permission; the manifest lists them; the user approves the list (`asgend-cli connector approve <id>`). Approval covers the id, transport, permissions and integrity hash: a new version with the same ones keeps its approval, a changed list needs approval again. Owner-only operations (approving Connectors, changing permissions) are never available to a Connector.

## Lifecycle

discover → (pending approval) → approve → start → `connector.hello` → registrations → running → health checks (`connector.ping` every 10 s) → stop / crash → restart with back-off (`limits.max_restarts`, default 5) → reload. Everything a Connector registered disappears when it disconnects and comes back when it registers again.

## Events

The host emits `connector.state`, `connector.panel_added`, `connector.panel_updated`, `connector.panel_removed` and `connector.status_changed` on the event stream (task id `_connectors`), and task events `connector_hook`, `connector_hook_failed`, `task_blocked` and `task_rewritten` for hooks.
