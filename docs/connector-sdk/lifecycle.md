# Lifecycle, debugging, logs, testing

## States

`asgend-cli connector list` (RPC `connector.list`) shows each Connector's state:

| State | Meaning |
|---|---|
| `invalid` | the manifest does not validate; `errors` lists JSON pointers and hints |
| `pending_approval` | waiting for `asgend-cli connector approve <id>` |
| `disabled` | listed in `[connectors] disabled` |
| `stopped` | approved, not running (external Connectors: not connected) |
| `starting` | process started, `connector.hello` not received yet |
| `running` | connected |
| `crashed` | the process exited; restart scheduled (1, 2, 4, 8, 16 s) |
| `failed` | more than `limits.max_restarts` crashes, or the command/library/integrity is wrong; `last_error` says why |

`connector.reload <id>` stops the Connector, re-reads the manifest and starts it again (the restart counter resets).

## Health

The host sends `connector.ping` every 10 s; three missed answers (2 s each) kill the process, which then restarts like a crash. Answer `{}` quickly: the SDKs do this for you.

## Logs

- The Connector's **stderr** goes to `~/.config/asgend/connectors/logs/<id>.log` (process transport). Never write anything but protocol lines to stdout.
- `connector.log {level, message}` writes to the daemon log and the audit trail.
- `~/.config/asgend/connectors/audit.jsonl`: every hello, call, hook result, lifecycle change (rotated at 10 MB).
- Task events `connector_hook` (with `duration_ms`), `connector_hook_failed`, `task_blocked` show hooks per task (`task.events`).

## Debugging

1. `asgend-connector check <dir>` — manifest, files, permission drift.
2. `asgend-connector test <dir>` — the protocol against a mock host, including your hooks with sample payloads, file handlers, commands, nodes, capabilities and sinks. An external Connector is tested with `--command "<how to start it>"` (the SDKs switch to stdio when `ASGEND_CONNECTOR_TRANSPORT=stdio`).
3. Run it under the daemon and read the log and the audit trail.

Error codes and their fixes: [agents/errors.md](agents/errors.md).

## Testing

- **Unit-test** your handlers as plain functions.
- **Conformance**: `asgend-connector test <dir> --json` in CI; it exits non-zero on any protocol error.
- **Against a real host**: start a daemon with mock models (`api_type = "mock"`) and your Connector directory in `[connectors] dirs`; approve with `connector.approve` over RPC. ASGEND's own tests do exactly this (`tests/test_connectors.py`, `tests/test_connector_sdk_examples.py`).
