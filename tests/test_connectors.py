#!/usr/bin/env python3
"""Connector runtime acceptance (spec §10, §20 phase 6).

External Connectors (the Python SDK examples) add a tab, a file.open handler,
orchestrator hooks and a node; the built-in CLI Connector can be disabled and
replaced by an external one. Also: approval and tokens, deny-by-default
permissions, capabilities for agents, sources and sinks, a hook timeout that
does not stop the task, crash restart, revocation and invalid manifests.

Usage: test_connectors.py <agent-orchestrator> <asgend-cli> <project root>
"""
from __future__ import annotations

import importlib.util
import json
import os
import signal
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

BINARY = Path(sys.argv[1]).resolve()
CLI = Path(sys.argv[2]).resolve()
PROJECT = Path(sys.argv[3]).resolve()

script = PROJECT / "tests" / "integration.py"
saved_argv = sys.argv[:]
sys.argv = [str(script), str(BINARY), str(PROJECT)]
spec = importlib.util.spec_from_file_location("asgend_connectors_test", script)
integration = importlib.util.module_from_spec(spec)
spec.loader.exec_module(integration)
sys.argv = saved_argv
rpc, free_port, wait_for = integration.rpc, integration.free_port, integration.wait_for

EXAMPLES = PROJECT / "connector-sdk" / "examples" / "python"
SDK = PROJECT / "connector-sdk" / "python"
REGISTRY = {
    "defaults": {"model_id": "mock-agent", "decision_model_id": "mock-decision", "analysis_model_id": "mock-agent"},
    "nodes": [{"id": "local", "name": "local", "type": "local", "enabled": True, "endpoint": "",
               "health_url": "", "api_key": "", "api_key_env": ""}],
    # tier "high": tasks marked MOCK_TIER=high use the mock agent, fast tasks the Connector's node.
    "models": [{"id": "mock-agent", "name": "Mock agent", "api_type": "mock", "enabled": True, "node_id": "local", "tier": "high"}],
    "decision_models": [{"id": "mock-decision", "name": "Mock decision", "api_type": "mock", "enabled": True,
                         "node_id": "local", "tier": "decision"}],
}
TERMINAL = ("completed", "completed_without_model", "failed", "cancelled", "waiting_input")

SLOW_HOOK = """
import sys, time
sys.path.insert(0, {sdk!r})
from asgend_connector import Connector
conn = Connector("test.slow-hook", socket_path={sock!r}, token={token!r})
@conn.hook("pre_dispatch", timeout_ms=150)
def slow(task_id, payload):
    time.sleep(1.0)
    return {{"action": "modify", "patch": {{"task": "never applied"}}}}
conn.start()
print("READY", flush=True)
conn.wait()
"""


def connector(port: int, cid: str) -> dict:
    return next(c for c in rpc(port, {"op": "connector_list"})["connectors"] if c["id"] == cid)


def approve(port: int, cid: str, running: bool = True) -> str:
    answer = rpc(port, {"op": "connector_approve", "id": cid})
    assert answer.get("ok") and len(answer["token"]) == 48, answer
    if running:
        wait_for(lambda: connector(port, cid)["state"] == "running" or None, timeout=20, label=f"{cid} running")
    return answer["token"]


def finish(port: int, task_id: str, timeout: float = 60) -> tuple[dict, list[dict]]:
    final = wait_for(lambda: (lambda s: s if s.get("status") in TERMINAL else None)(
        rpc(port, {"op": "status", "task_id": task_id})), timeout=timeout, label=f"task {task_id}")
    return final, rpc(port, {"op": "events", "task_id": task_id, "limit": 500})["events"]


def submit(port: int, task: str) -> str:
    accepted = rpc(port, {"op": "submit", "task": task})
    assert accepted.get("ok"), accepted
    return accepted["task_id"]


def agent_results(final: dict) -> list[dict]:
    return (final.get("result") or {}).get("agent_results") or []


