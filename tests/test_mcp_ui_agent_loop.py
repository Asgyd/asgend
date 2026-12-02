#!/usr/bin/env python3
"""Acceptance of phase 6b: an agent writes a Connector from the documentation
and checks it with snapshots (spec §20, §10.7, §9.2).

The steps are the ones docs/connector-sdk/agents/recipes/visual_check.md
prescribes, and the code is taken from that recipe: the "Before" HTML is the
first draft, the recipe's main.py is the fix. A script stands in for the
model (no model runs in CI); it reacts only to what the tools return:

  asgend-connector new -> check -> test -> ui_render_headless (issues)
  -> fix -> check -> ui_render_headless (no issues) -> ui_capture_diff

Usage: test_mcp_ui_agent_loop.py <build dir> <project root>
"""
from __future__ import annotations

import json
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

BUILD = Path(sys.argv[1]).resolve()
PROJECT = Path(sys.argv[2]).resolve()
RECIPE = PROJECT / "docs" / "connector-sdk" / "agents" / "recipes" / "visual_check.md"
TOOL, UI = BUILD / "asgend-connector", BUILD / "asgend-mcp-ui"

ISSUE_FIXES = {   # what the recipe's issue list tells the agent to do
    "heading_order": lambda html: re.sub(r"<h3>(.*?)</h3>", r"<h2>\1</h2>", html),
    "image_without_alt": lambda html: re.sub(r"<img src='([^']*)'>", r"<img src='\1' alt='Sun'>", html),
}


def tool(*args: str) -> dict:
    proc = subprocess.run([str(TOOL), *args, "--json"], capture_output=True, text=True, timeout=120)
    return json.loads(proc.stdout)


class Ui:
    def __init__(self, audit: Path):
        self.proc = subprocess.Popen([str(UI), "stdio", "--allow", "example.weather-tab", "--audit", str(audit),
                                      "--connector-tool", str(TOOL)], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     stderr=subprocess.DEVNULL, text=True, env=dict(os.environ))
        self.n = 0

    def call(self, name: str, arguments: dict) -> dict:
        self.n += 1
        meta = {"io.modelcontextprotocol/protocolVersion": "2026-07-28", "io.modelcontextprotocol/clientCapabilities": {}}
        self.proc.stdin.write(json.dumps({"jsonrpc": "2.0", "id": self.n, "method": "tools/call",
                                          "params": {"name": name, "arguments": arguments, "_meta": meta}}) + "\n")
        self.proc.stdin.flush()
        result = json.loads(self.proc.stdout.readline())["result"]
        assert not result["isError"], result["structuredContent"]
        return result


def main() -> int:
    recipe = RECIPE.read_text(encoding="utf-8")
    before_html = re.search(r"```html\n(.*?)\n```", recipe, re.S).group(1).replace('"', "'")
    fixed_main = re.search(r"```python title=main.py\n(.*?)```", recipe, re.S).group(1)
    manifest = json.loads(re.search(r"```json title=connector.json\n(.*?)```", recipe, re.S).group(1))
    with tempfile.TemporaryDirectory(prefix="asgend-agent-loop-") as tmp_name:
        tmp = Path(tmp_name)
        work = tmp / "weather"
        # 1. create from the template, as AGENTS.md says
        created = subprocess.run([str(TOOL), "new", str(work), "--id", manifest["id"], "--lang", "python", "--kind", "panel"],
                                 capture_output=True, text=True)
        assert created.returncode == 0, created.stderr
        (work / "connector.json").write_text(json.dumps(manifest, indent=2))
        draft = re.sub(r'HTML = ".*?"\n', f'HTML = "{before_html}"\n', fixed_main)
        assert before_html in draft
        (work / "main.py").write_text(draft)
        # 2-3. check and test
        report = tool("check", str(work))
        assert report["ok"] and not report["warnings"], report
        report = tool("test", str(work))
        assert report["ok"], report
        ui = Ui(tmp / "audit.jsonl")
        try:
            # 4. see it
            first = ui.call("ui_render_headless", {"connector_dir": str(work), "viewport": {"width": 540}})
            panel = first["structuredContent"]["panels"][0]
            issues = {issue["kind"] for issue in panel["tree"]["issues"]}
            assert issues == {"heading_order", "image_without_alt"}, panel["tree"]["issues"]
            assert any(c["type"] == "image" for c in first["content"])
            print(f"[agent-loop] first render: issues {sorted(issues)}", flush=True)
            # 5. fix what the issues say, check again
            html = before_html
            for kind in sorted(issues):
                html = ISSUE_FIXES[kind](html)
            fixed = re.sub(r'HTML = ".*?"\n', f'HTML = "{html}"\n', fixed_main)
            assert fixed == fixed_main, "the issue-driven fix must reach the recipe's final code"
            (work / "main.py").write_text(fixed)
            assert tool("check", str(work))["ok"] and tool("test", str(work))["ok"]
            second = ui.call("ui_render_headless", {"connector_dir": str(work), "viewport": {"width": 540}})
            panel2 = second["structuredContent"]["panels"][0]
            assert panel2["tree"]["issues"] == [], panel2["tree"]["issues"]
            # 6. compare
            diff = ui.call("ui_capture_diff", {"before": panel["snapshot_id"], "after": panel2["snapshot_id"]})["structuredContent"]
            rows = [row["row"] for row in diff["changed_rows"]]
            assert not diff["identical"] and diff["changed_cells"] > 0, diff
            print(f"[agent-loop] after the fix: no issues; changed rows {rows}", flush=True)
            documented = re.search(r"diff against the first version shows rows (\d+)–(\d+) changed", recipe)
            assert documented and rows == list(range(int(documented.group(1)), int(documented.group(2)) + 1)), (rows, documented)
        finally:
            ui.proc.stdin.close()
            ui.proc.wait(timeout=10)
    print("agent loop passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
