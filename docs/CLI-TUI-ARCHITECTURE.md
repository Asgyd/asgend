# ASGEND CLI/TUI architecture

This document describes the terminal client introduced in the CLI/TUI refresh.
The UI remains a native C implementation and does not add a runtime framework dependency.

## Layout

- **Project** (left): directory rooted at the process working directory. Directories are listed first; paths shown in the preview remain project-relative when navigating nested folders.
- **Chat** (center): user messages, assistant output, streaming activity, tool calls and orchestrator events use separate tile palettes. Streaming activity includes a small animated glyph; completed activities use a collapsed state marker.
- **Right tab panel**: pinned "Goals · MCP" tab (goals, To-do, MCP servers) and file tabs with code, diff and markdown viewers. Opening a file opens or focuses its tab; Esc closes it and returns to the plan.
- **Composer**: fixed-width centered rectangle below the panels. A question from the agent overlays the lower portion of chat and displays selectable answers.

The layout recalculates from the current terminal width and height. Below the minimum usable dimensions, the UI displays a resize prompt instead of attempting to draw the three-column layout outside the terminal.

## Rendering and concurrency

The view (`src/asgend_tui.c`) draws the `AsgendTui` model with libtui widgets (docs/LIBTUI.md). libtui owns the backend (GPU window, terminal with graphics, terminal), a render thread that diffs cell buffers and sends only changed spans, and an input thread that parses keys, SGR mouse, paste, focus and resize into an event queue. Model mutators lock the app, change state and invalidate; frames are coalesced up to the frame rate, so a fast token stream costs one copy per update on the producer side (p99 ≈ 40 µs).

`clients/asgend_cli.c` owns application operations and task watching. Watcher threads (task events, plan notifications) push into a bounded queue and call `asgend_tui_wake`; the main loop blocks in `asgend_tui_wait` until input or a wake-up, drains a limited batch, updates the model and dispatches keys. The event batch limit prevents a busy token stream from starving navigation.

The TUI library is deliberately unaware of JSON, RPC, model providers, or the filesystem. It receives typed UI state and data from the CLI, which keeps rendering testable independently. The previous ANSI renderer is kept in `legacy/src/asgend_tui_ansi.c`.

Renderer and mode come from `[ui] renderer`, `mode`, `gui_preferred`, `font`, `font_size` in `~/.config/asgend/config.toml`, `--gui` / `--renderer`, or `ASGEND_TUI_RENDERER` / `ASGEND_TUI_MODE`. `/debug` in the composer toggles orchestrator tiles.

## Input reference

- `↑` / `↓`: navigate the focused panel or select a choice in an active question.
- `Tab`: move focus between project, chat, and right panel.
- `Enter`: open a selected file, enter a selected directory, open a file event from chat, or expand/collapse the selected chat tile.
- `/` or `n`: compose a new task; `o`: open a task by ID.
- `t` / `g`: add To-do / Goal; `d`: change the selected plan item's state.
- `b` / `Backspace`: move to the parent directory while the project panel is focused.
- `e`: open the selected preview in the configured external editor (task workspace only).
- `Esc`: close a preview or dismiss the question overlay; `q`: leave the TUI.
- `1` / `2` / `3`: expand all tiles, collapse eligible activity tiles, or use dynamic tile display.
- `[` / `]`, `Ctrl+PgUp` / `Ctrl+PgDn`: switch right-panel tabs; `*`: pin a file tab; `x`: close it; `Ctrl+F`: search in the file viewer (Enter: next match).
- `/session [query]`: task picker with search; `/debug`: show or hide orchestrator tiles.
- Mouse click/drag: select visible rows; click a tab to switch, `×` or middle button to close. Wheel: scroll the focused view; horizontal wheel in preview enables no-wrap panning.

## Verification

The build registers `tui_library_smoke`, `tui_terminal_layout` (VT-emulated PTY screens), `tui_visual_contract`, `tui_view_bench`, `libtui_unit`, `libtui_bench_soft`, `cli_terminal_layout` and `cli_text_unit`; the §16.2 regressions (`ctest -L regression`, `tests/regressions/README.md`) add a TUI load test (key → screen latency during a stream) and line-mode rendering snapshots. The integration suite includes PTY coverage for multiple terminal sizes, partial-row redraw, directory navigation, mouse drag selection, file preview scrolling, resize restoration, and multi-client plan notifications.

## Implementation checklist

- [x] Responsive three-panel geometry and a minimum terminal-size guard.
- [x] Rectangular panels with per-panel and per-message palettes.
- [x] Dirty-row rendering, resize handling, and a main-thread animation tick.
- [x] Bounded asynchronous task-event queue and event batches to preserve input responsiveness.
- [x] Project file navigation, preview, horizontal no-wrap panning, and task-workspace edit integration.
- [x] Change preview with added/removed line palettes and context around the changed segment.
- [x] Distinct user/assistant/tool/orchestrator tiles and question overlay with arrow-key choice selection.
- [x] PTY regression coverage for layout, mouse selection, directory navigation, preview scrolling, resize, and multi-client plan refresh.


## Streamed model output

The core consumes OpenAI-compatible SSE `delta` fragments and persists each visible assistant text fragment as `assistant_delta`. Provider reasoning fields (`reasoning_content`, `reasoning`, `thinking`, or `analysis`) are published as `llm_thinking_delta` text fragments. Tool-call argument fragments use `tool_call_stream_delta.argument_delta`; the CLI/TUI groups them by model, stream ID, and call key. Line-mode CLI polls task events every 120 ms; the TUI watcher polls at approximately 110 ms and applies backpressure instead of dropping queued events. These are provider-emitted text fragments, not raw tokenizer token IDs; authoritative completion-token usage is shown only when the provider returns it.

**Sensitivity:** Thinking and partial tool-call argument text is included in persisted task-event payloads so polling clients can render it live. These payloads can contain private reasoning or sensitive tool parameters. Protect the task-event API with the normal auth token and protect the database/backups as sensitive application data.

### CLI stream lifecycles

Line-mode CLI keeps Thinking and tool-call state independently per `(model_name, stream_id)` and `call_key`, rather than using one global process indicator. Interleaved fragments remain labelled by their originating model. Each state is collapsed on its own `llm_status` completion/error event; task termination is a final cleanup fallback. The TUI uses a separate incremental tile for each model/stream/call.

### Line-mode text output

Model text in line mode (streamed deltas and the final answer block) goes through `clients/cli_text.c` (D-049): word wrap at the terminal width with the block indent repeated on every row, display widths from libtui's table (independent of the C locale), UTF-8 characters and escape sequences split between deltas reassembled, tabs expanded, and every control or escape sequence from the model dropped. The status spinner is drawn only when no stream row is open and is cut to the terminal width, so `\r` + erase-line can never wipe answer text. Covered by `cli_text_unit` (snapshots and properties over widths 1–64) and `regression_04_final_answer_render` (real CLI on a PTY in the C locale at 40 and 100 columns).

