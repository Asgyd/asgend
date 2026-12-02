# Checklist before release

- [ ] `asgend-connector check <dir> --json` → `"ok": true`, no warnings you cannot explain.
- [ ] `asgend-connector test <dir> --json` → every check `"ok": true` (external transport: with `--command`).
- [ ] Permissions are minimal: every requested permission is used, `orchestrator.block` only if a hook really blocks.
- [ ] Hooks answer well within their timeout (the test prints the time of each hook); slow work happens outside hooks.
- [ ] Hook patches only touch fields the hook allows (see the hook's patch schema).
- [ ] Nothing but protocol lines on stdout; logs on stderr or `connector.log`.
- [ ] No secrets in the manifest, in logs or in panel content; API keys come from environment variables.
- [ ] Untrusted input (task text, files, agent output) is never executed or rendered as active HTML.
- [ ] `capability.provide`: precise `description`, `input_schema` with `required`, `agent_description` in the manifest.
- [ ] `node.provide`: model ids do not clash with common ids; `tier` fits the model.
- [ ] Compiled Connectors: `integrity.sha256` matches the built file.
- [ ] `version` bumped (semver); `sdk_version` is "1.0".
- [ ] Tabs look right: `ui_render_headless` of `asgend-mcp-ui` reports `"issues": []`, the image shows what you intended, and `ui_capture_diff` against the previous version changes only what you meant.
- [ ] `url` tabs answer `ui.surface.describe` (or `ui.surface.capture`) so they can be checked offscreen.