def jsonrpc_session(sock_path: str):
    """A raw JSON-RPC connection: returns (call, close)."""
    sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    sock.connect(sock_path)
    reader = sock.makefile("rb")
    counter = iter(range(1, 10_000))

    def call(method: str, params: dict | None = None) -> dict:
        request_id = next(counter)
        sock.sendall((json.dumps({"jsonrpc": "2.0", "id": request_id, "method": method, "params": params or {}}) + "\n").encode())
        while True:
            message = json.loads(reader.readline())
            if message.get("id") == request_id:
                return message

    return call, sock.close


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="asgend-connectors-") as tmp_name:
        tmp = Path(tmp_name)
        (tmp / "project").mkdir()
        extra = tmp / "connectors"
        (extra / "slow").mkdir(parents=True)
        (extra / "slow" / "connector.json").write_text(json.dumps({
            "id": "test.slow-hook", "version": "1.0.0", "sdk_version": "1.0", "transport": {"type": "external"},
            "permissions": ["hooks.pre_dispatch"]}))
        (extra / "broken").mkdir()
        (extra / "broken" / "connector.toml").write_text(
            'id = "Broken"\nversion = "1"\nsdk_version = "2.0"\npermissions = ["root"]\n[transport]\ntype = "process"\n')
        mcp_dir = tmp / "mcp"
        mcp_dir.mkdir()
        proc = integration.start_server(
            free_port(), tmp / "state.sqlite3", model_registry=REGISTRY, project_root=tmp / "project",
            resource_dirs={"mcp": mcp_dir}, runtime_workers=2,
            connectors={"dirs": [str(EXAMPLES), str(extra)], "hook_timeout_ms": 2000})
        port = proc.test_port
        sock_path = str(tmp / "runtime.sock")
        slow = None
        try:
            # ---- discovery, validation, deny by default ----
            listed = {c["id"]: c for c in rpc(port, {"op": "connector_list"})["connectors"]}
            assert listed["builtin.cli"]["builtin"] and listed["builtin.cli"]["approved"], listed["builtin.cli"]
            for cid in ("example.hello-panel", "example.task-guard", "example.echo-node", "example.word-tools", "example.mini-cli"):
                assert listed[cid]["state"] == "pending_approval" and not listed[cid]["connected"], listed[cid]
            broken = next(c for c in listed.values() if c["state"] == "invalid")
            paths = {e["path"] for e in broken["errors"]}
            assert {"/id", "/version", "/sdk_version", "/transport", "/permissions/0"} <= paths, broken["errors"]
            assert any(e.get("hint") for e in broken["errors"]), broken["errors"]
            # Not approved: hello is refused even with a guessed token.
            call, close = jsonrpc_session(sock_path)
            refused = call("connector.hello", {"id": "example.mini-cli", "sdk_version": "1.0", "token": "0" * 48})
            assert refused["error"]["code"] == -32010, refused
            close()
            print("[connectors] discovery and approval gate: ok", flush=True)

            # ---- a tab, a file handler, a command, a status item ----
            approve(port, "example.hello-panel")
            panel = wait_for(lambda: rpc(port, {"op": "ui_panels"})["panels"] or None, timeout=10, label="panel")[0]
            assert panel["panel_id"] == "example.hello-panel/main" and panel["kind"] == "text", panel
            hello_file = tmp / "note.hello"
            hello_file.write_text("greetings from a file")
            opened = rpc(port, {"op": "ui_file_open", "path": str(hello_file)})
            assert opened.get("ok") and "greetings from a file" in opened["panel"]["text"], opened
            assert opened["panel"]["title"] == "note.hello", opened
            assert not rpc(port, {"op": "ui_file_open", "path": str(tmp / "x.unknown")}).get("ok")
            assert rpc(port, {"op": "ui_command_execute", "command": "/hello", "args": "Ada"})["text"] == "Hello, Ada!"
            assert rpc(port, {"op": "ui_status_items"})["items"][0]["text"] == "hello ready"
            system_events = rpc(port, {"op": "events", "task_id": "_connectors", "limit": 500})["events"]
            types = [e["type"] for e in system_events]
            assert "connector.panel_added" in types and "connector.panel_updated" in types and "connector.state" in types, types
            print("[connectors] tab + file.open handler + command + status: ok", flush=True)

            # ---- orchestrator hooks ----
            approve(port, "example.task-guard")
            final, events = finish(port, submit(port, "FORBIDDEN action MOCK_CLASS=low MOCK_TIER=high"))
            assert final["status"] == "failed" and "blocked by Connector example.task-guard" in final.get("error", ""), final
            assert any(e["type"] == "task_blocked" for e in events)
            assert not any(e["type"] == "task_retry_scheduled" for e in events), "a block must not be retried"
            final, events = finish(port, submit(port, "GUARD_TAG summarize MOCK_CLASS=low MOCK_TIER=high"))
            assert final["status"] == "completed", final
            assert any(e["type"] == "task_rewritten" and "[guarded]" in e["payload"]["task"] for e in events)
            assert agent_results(final)[0]["result"].endswith("-- checked by task guard"), agent_results(final)
            hooks = [(e["payload"]["hook"], e["payload"]["action"]) for e in events if e["type"] == "connector_hook"]
            assert ("pre_classify", "modify") in hooks and ("post_agent", "modify") in hooks, hooks
            final, events = finish(port, submit(port, "Plan the work MAKE_LOW MOCK_CLASS=medium MOCK_TIER=high"))
            classified = [e["payload"] for e in events if e["type"] == "task_classified"][0]
            assert final["status"] == "completed" and any(e["type"] == "loops_skipped" for e in events), [e["type"] for e in events]
            assert final["result"]["classification"]["overridden_by"] == "connector", final["result"]["classification"]
            assert classified["class"] == "low" and classified["overridden_by"] == "connector", classified
            print("[connectors] hooks (block, rewrite, override, sign): ok", flush=True)

            # Benchmark: hook round trips (host -> Python Connector -> host) on 10 tasks.
            durations, task_times = [], []
            for i in range(10):
                started = time.monotonic()
                final, events = finish(port, submit(port, f"benchmark {i} MOCK_CLASS=low MOCK_TIER=high"))
                task_times.append(time.monotonic() - started)
                durations += [e["payload"]["duration_ms"] for e in events if e["type"] == "connector_hook"]
            durations.sort()
            p50, p95 = durations[len(durations) // 2], durations[int(len(durations) * 0.95) - 1]
            print(f"[connectors] benchmark: {len(durations)} hook calls, p50 {p50} ms, p95 {p95} ms; "
                  f"task with 3 hooks {sorted(task_times)[5] * 1000:.0f} ms median", flush=True)
            assert p95 < 200, durations

            # ---- capability for agents, source and sink ----
            approve(port, "example.word-tools")
            args = '{"text":"one\\u0020two\\u0020three\\u0020four"}'   # MOCK_ARGS ends at whitespace
            final, events = finish(port, submit(port, "Use word-tools for this text. MOCK_CLASS=low MOCK_TIER=high "
                                                      f"MOCK_CALL:cap__example_word_tools__word_count MOCK_ARGS={args}"))
            calls = [json.loads(e["payload"]["output"]) for e in events if e["type"] == "function_call_completed"]
            assert final["status"] == "completed" and calls and calls[-1] == {"ok": True, "result": {"words": 4}}, (final, calls)
            profile = [e["payload"] for e in events if e["type"] == "profile_selected"][0]
            assert "cap__example_word_tools__word_count" in profile["capabilities"], profile
            out = rpc(port, {"op": "ui_command_execute", "command": "/count", "args": "alpha beta"})
            counted_id = out["text"].split()[-1]
            final, _ = finish(port, counted_id)
            assert final["status"] in ("completed", "completed_without_model"), final
            wait_for(lambda: any(counted_id in (p.get("text") or "") and "example.word-tools/inbox" in p["text"]
                                 for p in rpc(port, {"op": "ui_panels"})["panels"]) or None, timeout=15, label="sink delivery")
            print("[connectors] capability for an agent, source and sink: ok", flush=True)

            # ---- a node with a Connector model ----
            approve(port, "example.echo-node")
            models = rpc(port, {"op": "models"})
            echo = next(m for m in models["model_status"]["models"] if m["id"] == "connector-echo")
            assert echo["api_type"] == "connector" and echo["node_id"] == "connector:example.echo-node/echo", echo
            final, events = finish(port, submit(port, "Echo this line please MOCK_CLASS=low MOCK_TIER=fast"))
            result = agent_results(final)[0]
            assert result["model_id"] == "connector-echo", result
            assert result["result"].startswith("echo-node[connector-echo]:"), result
            print("[connectors] node.provide with protocol connector: ok", flush=True)

            # ---- hook timeout never stops a task ----
            token = approve(port, "test.slow-hook", running=False)
            slow = subprocess.Popen([sys.executable, "-c", SLOW_HOOK.format(sdk=str(SDK), sock=sock_path, token=token)],
                                    stdout=subprocess.PIPE, text=True)
            assert slow.stdout.readline().strip() == "READY"
            started = time.monotonic()
            final, events = finish(port, submit(port, "Slow hook check MOCK_CLASS=low MOCK_TIER=high"))
            failed = [e["payload"] for e in events if e["type"] == "connector_hook_failed"]
            assert final["status"] == "completed" and failed and "150 ms" in failed[0]["error"], (final, failed)
            assert "never applied" not in json.dumps(final["result"]), "a timed-out hook must not change the task"
            print(f"[connectors] hook timeout skipped ({time.monotonic() - started:.1f} s): ok", flush=True)

            # ---- permissions: deny by default ----
            token = approve(port, "example.mini-cli", running=False)
            call, close = jsonrpc_session(sock_path)
            assert "result" in call("connector.hello", {"id": "example.mini-cli", "sdk_version": "1.0", "token": token})
            denied = call("ui.panel.register", {"panel_id": "x", "title": "x", "kind": "text", "text": "x"})
            assert denied["error"]["code"] == -32003 and "ui.panel" in denied["error"]["message"], denied
            denied = call("config.save", {})
            assert denied["error"]["code"] == -32003, denied
            denied = call("connector.approve", {"id": "example.mini-cli"})
            assert denied["error"]["code"] == -32003, denied
            invalid = call("task.submit", {"task": "x", "source": "nowhere"})
            assert invalid["error"]["code"] == -32004, invalid
            bad = call("hooks.register", {"hook": "pre_classify"})
            assert bad["error"]["code"] == -32003, bad
            schema_error = call("connector.log", {"level": "loud", "message": "x"})
            assert schema_error["error"]["code"] == -32602 and schema_error["error"]["data"]["errors"][0]["path"] == "/level", schema_error
            close()
            print("[connectors] permissions and schema errors: ok", flush=True)

            # ---- crash restart: the tab comes back ----
            pid = connector(port, "example.hello-panel")["pid"]
            os.kill(pid, signal.SIGKILL)
            wait_for(lambda: (lambda c: c["state"] == "running" and c.get("pid") != pid and c["restarts"] == 1 or None)(
                connector(port, "example.hello-panel")), timeout=20, label="restart after crash")
            wait_for(lambda: any(p["panel_id"] == "example.hello-panel/main" for p in rpc(port, {"op": "ui_panels"})["panels"]) or None,
                     timeout=10, label="panel registered again")
            print("[connectors] crash restart: ok", flush=True)

            # ---- revoke: models leave with their Connector ----
            assert rpc(port, {"op": "connector_revoke", "id": "example.echo-node"}).get("ok")
            assert connector(port, "example.echo-node")["state"] == "pending_approval"
            echo = next(m for m in rpc(port, {"op": "models"})["model_status"]["models"] if m["id"] == "connector-echo")
            assert not echo["enabled"], echo
            print("[connectors] revoke: ok", flush=True)

            # ---- dogfooding, part 1: the built-in CLI is a Connector ----
            cli = subprocess.run([str(CLI), "--port", str(port), "--no-tui"], input="4\nq\n", capture_output=True, text=True,
                                 timeout=20, env=dict(os.environ, ASGEND_TOKEN="integration-secret"))
            assert "disabled" not in cli.stdout + cli.stderr and cli.returncode == 0, (cli.stdout[-500:], cli.stderr[-500:])
            listing = subprocess.run([str(CLI), "--port", str(port), "connector", "list"], capture_output=True, text=True,
                                     timeout=20, env=dict(os.environ, ASGEND_TOKEN="integration-secret"))
            assert "example.hello-panel" in listing.stdout and "running" in listing.stdout, listing.stdout
            audit = (tmp / "asgend-home" / "connectors" / "audit.jsonl").read_text().splitlines()
            assert any('"connector":"builtin.cli"' in line for line in audit), audit[-5:]
            assert oct((tmp / "asgend-home" / "connectors" / "approvals.json").stat().st_mode & 0o777) == "0o600"
        finally:
            if slow:
                slow.terminate()
                slow.wait(timeout=10)
            integration.stop_server(proc)

        # ---- dogfooding, part 2: builtin.cli disabled, an external Connector takes its place ----
        proc = integration.start_server(
            free_port(), tmp / "state2.sqlite3", model_registry=REGISTRY, project_root=tmp / "project",
            resource_dirs={"mcp": mcp_dir}, runtime_workers=2,
            connectors={"dirs": [str(EXAMPLES)], "disabled": ["builtin.cli"]})
        port = proc.test_port
        try:
            assert connector(port, "builtin.cli")["state"] == "disabled"
            cli = subprocess.run([str(CLI), "--port", str(port), "--no-tui"], input="4\nq\n", capture_output=True, text=True,
                                 timeout=20, env=dict(os.environ, ASGEND_TOKEN="integration-secret"))
            assert "builtin.cli is disabled" in cli.stdout + cli.stderr, (cli.stdout[-800:], cli.stderr[-800:])
            token = approve(port, "example.mini-cli", running=False)
            replacement = subprocess.run([sys.executable, str(EXAMPLES / "mini_cli" / "main.py"), "hello MOCK_CLASS=low MOCK_TIER=high"],
                                         capture_output=True, text=True, timeout=60,
                                         env=dict(os.environ, ASGEND_SOCKET=str(tmp / "runtime.sock"), ASGEND_CONNECTOR_TOKEN=token))
            summary = [line for line in replacement.stdout.splitlines() if line.startswith(("STATUS", "RESULT", "[task_"))]
            assert "STATUS completed" in summary and any(line.startswith("[task_completed]") for line in summary), (
                summary, replacement.stderr[-800:])
            print("[connectors] built-in CLI disabled and replaced by an external Connector: ok", flush=True)
        finally:
            integration.stop_server(proc)
    print("Connector runtime acceptance passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
