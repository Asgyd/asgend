# AGENTS.md — writing an ASGEND Connector

You are writing a **Connector**: a small program that plugs into the ASGEND host. Read this file, pick one recipe, copy it, change it, check it, test it. Do not read the host's source code: everything you need is here.

## 1. What a Connector is

- A directory with `connector.json` (the manifest) and a program (`main.py`, `main.ts` or a C binary).
- The host starts the program; stdin/stdout carry JSON-RPC 2.0, **one JSON object per line**. Logs go to **stderr**, never stdout.
- The program calls `connector.hello` first, then registers what it offers, then answers the host's requests until `connector.shutdown`.
- Every method needs a **permission** listed in the manifest. Missing permission → error `-32003`.

## 2. Choose the type

| The task says | Type | Recipe |
|---|---|---|
| show something in a tab / panel / sidebar | panel | `recipes/panel_tab.md` |
| open files of type X | file handler | `recipes/file_open_handler.md` |
| check, rewrite, block or re-route tasks | orchestrator hook | `recipes/orchestrator_hook.md` |
| bring a model / an LLM endpoint | node | `recipes/node_provider.md` |
| tasks come from somewhere outside | source | `recipes/task_source.md` |
| results must go somewhere | sink | `recipes/output_sink.md` |
| agents need a new function | capability | `recipes/agent_capability.md` |
| agents need reference text or a skill | knowledge / skills | `recipes/knowledge_provider.md` |
| react to the user's selection, capture the UI | selection and capture | `recipes/selection_and_capture.md` |
| check how a tab looks, fix its layout | visual check | `recipes/visual_check.md` |
| an existing MCP server should become a Connector | wrap MCP | `recipes/wrap_mcp.md` |

Several types can live in one Connector: add each one's permissions.

## 3. Work in this order

1. Create: `asgend-connector new <dir> --id vendor.name --lang python --kind panel|hook|node|capability`
   (or copy the recipe's files). Python is the simplest; the SDK file is copied next to `main.py`.
2. Edit `main.py` following the recipe. Keep the manifest's `permissions` exactly what the code uses.
3. Check: `asgend-connector check <dir> --json` → fix every error; each has `path`, `message` and `hint`.
4. Test: `asgend-connector test <dir> --json` → every check must be `"ok": true`.
5. See it (tabs only): `ui_render_headless {"connector_dir": "<dir>"}` of `asgend-mcp-ui` → fix `tree.issues` and what looks wrong → render again → `ui_capture_diff` the two `snapshot_id`s. Details: `recipes/visual_check.md`.
6. Tell the user to run `asgend-cli connector approve <id>`.

Repeat 3–5 after every change. `"ok": true` from both commands means the host will accept the Connector.

## 4. The manifest

```json
{
  "id": "vendor.name",
  "name": "Readable name",
  "description": "One sentence for people.",
  "version": "1.0.0",
  "sdk_version": "1.0",
  "transport": {"type": "process", "command": "python3", "args": ["main.py"]},
  "permissions": ["ui.panel"]
}
```

- `id`: lowercase, dotted, at least two parts: `vendor.name`.
- `version`: `X.Y.Z`. `sdk_version`: `"1.0"`.
- Add `"agent_description"` when you provide capabilities.
- Full schema: `schemas/manifest.schema.json`.

## 5. The Python SDK in five lines

```python
from asgend_connector import Connector, ConnectorError
conn = Connector("vendor.name")
@conn.on("ui.command.run")                  # host -> Connector request; return the result dict
def run(params): return {"text": "hi"}
@conn.hook("pre_classify")                  # orchestrator hook; return None to continue
def hook(task_id, payload): return None
conn.start()                                # connect + connector.hello + register hooks
conn.call("ui.command.register", {"command": "/hi", "description": "Say hi"})   # Connector -> host
conn.wait()                                 # serve requests until shutdown
```

Raise `ConnectorError(code, message)` in a handler to answer with an error. TypeScript: `conn.on(...)`, `conn.hook(name, fn)`, `await conn.start()`, `await conn.call(...)`, `await conn.wait()`. C: see `examples/c/`.

## 6. Permissions you will need

| Method you call | Permission |
|---|---|
| `ui.panel.register`, `ui.panel.update`, `ui.panel.unregister` | `ui.panel` |
| `ui.command.register` | `ui.command` |
| `ui.status.set` | `ui.status` |
| answering `ui.surface.describe` / `ui.surface.capture` | `ui.surface` |
| `file.open_handler.register` | `file.open_handler` |
| `hooks.register` with hook H | `hooks.H`; answering `block` also needs `orchestrator.block` |
| `node.provide` | `node.provide` |
| `capability.provide` | `capability.provide` |
| `knowledge.provide` / `skills.provide` | `knowledge.provide` / `skills.provide` |
| `source.register` | `source.register` |
| `sink.register` | `sink.register` |
| `task.submit` | `task.submit` |
| `task.status`, `task.events`, `task.list` | `task.read` |
| `events.subscribe` | `events.subscribe` |

Full table: `llms-full.txt`, section "Permissions".

## 7. Requests the host sends you

| Method | When | Answer |
|---|---|---|
| `hook.invoke` | a registered hook runs | `{"action": "continue"}` / `{"action": "modify", "patch": {...}}` / `{"action": "block", "reason": "..."}` |
| `file.open` | a client opens your file type | `{"title"?, "text" or "html" or "url"}` |
| `ui.command.run` | a user runs your command | `{"text": "..."}` |
| `node.complete` | a task uses your model | `{"content": "..."}` |
| `capability.invoke` | an agent calls your function | `{"ok": true, "result": ...}` or `{"ok": false, "error": "..."}` |
| `sink.deliver` | a matching task finished | `{}` |
| `ui.surface.describe` | a tab is rendered offscreen | `{"kind": "html", "html": "..."}` |
| `connector.ping` | health check every 10 s | `{}` (the SDK answers) |
| `connector.shutdown` | the host stops you | `{}` then exit (the SDK does it) |

## 8. Do not

- Do not print to stdout; use stderr or `conn.log(...)`.
- Do not call any method before `connector.hello` (`conn.start()` does it first).
- Do not request permissions you do not use; `check` warns about them.
- Do not block for long in hooks: the default timeout is 2000 ms, then the hook is skipped.
- Do not invent methods or fields: everything not in `schemas/protocol.json` is rejected with `-32601` or `-32602`.
- Do not store secrets in the manifest; read them from the environment.
- Do not edit the SDK file you vendored.

## 9. When something fails

Look the error code up in `errors.md`: each code has the cause and the exact fix. Before you finish, go through `checklist.md`.
