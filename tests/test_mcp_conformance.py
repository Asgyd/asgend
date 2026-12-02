#!/usr/bin/env python3
"""MCP conformance (spec §9): the ASGEND client against the reference server
of the official MCP Python SDK, protocol 2026-07-28, stdio and Streamable HTTP.

Checks discovery, function calls, the multi round-trip for elicitation,
sampling and roots, progress notifications, cancellation, tools/list_changed
with a live catalog refresh, resources/updated, resources and prompts.

The reference server needs the `mcp` package (PyPI). The interpreter is taken
from $ASGEND_MCP_PYTHON or the current one; without the SDK the test is
skipped with exit code 77.
"""
from __future__ import annotations

import importlib.util
import json
import os
import subprocess
import sys
import tempfile
import time
from pathlib import Path

BINARY = Path(sys.argv[1]).resolve()
PROJECT = Path(sys.argv[2]).resolve()
SKIP = 77


def sdk_python() -> str | None:
    for candidate in (os.environ.get("ASGEND_MCP_PYTHON"), sys.executable):
        if candidate and subprocess.run([candidate, "-c", "import mcp, mcp_types"], capture_output=True).returncode == 0:
            return candidate
    return None


PYTHON = sdk_python()
if not PYTHON:
    print("SKIP: the reference MCP SDK (pip install mcp) is not available; set ASGEND_MCP_PYTHON")
    raise SystemExit(SKIP)

script = PROJECT / "tests" / "integration.py"
saved_argv = sys.argv[:]
sys.argv = [str(script), str(BINARY), str(PROJECT)]
spec = importlib.util.spec_from_file_location("asgend_mcp_conformance", script)
integration = importlib.util.module_from_spec(spec)
spec.loader.exec_module(integration)
sys.argv = saved_argv
rpc, free_port, wait_for = integration.rpc, integration.free_port, integration.wait_for

REGISTRY = {
    "defaults": {"model_id": "mock-agent", "decision_model_id": "mock-decision", "analysis_model_id": "mock-agent"},
    "nodes": [{"id": "local", "name": "local", "type": "local", "enabled": True, "endpoint": "",
               "health_url": "", "api_key": "", "api_key_env": ""}],
    "models": [{"id": "mock-agent", "name": "Mock agent", "api_type": "mock", "enabled": True, "node_id": "local", "tier": "fast"}],
    "decision_models": [{"id": "mock-decision", "name": "Mock decision", "api_type": "mock", "enabled": True,
                         "node_id": "local", "tier": "decision"}],
}
TERMINAL = ("completed", "completed_without_model", "failed", "cancelled", "waiting_input")


def submit(port: int, call: str, args: dict | None = None) -> str:
    task = f"Use the ref server. MOCK_CLASS=low MOCK_CALL:mcp__ref__{call}"
    if args is not None:
        task += " MOCK_ARGS=" + json.dumps(args, separators=(",", ":"))
    accepted = rpc(port, {"op": "submit", "task": task})
    assert accepted.get("ok"), accepted
    return accepted["task_id"]


def finish(port: int, task_id: str, timeout: float = 30) -> tuple[dict, list[dict]]:
    final = wait_for(lambda: (lambda s: s if s.get("status") in TERMINAL else None)(
        rpc(port, {"op": "status", "task_id": task_id})), timeout=timeout, label=f"task {task_id}")
    return final, rpc(port, {"op": "events", "task_id": task_id, "limit": 500})["events"]


def call_output(events: list[dict]) -> dict:
    rows = [e["payload"] for e in events if e["type"] == "function_call_completed"]
    assert rows, [e["type"] for e in events]
    return json.loads(rows[-1]["output"])


def text_of(output: dict) -> str:
    assert output.get("ok") is True, output
    result = output["result"]
    assert result.get("resultType", "complete") == "complete", result
    return "".join(block.get("text", "") for block in result.get("content", []))


