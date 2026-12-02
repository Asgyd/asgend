---
title: Connector SDK: see your Connector's tab and fix the layout
description: Writing an ASGEND Connector when the task asks to check how the tab looks, make the panel look right, verify the UI of a Connector.
---
<!-- Generated from docs/connector-sdk/agents/recipes/visual_check.md by scripts/gen_connector_docs.py. -->
# Recipe: see your Connector's tab and fix the layout

Use when the task says: check how the tab looks, make the panel look right, verify the UI of a Connector.

You need the MCP server `asgend-mcp-ui` (functions `ui_render_headless`, `ui_capture`, `ui_snapshot_tree`, `ui_capture_diff`). It renders your tabs offscreen exactly as the clients lay them out, returns a PNG and a semantic tree, and lists layout problems.

## The loop

1. `asgend-connector check <dir> --json` → fix every error.
2. Call `ui_render_headless` with `{"connector_dir": "<dir>"}` (add `"open_file": "<path>"` when your tab shows a file).
   You get, per tab: an image, `tree.nodes` (role, text, x, y, w, h — in cells and `px`), `tree.issues`, and a `snapshot_id`.
3. Read `tree.issues` first; it is cheaper than the image:
   - `heading_order` — a heading level is skipped (h1 → h3): use the next level;
   - `image_without_alt` — add `alt` to `<img>`;
   - `link_without_text`, `input_without_label` — give them text / `aria-label`;
   - `clipped` — content does not fit the viewport: shorten it or let it scroll;
   - `removed_elements` — `<script>`, `<style>`, frames are dropped: do not rely on them.
4. Look at the image for what the tree cannot say (alignment, wrapping, empty space).
5. Fix the code, run `check` again, render again (step 2).
6. Call `ui_capture_diff` with `{"before": "<old snapshot_id>", "after": "<new snapshot_id>"}`: `changed_rows` lists every row whose cells changed, with `"change": "text"` or `"style"` and both texts. Stop when the issues are gone and the diff shows only what you meant to change.

Cheaper variant for a running host: `ui_snapshot_tree {"surface_id": "panel:<connector>/<panel>"}` returns the tree and the text without an image.

## Example: a tab with two layout problems, fixed

Before (problems: `h1` followed by `h3`, image without `alt`):

```html
<h1>Weather</h1><h3>Today</h3><img src="sun.png"><p>Sunny, 21°</p>
```

After (what this Connector does):

```json title=connector.json
{
  "id": "example.weather-tab",
  "name": "Weather tab",
  "description": "A tab with today's weather; layout checked with asgend-mcp-ui.",
  "version": "1.0.0",
  "sdk_version": "1.0",
  "transport": {"type": "process", "command": "python3", "args": ["main.py"]},
  "permissions": ["ui.panel", "ui.surface"]
}
```

```python title=main.py
from asgend_connector import Connector

conn = Connector("example.weather-tab")
HTML = "<h1>Weather</h1><h2>Today</h2><img src='sun.png' alt='Sun'><p>Sunny, 21°</p>"


@conn.on("ui.surface.describe")
def describe(params):
    # The same content the tab shows, for offscreen rendering.
    return {"kind": "html", "title": "Weather", "html": HTML}


conn.start()
conn.call("ui.panel.register", {"panel_id": "today", "title": "Weather", "kind": "html", "html": HTML})
conn.wait()
```

Expected `test` output includes `PASS ui.surface.describe today` and `PASS ui.surface.capture today: not provided (optional)`.

`ui_render_headless` on it returns `"issues": []`; the diff against the first version shows rows 5–6 changed: row 5 with `"change": "style"` ("Today" is now an h2 heading — same text, another style) and row 6 with `"change": "text"` (`[image: ?]` became `[image: Sun]`).

Notes:
- The renderer is deterministic: the same content gives the same pixels, so an identical diff (`"identical": true`) means nothing changed.
- Secrets (`data-secret` elements, password inputs, values like `api_key=…`) are masked in images, trees and text.
- `ui.surface.describe` matters for `url` tabs (the host cannot load your page offscreen) and for state that the tab gets later. `ui.surface.capture` lets you return your own PNG instead (for example a headless-browser screenshot); mark secret areas with `"masked": true` nodes in its `tree` and the host blacks them out.

Typical errors:
- `Connector … is not allowed: start asgend-mcp-ui with --allow …` → the user must allow your Connector id (deny by default).
- `the surface is N pixels, above the limit` → pass a smaller `viewport` or a `region`.
- `format "webp" is not available` → only PNG; use `scale` to make it smaller.

Full SDK documentation for agents: docs/connector-sdk/agents/AGENTS.md (MCP resource asgend://docs/connector-sdk/agents/AGENTS.md).
