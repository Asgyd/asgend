#!/usr/bin/env python3
"""asgend-connector: new, check --json and test (mock host conformance).

* every example Connector (Python, C, TypeScript) passes `asgend-connector test`;
* `new` produces a Connector for every language and kind that passes check and test;
* `check --json` reports broken manifests with JSON pointers and fix hints,
  missing and unused permissions, missing files and wrong integrity hashes;
* `test` catches protocol errors (a call outside the schema, a missing permission).

Usage: test_connector_tool.py <build dir> <project root>
"""
from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

BUILD = Path(sys.argv[1]).resolve()
PROJECT = Path(sys.argv[2]).resolve()
TOOL = BUILD / "asgend-connector"
HAVE_NODE = shutil.which("node") is not None
EXAMPLES = [PROJECT / "connector-sdk/examples/python" / n for n in ("hello_panel", "task_guard", "echo_node", "word_tools")] + \
           [BUILD / "connector-examples/c" / n for n in ("hello_panel", "upper_node", "signature_hook")] + \
           ([PROJECT / "connector-sdk/examples/typescript" / n for n in ("hello_panel", "prefix_hook", "reverse_node")] if HAVE_NODE else [])


def run(*args: str, cwd: Path | None = None) -> tuple[int, dict]:
    proc = subprocess.run([str(TOOL), *args, "--json"], capture_output=True, text=True, timeout=120, cwd=cwd)
    try:
        return proc.returncode, json.loads(proc.stdout)
    except json.JSONDecodeError as exc:
        raise AssertionError(f"{args}: not JSON: {proc.stdout[-1000:]} {proc.stderr[-1000:]}") from exc


def failed_checks(report: dict) -> list:
    return [c for c in report.get("checks", []) if not c["ok"]]


def main() -> int:
    # ---- the examples ----
    timings = []
    for example in EXAMPLES:
        started = time.monotonic()
        rc, report = run("test", str(example))
        timings.append(time.monotonic() - started)
        assert rc == 0 and report["ok"], (example, report["errors"], failed_checks(report))
        names = {c["check"] for c in report["checks"]}
        assert {"connector.ping", "connector.shutdown"} <= names, (example, names)
    rc, report = run("test", str(PROJECT / "connector-sdk/examples/python/mini_cli"),
                     "--command", f"{sys.executable} main.py hello")
    assert rc == 0 and report["ok"], (report["errors"], failed_checks(report))
    print(f"[connector-tool] {len(EXAMPLES) + 1} examples pass the mock host "
          f"(mean {sum(timings) / len(timings):.2f} s per Connector): ok", flush=True)

    with tempfile.TemporaryDirectory(prefix="asgend-connector-tool-") as tmp_name:
        tmp = Path(tmp_name)
        # ---- new: every language and kind ----
        languages = ["python", "c"] + (["typescript"] if HAVE_NODE else [])
        for lang in languages:
            for kind in ("panel", "hook", "node", "capability"):
                target = tmp / f"{lang}-{kind}"
                proc = subprocess.run([str(TOOL), "new", str(target), "--id", f"generated.{lang}-{kind}", "--lang", lang, "--kind", kind],
                                      capture_output=True, text=True, timeout=30)
                assert proc.returncode == 0, proc.stderr
                if lang == "c":
                    built = subprocess.run(["make", "-s", "-C", str(target)], capture_output=True, text=True, timeout=120)
                    assert built.returncode == 0, built.stderr
                rc, report = run("check", str(target))
                assert rc == 0 and report["ok"] and not report["warnings"], (lang, kind, report)
                rc, report = run("test", str(target))
                assert rc == 0 and report["ok"], (lang, kind, report["errors"], failed_checks(report))
        proc = subprocess.run([str(TOOL), "new", str(tmp / "bad"), "--id", "Bad"], capture_output=True, text=True)
        assert proc.returncode == 2 and "example.hello" in proc.stderr, proc.stderr
        print(f"[connector-tool] new: {len(languages) * 4} templates pass check and test: ok", flush=True)

        # ---- check --json: structured errors with hints ----
        broken = tmp / "broken"
        broken.mkdir()
        (broken / "connector.json").write_text(json.dumps({
            "id": "Broken", "version": "1", "sdk_version": "2", "transport": {"type": "process"},
            "permissions": ["ui.panel", "ui.panel"], "unknown": True}))
        rc, report = run("check", str(broken))
        assert rc == 1 and not report["ok"], report
        by_path = {e["path"]: e for e in report["errors"]}
        for path in ("/id", "/version", "/sdk_version", "/transport", "/permissions", "/unknown"):
            assert path in by_path, (path, report["errors"])
        assert all(by_path[p].get("hint") for p in ("/id", "/version", "/sdk_version")), report["errors"]

        drift = tmp / "drift"
        drift.mkdir()
        (drift / "connector.json").write_text(json.dumps({
            "id": "test.drift", "version": "1.0.0", "sdk_version": "1.0",
            "transport": {"type": "process", "command": "./missing"},
            "permissions": ["ui.panel", "node.provide", "capability.provide"],
            "integrity": {"sha256": "0" * 64}}))
        (drift / "main.py").write_text('conn.call("ui.panel.register", {})\nconn.call("ui.status.set", {})\n'
                                       '@conn.hook("pre_dispatch")\n')
        rc, report = run("check", str(drift))
        messages = " | ".join(e["message"] for e in report["errors"])
        assert "command is not found" in messages and "agent_description" in messages, messages
        assert '"ui.status"' in messages and '"hooks.pre_dispatch"' in messages, messages
        warnings = " | ".join(w["message"] for w in report["warnings"])
        assert '"node.provide"' in warnings and '"ui.panel"' not in warnings, warnings

        integrity = tmp / "integrity"
        shutil.copytree(BUILD / "connector-examples/c/upper_node", integrity)
        manifest = json.loads((integrity / "connector.json").read_text())
        manifest["integrity"] = {"sha256": "1" * 64}
        (integrity / "connector.json").write_text(json.dumps(manifest))
        rc, report = run("check", str(integrity))
        assert any(e["path"] == "/integrity/sha256" for e in report["errors"]), report
        print("[connector-tool] check --json: errors, hints, permission drift, integrity: ok", flush=True)

        # ---- test catches protocol errors ----
        sloppy = tmp / "sloppy"
        shutil.copytree(PROJECT / "connector-sdk/examples/python/hello_panel", sloppy)
        (sloppy / "asgend_connector.py").write_text((PROJECT / "connector-sdk/python/asgend_connector.py").read_text())
        main_py = (sloppy / "main.py").read_text()
        main_py = main_py.replace('sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "python"))', "")
        main_py = main_py.replace('"kind": "text"', '"kind": "video"')
        (sloppy / "main.py").write_text(main_py)
        rc, report = run("test", str(sloppy))
        assert rc == 1 and any("/kind" in e["message"] for e in report["errors"]), report["errors"]
        print("[connector-tool] test reports protocol errors: ok", flush=True)
    print("asgend-connector passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
