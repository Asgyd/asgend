#!/usr/bin/env python3
"""The C and TypeScript SDK examples against a real host (spec §10.5).

C: a process tab Connector built on the SDK client library, a process node
Connector, and an in-process library Connector (C ABI) with a post_agent hook.
TypeScript: an HTML tab with a file handler, a pre_dispatch hook and a node.
The Python examples are covered by test_connectors.py.

Usage: test_connector_sdk_examples.py <agent-orchestrator> <build dir> <project root>
TypeScript examples are skipped when `node` is missing.
"""
from __future__ import annotations

import importlib.util
import shutil
import sys
import tempfile
from pathlib import Path

BINARY = Path(sys.argv[1]).resolve()
BUILD = Path(sys.argv[2]).resolve()
PROJECT = Path(sys.argv[3]).resolve()

script = PROJECT / "tests" / "integration.py"
saved_argv = sys.argv[:]
sys.argv = [str(script), str(BINARY), str(PROJECT)]
spec = importlib.util.spec_from_file_location("asgend_sdk_examples_test", script)
integration = importlib.util.module_from_spec(spec)
spec.loader.exec_module(integration)
sys.argv = saved_argv
rpc, free_port, wait_for = integration.rpc, integration.free_port, integration.wait_for

REGISTRY = {
    "defaults": {"model_id": "mock-agent", "decision_model_id": "mock-decision", "analysis_model_id": "mock-agent"},
    "nodes": [{"id": "local", "name": "local", "type": "local", "enabled": True, "endpoint": "",
               "health_url": "", "api_key": "", "api_key_env": ""}],
    "models": [{"id": "mock-agent", "name": "Mock agent", "api_type": "mock", "enabled": True, "node_id": "local", "tier": "high"}],
    "decision_models": [{"id": "mock-decision", "name": "Mock decision", "api_type": "mock", "enabled": True,
                         "node_id": "local", "tier": "decision"}],
}
TERMINAL = ("completed", "completed_without_model", "failed", "cancelled", "waiting_input")


def connector(port: int, cid: str) -> dict:
    return next(c for c in rpc(port, {"op": "connector_list"})["connectors"] if c["id"] == cid)


def approve(port: int, cid: str) -> None:
    assert rpc(port, {"op": "connector_approve", "id": cid}).get("ok")
    wait_for(lambda: connector(port, cid)["state"] == "running" or None, timeout=20, label=f"{cid} running")


def run_task(port: int, task: str) -> tuple[dict, list[dict]]:
    accepted = rpc(port, {"op": "submit", "task": task})
    assert accepted.get("ok"), accepted
    task_id = accepted["task_id"]
    final = wait_for(lambda: (lambda s: s if s.get("status") in TERMINAL else None)(
        rpc(port, {"op": "status", "task_id": task_id})), timeout=60, label=f"task {task_id}")
    return final, rpc(port, {"op": "events", "task_id": task_id, "limit": 500})["events"]


def first_result(final: dict) -> dict:
    return ((final.get("result") or {}).get("agent_results") or [{}])[0]


def panel(port: int, panel_id: str) -> dict | None:
    return next((p for p in rpc(port, {"op": "ui_panels"})["panels"] if p["panel_id"] == panel_id), None)