def run_suite(port: int, markers: Path, transport: str) -> None:
    status = rpc(port, {"op": "mcp_status"})["servers"][0]
    assert status["health"] == "alive" and status["protocol_version"] == "2026-07-28" and status["stateless"], status
    if transport == "stdio":
        wait_for(lambda: rpc(port, {"op": "mcp_status"})["servers"][0]["listening"] or None, timeout=8,
                 label="subscriptions/listen acknowledged")

    # Plain call.
    final, events = finish(port, submit(port, "echo", {"text": "conformance"}))
    assert final["status"] == "completed" and text_of(call_output(events)) == "ref-echo:conformance", final

    # Roots: the task workspace is the only root.
    task_id = submit(port, "roots")
    final, events = finish(port, task_id)
    workspace = rpc(port, {"op": "status", "task_id": task_id})["workspace_path"]
    assert text_of(call_output(events)) == f"roots:file://{workspace}", (call_output(events), workspace)
    assert any(e["type"] == "mcp_input_required" for e in events)

    # Sampling: answered by an ASGEND model.
    final, events = finish(port, submit(port, "sample"))
    sampled = text_of(call_output(events))
    assert sampled.startswith("sampled:mock-agent:Mock agent result:"), sampled
    assert any(e["type"] == "mcp_sampling" for e in events)

    # Elicitation: a form for the user, answered over RPC; an answer outside the schema is refused.
    task_id = submit(port, "ask")
    pending = wait_for(lambda: rpc(port, {"op": "mcp_elicitations", "task_id": task_id})["elicitations"] or None,
                       timeout=15, label="elicitation form")
    form = pending[0]
    assert form["message"] == "Pick a color" and form["requestedSchema"]["required"] == ["color"], form
    bad = rpc(port, {"op": "mcp_elicitation_respond", "elicitation_id": form["elicitation_id"],
                     "action": "accept", "content": {"color": "green"}})
    assert bad.get("ok") is False and "color" in bad["error"], bad
    good = rpc(port, {"op": "mcp_elicitation_respond", "elicitation_id": form["elicitation_id"],
                      "action": "accept", "content": {"color": "blue"}})
    assert good.get("ok"), good
    final, events = finish(port, task_id)
    assert text_of(call_output(events)) == "elicited:accept:blue:ask-1", call_output(events)
    assert [e["payload"]["outcome"] for e in events if e["type"] == "mcp_elicitation_completed"] == ["accept"]

    # Progress notifications reach the task log.
    final, events = finish(port, submit(port, "progress"))
    progress = [e["payload"] for e in events if e["type"] == "mcp_progress"]
    assert text_of(call_output(events)) == "progress:done" and [p["progress"] for p in progress] == [1, 2], progress

    # Resources and prompts through the generic functions.
    final, events = finish(port, submit(port, "resource_read", {"uri": "file:///data/notes.txt"}))
    contents = call_output(events)["result"]["contents"]
    assert contents[0]["text"] == "reference notes", contents
    final, events = finish(port, submit(port, "prompt_get", {"name": "greet", "arguments": {"name": "Ada"}}))
    messages = call_output(events)["result"]["messages"]
    assert messages[0]["content"]["text"] == "Hello, Ada!", messages
    final, events = finish(port, submit(port, "resource_templates_list"))
    templates = call_output(events)["result"]["resourceTemplates"]
    assert templates[0]["uriTemplate"] == "file:///data/item/{item}", templates

    if transport == "stdio":
        # tools/list_changed: the catalog grows without a restart and the new function is callable.
        before = rpc(port, {"op": "mcp_status"})["servers"][0]["functions"]
        final, events = finish(port, submit(port, "grow"))
        assert text_of(call_output(events)) == "grown"
        wait_for(lambda: rpc(port, {"op": "mcp_status"})["servers"][0]["functions"] == before + 1 or None,
                 timeout=10, label="catalog refresh after tools/list_changed")
        state = rpc(port, {"op": "mcp_status"})["servers"][0]
        assert state["list_changes"] >= 1 and state["resource_updates"] >= 1, state
        final, events = finish(port, submit(port, "late", {"text": "x"}))
        assert text_of(call_output(events)) == "late:x", call_output(events)

    # Cancellation reaches the server as notifications/cancelled (stdio line or HTTP POST).
    task_id = submit(port, "slow")
    wait_for(lambda: any(e["type"] == "function_call_started"
                         for e in rpc(port, {"op": "events", "task_id": task_id, "limit": 500})["events"]) or None,
             timeout=15, label="slow call starts")
    time.sleep(0.5)
    cancel_reply = rpc(port, {"op": "cancel", "task_id": task_id})
    assert cancel_reply.get("ok"), (cancel_reply, [(e["type"], str(e.get("payload"))[:300]) for e in
                                    rpc(port, {"op": "events", "task_id": task_id, "limit": 500})["events"][-6:]])
    final, _ = finish(port, task_id)
    assert final["status"] == "cancelled", final
    wait_for(lambda: (markers / "cancelled").exists() or None, timeout=10, label="server saw notifications/cancelled")


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="asgend-mcp-conformance-") as tmp_name:
        tmp = Path(tmp_name)
        (tmp / "project").mkdir()
        resource_dirs = {"mcp": tmp / "mcp"}
        resource_dirs["mcp"].mkdir()
        (resource_dirs["mcp"] / "ref.md").write_text("---\ntitle: Reference server\nserver: ref\n---\nReference MCP server.\n")
        server_script = str(PROJECT / "tests" / "mcp_reference_server.py")

        markers = tmp / "markers-stdio"
        proc = integration.start_server(
            free_port(), tmp / "stdio.sqlite3", model_registry=REGISTRY, project_root=tmp / "project",
            resource_dirs=resource_dirs, sandbox_enabled=False, runtime_workers=2,
            mcp_servers=[{"name": "ref", "command": PYTHON, "args": [server_script, "stdio", "--marker-dir", str(markers)],
                          "timeout_seconds": 20, "elicitation_timeout_seconds": 30,
                          "subscribe_resources": ["file:///data/notes.txt"]}])
        try:
            run_suite(proc.test_port, markers, "stdio")
            print("[mcp-conformance] stdio: ok", flush=True)
        finally:
            integration.stop_server(proc)

        http_port = free_port()
        markers = tmp / "markers-http"
        reference = subprocess.Popen([PYTHON, server_script, "http", "--port", str(http_port), "--marker-dir", str(markers)],
                                     stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        try:
            wait_for(lambda: subprocess.run(["curl", "-s", "-o", "/dev/null", f"http://127.0.0.1:{http_port}/mcp"]).returncode == 0 or None,
                     timeout=15, label="reference HTTP server")
            proc = integration.start_server(
                free_port(), tmp / "http.sqlite3", model_registry=REGISTRY, project_root=tmp / "project",
                resource_dirs=resource_dirs, runtime_workers=2,
                mcp_servers=[{"name": "ref", "transport": "streamable_http", "url": f"http://127.0.0.1:{http_port}/mcp",
                              "allow_insecure_http": True, "timeout_seconds": 20, "elicitation_timeout_seconds": 30}])
            try:
                run_suite(proc.test_port, markers, "http")
                print("[mcp-conformance] streamable HTTP: ok", flush=True)
            finally:
                integration.stop_server(proc)
        finally:
            reference.terminate()
            reference.wait(timeout=10)
    print("MCP client conformance passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
