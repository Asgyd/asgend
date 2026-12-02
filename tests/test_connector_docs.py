#!/usr/bin/env python3
"""Connector SDK documentation stays true (spec §10.6, §10.7).

* the generated reference, errors, llms files, schemas and skills match the
  schemas (scripts/gen_connector_docs.py --check);
* every recipe's connector.json + main.py passes `asgend-connector check` and `test`;
* AGENTS.md has at most 200 lines, each recipe at most 500;
* every link in llms.txt resolves; every hand-written page is linked from the index;
* the runtime's permission list (src/connector.c) equals the schema's.

Usage: test_connector_docs.py <build dir> <project root>
"""
from __future__ import annotations

import json
import re
import subprocess
import sys
import tempfile
from pathlib import Path

BUILD = Path(sys.argv[1]).resolve()
PROJECT = Path(sys.argv[2]).resolve()
DOCS = PROJECT / "docs" / "connector-sdk"
AGENTS = DOCS / "agents"
TOOL = BUILD / "asgend-connector"


def blocks(markdown: str) -> dict[str, str]:
    """Fenced blocks with a title=<file> info string."""
    found = {}
    for match in re.finditer(r"```\w+ title=(\S+)\n(.*?)```", markdown, re.S):
        found[match.group(1)] = match.group(2)
    return found


def main() -> int:
    generated = subprocess.run([sys.executable, str(PROJECT / "scripts" / "gen_connector_docs.py"), "--check"],
                               capture_output=True, text=True)
    assert generated.returncode == 0, generated.stdout + generated.stderr
    print("[connector-docs] generated reference is up to date: ok", flush=True)

    agents_lines = len((AGENTS / "AGENTS.md").read_text(encoding="utf-8").splitlines())
    assert agents_lines <= 200, agents_lines
    recipes = sorted((AGENTS / "recipes").glob("*.md"))
    expected = {"panel_tab", "file_open_handler", "orchestrator_hook", "node_provider", "task_source", "output_sink",
                "agent_capability", "knowledge_provider", "selection_and_capture", "wrap_mcp", "visual_check"}
    assert {r.stem for r in recipes} == expected, sorted(r.stem for r in recipes)
    sdk = (PROJECT / "connector-sdk" / "python" / "asgend_connector.py").read_text(encoding="utf-8")
    with tempfile.TemporaryDirectory(prefix="asgend-recipes-") as tmp_name:
        for recipe in recipes:
            text = recipe.read_text(encoding="utf-8")
            assert len(text.splitlines()) <= 500, recipe.name
            files = blocks(text)
            assert {"connector.json", "main.py"} <= set(files), (recipe.name, list(files))
            target = Path(tmp_name) / recipe.stem
            target.mkdir()
            for name, content in files.items():
                (target / name).write_text(content, encoding="utf-8")
            (target / "asgend_connector.py").write_text(sdk, encoding="utf-8")
            manifest = json.loads(files["connector.json"])
            for command in ("check", "test"):
                proc = subprocess.run([str(TOOL), command, str(target), "--json"], capture_output=True, text=True, timeout=120)
                report = json.loads(proc.stdout)
                failed = [c for c in report.get("checks", []) if not c["ok"]]
                assert proc.returncode == 0 and report["ok"] and not failed, (recipe.name, command, report["errors"], failed)
                assert not report["warnings"], (recipe.name, command, report["warnings"])
            assert report["connector"] == manifest["id"]
    print(f"[connector-docs] {len(recipes)} recipes pass check and test: ok", flush=True)

    index = (AGENTS / "llms.txt").read_text(encoding="utf-8")
    links = re.findall(r"\]\(([^)]+)\)", index)
    for link in links:
        assert (AGENTS / link).resolve().exists(), link
    for page in ("concepts.md", "lifecycle.md", "security.md"):
        assert f"../{page}" in links, page
    readme = (DOCS / "README.md").read_text(encoding="utf-8")
    for page in ["concepts.md", "quickstart.md", "lifecycle.md", "security.md", "examples.md", "versioning.md",
                 "reference/protocol.md", "reference/manifest.md", "agents/AGENTS.md"]:
        assert f"]({page})" in readme, page
    for guide in (DOCS / "guides").glob("*.md"):
        assert len(guide.read_text(encoding="utf-8")) > 500, guide
    full = (AGENTS / "llms-full.txt").read_text(encoding="utf-8")
    for recipe in recipes:
        assert f"recipes/{recipe.name}" in full, recipe.name
    print(f"[connector-docs] llms.txt ({len(links)} links), llms-full.txt, guides: ok", flush=True)

    protocol = json.loads((PROJECT / "connector-sdk" / "schemas" / "protocol.json").read_text(encoding="utf-8"))
    source = (PROJECT / "src" / "connector.c").read_text(encoding="utf-8")
    block = source[source.index("static const char *const PERMISSIONS[] = {"):]
    block = block[:block.index("};")]
    runtime_permissions = re.findall(r'"([a-z_.]+)"', block)
    assert runtime_permissions == protocol["$defs"]["permission"]["enum"], (runtime_permissions, protocol["$defs"]["permission"]["enum"])
    assert set(protocol["permissions"]) == set(runtime_permissions), set(protocol["permissions"]) ^ set(runtime_permissions)
    assert list(protocol["hooks"]) == protocol["$defs"]["hook_name"]["enum"]
    print("[connector-docs] runtime permissions match the schema: ok", flush=True)
    print("Connector SDK documentation passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
