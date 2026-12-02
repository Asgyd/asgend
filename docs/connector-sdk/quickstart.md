# Quickstart: hello-connector in 15 minutes

You need a running ASGEND daemon and `asgend-connector` (installed with ASGEND).

## 1. Create

```bash
asgend-connector new ~/.config/asgend/connectors/hello --id me.hello --lang python --kind panel
```

This writes `connector.json`, `main.py` and a copy of the SDK (`asgend_connector.py`). The manifest:

```json
{
  "id": "me.hello",
  "name": "me.hello",
  "description": "Describe what the Connector does.",
  "version": "0.1.0",
  "sdk_version": "1.0",
  "transport": {"type": "process", "command": "python3", "args": ["main.py"]},
  "permissions": ["ui.panel", "ui.command"]
}
```

`main.py` registers a tab and a `/hi` command:

```python
from asgend_connector import Connector

conn = Connector("me.hello")

@conn.on("ui.command.run")
def run(params):
    return {"text": f"Hello, {params['args'] or 'world'}!"}

conn.start()
conn.call("ui.panel.register", {"panel_id": "main", "title": "My panel", "kind": "text", "text": "Hello"})
conn.call("ui.command.register", {"command": "/hi", "description": "Say hello"})
conn.wait()
```

## 2. Check and test without the daemon

```bash
asgend-connector check ~/.config/asgend/connectors/hello
asgend-connector test ~/.config/asgend/connectors/hello
```

`check` validates the manifest and compares the methods your code calls with the permissions you ask for. `test` runs the Connector against a mock host that validates every call against the protocol schema, runs your command, pings and stops the Connector:

```
PASS connector.hello
PASS start and register
PASS connector.ping
PASS ui.command.run /hi: Hello, test!
PASS connector.shutdown
PASS exits after shutdown
test me.hello: ok
```

Add `--json` for machine-readable output.

## 3. Approve and run

```bash
asgend-cli connector list
asgend-cli connector approve me.hello
```

The host starts the Connector; the tab appears in the clients (`ui.panels.list`) and `/hi` in their command list. `asgend-cli connector reload me.hello` restarts it after a change.

## Next

- C: `--lang c` (then `make`), TypeScript: `--lang typescript` (Node.js 22+).
- Kinds: `panel`, `hook`, `node`, `capability`; the [guides](guides/) cover the rest.
- [lifecycle.md](lifecycle.md) for logs and debugging.