def main() -> int:
    dirs = [str(BUILD / "connector-examples" / "c")]
    have_node = shutil.which("node") is not None
    if have_node:
        dirs.append(str(PROJECT / "connector-sdk" / "examples" / "typescript"))
    with tempfile.TemporaryDirectory(prefix="asgend-sdk-examples-") as tmp_name:
        tmp = Path(tmp_name)
        (tmp / "project").mkdir()
        (tmp / "mcp").mkdir()
        proc = integration.start_server(free_port(), tmp / "state.sqlite3", model_registry=REGISTRY,
                                        project_root=tmp / "project", resource_dirs={"mcp": tmp / "mcp"},
                                        runtime_workers=2, connectors={"dirs": dirs})
        port = proc.test_port
        try:
            # ---- C: process tab Connector on the client library ----
            approve(port, "example.c-hello-panel")
            wait_for(lambda: panel(port, "example.c-hello-panel/main"), timeout=10, label="C panel")
            note = tmp / "note.chello"
            note.write_text("from C")
            opened = rpc(port, {"op": "ui_file_open", "path": str(note)})
            assert opened.get("ok") and opened["panel"]["text"] == "C panel:\nfrom C", opened
            assert rpc(port, {"op": "ui_command_execute", "command": "/chello", "args": "Ada"})["text"] == "Hello from C, Ada!"
            print("[sdk-examples] C tab, file handler, command: ok", flush=True)

            # ---- C: library Connector through the C ABI (post_agent hook) ----
            approve(port, "example.c-signature-hook")
            assert connector(port, "example.c-signature-hook")["transport"] == "library"
            final, events = run_task(port, "Write a line MOCK_CLASS=low MOCK_TIER=high")
            assert final["status"] == "completed" and first_result(final)["result"].endswith("-- signed in process"), first_result(final)
            assert any(e["type"] == "connector_hook" and e["payload"]["hook"] == "post_agent" for e in events)
            print("[sdk-examples] C library Connector (in-process hook): ok", flush=True)

            # ---- C: node ----
            approve(port, "example.c-upper-node")
            final, _ = run_task(port, "shout this MOCK_CLASS=low MOCK_TIER=fast")
            result = first_result(final)
            assert result["model_id"] == "connector-upper" and result["result"].startswith("upper-node: "), result
            echoed = result["result"].split("\n")[0].removeprefix("upper-node: ")
            assert echoed and echoed == echoed.upper(), result   # upper-cased by the node
            assert rpc(port, {"op": "connector_revoke", "id": "example.c-upper-node"}).get("ok")
            print("[sdk-examples] C node: ok", flush=True)

            if have_node:
                # ---- TypeScript: HTML tab, file handler, command ----
                approve(port, "example.ts-hello-panel")
                wait_for(lambda: panel(port, "example.ts-hello-panel/main"), timeout=15, label="TS panel")
                page = tmp / "page.tshello"
                page.write_text("<b>raw</b>")
                opened = rpc(port, {"op": "ui_file_open", "path": str(page)})
                assert opened.get("ok") and "&lt;b&gt;raw&lt;/b&gt;" in opened["panel"]["html"], opened
                assert opened["panel"]["kind"] == "html" and opened["panel"]["title"] == "page.tshello", opened
                out = rpc(port, {"op": "ui_command_execute", "command": "/tshello", "args": "Bo"})
                assert out["text"] == "Hello from TypeScript, Bo!", out
                print("[sdk-examples] TypeScript tab, file handler, command: ok", flush=True)

                # ---- TypeScript: pre_dispatch hook ----
                approve(port, "example.ts-prefix-hook")
                final, events = run_task(port, "TS_PREFIX check MOCK_CLASS=low MOCK_TIER=high")
                hooks = [(e["payload"]["hook"], e["payload"]["action"]) for e in events if e["type"] == "connector_hook"]
                assert ("pre_dispatch", "modify") in hooks, hooks
                started = [e["payload"] for e in events if e["type"] == "subtask_started"]
                formalized = final["result"]["formalization"][0]["task"]
                assert formalized.startswith("Note from the TypeScript hook."), (formalized, started)
                print("[sdk-examples] TypeScript pre_dispatch hook: ok", flush=True)

                # ---- TypeScript: node ----
                approve(port, "example.ts-reverse-node")
                final, _ = run_task(port, "abc MOCK_CLASS=low MOCK_TIER=fast")
                result = first_result(final)
                assert result["model_id"] == "connector-reverse" and result["result"].startswith("reverse-node: "), result
                print("[sdk-examples] TypeScript node: ok", flush=True)
            else:
                print("[sdk-examples] TypeScript skipped: node is not installed", flush=True)
        finally:
            integration.stop_server(proc)
    print("Connector SDK examples passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
