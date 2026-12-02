# Security and publishing

## The model

- **Deny by default.** A Connector can call only the methods its approved permissions allow; owner operations (approving Connectors, `config.save` without `config.write`, ...) are refused with `-32003`.
- **Approval.** The user approves the manifest's id, transport, permissions and integrity hash. Changing any of them requires approval again. Approval data lives in `~/.config/asgend/connectors/approvals.json` (mode 0600).
- **Tokens.** An external Connector authenticates with the token shown once at approval; the host stores only its SHA-256. A process or library Connector needs no token: the host started it.
- **Isolation.** Process Connectors run as separate processes in their own session with a clean environment (PATH, HOME, LANG, TZ, LC_ALL plus the manifest's `env`), no core dumps and at most 256 open files. The shared sandbox library (phase 7, `docs/SANDBOX.md`) isolates commands and MCP servers with namespaces, Landlock and seccomp; process Connectors get those layers together with a network profile in their manifest (phase 12).
- **Integrity.** `integrity.sha256` pins the executable or library; a mismatch stops the start.
- **Failure containment.** A hook that fails or is slow is skipped; a Connector that crashes is restarted; neither stops tasks or the daemon. Library Connectors are the exception: they run in the daemon's process.
- **Audit.** Every call, hook and lifecycle change is appended to `audit.jsonl`.

## Rules for Connector authors

- Ask for the least: `asgend-connector check` warns about permissions the code does not use.
- Never log secrets; take API keys from the environment (`node.provide` uses `api_key_env`, the host reads the variable).
- Treat task text, file contents and agent output as untrusted data.
- Keep hooks fast: they run inside the task pipeline.
- Clients treat panel HTML as untrusted and show it sanitized: do not rely on scripts in it.

## Publishing

1. `asgend-connector check` and `test --json` pass.
2. Pin `integrity.sha256` for compiled Connectors.
3. Version with semver; keep `sdk_version` at the major you tested ("1.0").
4. Ship the directory (manifest, code, vendored SDK file); users drop it into `~/.config/asgend/connectors/` and approve it.
5. Go through [agents/checklist.md](agents/checklist.md).

- **Sandbox.** With `sandbox.read` a Connector sees checkpoints, actions and pending changes of task workspaces; with `sandbox.control` it can take checkpoints, roll back, revert single actions, run commands in a task sandbox and apply or reject reviewed changes. Every such call is an audited action that can itself be rolled back.
