#!/usr/bin/env python3
"""asgend-mcp conformance (spec §9): the official MCP Python SDK client
against the ASGEND MCP server, over stdio and Streamable HTTP, in the
2026-07-28 mode (server/discover) and the handshake mode (initialize).

Also checks the HTTP envelope rules with raw requests: header/body mismatch
(-32020), unsupported version (-32022 with the supported list), a missing
_meta envelope (-32602), foreign Origin (403), bearer protection (401).

Usage: test_asgend_mcp.py <agent-orchestrator> <asgend-mcp> <project root>.
Skipped (77) without the SDK; $ASGEND_MCP_PYTHON names an interpreter with it.
"""
from __future__ import annotations

import importlib.util
import json
import os
import subprocess
import sys
import tempfile
import textwrap
import urllib.error
import urllib.request
from pathlib import Path

BINARY = Path(sys.argv[1]).resolve()
SERVER = Path(sys.argv[2]).resolve()
PROJECT = Path(sys.argv[3]).resolve()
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
spec = importlib.util.spec_from_file_location("asgend_mcp_server_test", script)
integration = importlib.util.module_from_spec(spec)
spec.loader.exec_module(integration)
sys.argv = saved_argv
free_port, wait_for = integration.free_port, integration.wait_for

REGISTRY = {
    "defaults": {"model_id": "mock-agent", "decision_model_id": "mock-decision", "analysis_model_id": "mock-agent"},
    "nodes": [{"id": "local", "name": "local", "type": "local", "enabled": True, "endpoint": "",
               "health_url": "", "api_key": "", "api_key_env": ""}],
    "models": [{"id": "mock-agent", "name": "Mock agent", "api_type": "mock", "enabled": True, "node_id": "local", "tier": "fast"}],
    "decision_models": [{"id": "mock-decision", "name": "Mock decision", "api_type": "mock", "enabled": True,
                         "node_id": "local", "tier": "decision"}],
}

# The SDK client side, run by the SDK interpreter. Prints one JSON line.
CLIENT = textwrap.dedent('''
    import asyncio, json, sys
    from mcp import Client
    from mcp.client.stdio import StdioServerParameters

    target, mode = json.loads(sys.argv[1]), sys.argv[2]

    async def main():
        server = target if isinstance(target, str) else StdioServerParameters(
            command=target["command"], args=target["args"], env=target["env"])
        out = {}
        async with Client(server, mode=mode) as client:
            session = client.session
            out["version"] = session.protocol_version
            tools = await client.list_tools()
            out["functions"] = sorted(t.name for t in tools.tools)
            submitted = await client.call_tool("task_submit", {"task": "MOCK_CLASS=low write a greeting"})
            out["submit_error"] = submitted.is_error
            task_id = submitted.structured_content["task_id"]
            out["task_id"] = task_id
            for _ in range(150):
                status = await client.call_tool("task_status", {"task_id": task_id})
                if status.structured_content.get("status") in ("completed", "completed_without_model", "failed"):
                    break
                await asyncio.sleep(0.1)
            out["status"] = status.structured_content.get("status")
            events = await client.call_tool("task_events", {"task_id": task_id, "limit": 500})
            out["event_types"] = sorted({e["type"] for e in events.structured_content["events"]})
            bad = await client.call_tool("task_status", {"task_id": task_id, "extra": 1})
            out["bad_args"] = [bad.is_error, bad.structured_content.get("error")]
            dispatched = await client.call_tool("asgend_dispatch", {
                "subagent_id": "sdk-1", "task": "MOCK_CLASS=low summarize", "timeout_seconds": 30,
                "contract": {"inputs": [], "outputs": ["summary"], "acceptance": ["non-empty"], "constraints": []}})
            out["dispatch"] = {k: dispatched.structured_content.get(k) for k in ("status", "solved", "timed_out")}
            try:
                await client.call_tool("no_such_function", {})
                out["unknown_function"] = "accepted"
            except Exception as exc:
                out["unknown_function"] = type(exc).__name__
            resources = await client.list_resources()
            out["resources"] = sorted(str(r.uri) for r in resources.resources)
            templates = await client.list_resource_templates()
            out["templates"] = sorted(t.uri_template for t in templates.resource_templates)
            health = await client.read_resource("asgend://health")
            out["health"] = json.loads(health.contents[0].text)
            task = await client.read_resource(f"asgend://task/{task_id}")
            out["task_resource_status"] = json.loads(task.contents[0].text)["status"]
            if "asgend://docs/connector-sdk/agents/AGENTS.md" in out["resources"]:
                agents = await client.read_resource("asgend://docs/connector-sdk/agents/AGENTS.md")
                out["docs"] = agents.contents[0].text.splitlines()[0]
                try:
                    await client.read_resource("asgend://docs/connector-sdk/../../etc/passwd")
                    out["docs_escape"] = "accepted"
                except Exception as exc:
                    out["docs_escape"] = type(exc).__name__
            try:
                await client.read_resource("asgend://nowhere")
                out["missing_resource"] = "accepted"
            except Exception as exc:
                out["missing_resource"] = type(exc).__name__
        print(json.dumps(out))

    asyncio.run(main())
''')


def run_client(target, mode: str, env: dict) -> dict:
    proc = subprocess.run([PYTHON, "-c", CLIENT, json.dumps(target), mode], capture_output=True, text=True,
                          timeout=120, env=env)
    assert proc.returncode == 0, (mode, proc.stdout[-2000:], proc.stderr[-4000:])
    return json.loads(proc.stdout.strip().splitlines()[-1])


def check(result: dict, expected_version: str, label: str) -> None:
    assert result["version"] == expected_version, (label, result["version"])
    assert result["functions"] == sorted(["asgend_dispatch", "task_answer", "task_artifacts", "task_cancel",
                                          "task_events", "task_status", "task_submit"]), result["functions"]
    assert result["submit_error"] is False and result["status"] == "completed", (label, result)
    assert {"task_classified", "task_completed"} <= set(result["event_types"]), (label, result["event_types"])
    assert result["bad_args"][0] is True and "extra" in result["bad_args"][1], result["bad_args"]
    assert result["dispatch"] == {"status": "completed", "solved": True, "timed_out": False}, result["dispatch"]
    assert result["unknown_function"] != "accepted" and result["missing_resource"] != "accepted", result
    assert "asgend://health" in result["resources"] and "asgend://task/{task_id}/file/{path}" in result["templates"], result
    assert set(result["health"]) <= {"tasks_by_status", "workers", "draining", "active_connections", "protocol"}, result["health"]
    assert result["health"]["workers"] == 2 and "model_status" not in result["health"], result["health"]
    assert result["task_resource_status"] == "completed", result
    if label.startswith("stdio"):
        assert result.get("docs") == "# AGENTS.md — writing an ASGEND Connector", result.get("docs")
        assert result["docs_escape"] != "accepted", result
        assert "asgend://docs/connector-sdk/{path}" in result["templates"], result["templates"]
    print(f"[asgend-mcp] {label}: ok", flush=True)


def post(url: str, body: dict, headers: dict | None = None) -> tuple[int, dict | None]:
    data = json.dumps(body).encode()
    request = urllib.request.Request(url, data=data, method="POST",
                                     headers={"Content-Type": "application/json",
                                              "Accept": "application/json, text/event-stream", **(headers or {})})
    try:
        with urllib.request.urlopen(request, timeout=10) as response:
            text = response.read()
            return response.status, json.loads(text) if text else None
    except urllib.error.HTTPError as exc:
        text = exc.read()
        return exc.code, json.loads(text) if text else None


def envelope(version: str = "2026-07-28") -> dict:
    return {"io.modelcontextprotocol/protocolVersion": version, "io.modelcontextprotocol/clientCapabilities": {}}


def raw_http_checks(url: str) -> None:
    status, reply = post(url, {"jsonrpc": "2.0", "id": 1, "method": "tools/list", "params": {"_meta": envelope()}},
                         {"MCP-Protocol-Version": "2026-07-28", "Mcp-Method": "tools/list"})
    assert status == 200 and reply["result"]["resultType"] == "complete" and reply["result"]["cacheScope"] == "private", reply
    status, reply = post(url, {"jsonrpc": "2.0", "id": 2, "method": "tools/list", "params": {"_meta": envelope()}},
                         {"MCP-Protocol-Version": "2026-07-28", "Mcp-Method": "resources/list"})
    assert status == 400 and reply["error"]["code"] == -32020, reply
    status, reply = post(url, {"jsonrpc": "2.0", "id": 3, "method": "tools/list", "params": {"_meta": envelope("2099-01-01")}})
    assert status == 400 and reply["error"]["code"] == -32022 and "2026-07-28" in reply["error"]["data"]["supported"], reply
    status, reply = post(url, {"jsonrpc": "2.0", "id": 4, "method": "tools/list", "params": {}})
    assert status == 400 and reply["error"]["code"] == -32602, reply
    status, reply = post(url, {"jsonrpc": "2.0", "id": 5, "method": "nothing", "params": {"_meta": envelope()}})
    assert status == 404 and reply["error"]["code"] == -32601, reply
    status, _ = post(url, {"jsonrpc": "2.0", "method": "notifications/cancelled", "params": {"requestId": 1}})
    assert status == 202, status
    status, _ = post(url, {"jsonrpc": "2.0", "id": 6, "method": "tools/list", "params": {"_meta": envelope()}},
                     {"Origin": "http://evil.example"})
    assert status == 403, status
    print("[asgend-mcp] HTTP envelope rules: ok", flush=True)

    # Benchmark: catalog requests and a daemon round trip through the HTTP front door.
    import time
    for label, body in (("tools/list", {"jsonrpc": "2.0", "id": 9, "method": "tools/list", "params": {"_meta": envelope()}}),
                        ("resources/read health", {"jsonrpc": "2.0", "id": 10, "method": "resources/read",
                                                   "params": {"uri": "asgend://health", "_meta": envelope()}})):
        samples = []
        for _ in range(200):
            started = time.perf_counter()
            status, _ = post(url, body)
            samples.append((time.perf_counter() - started) * 1000)
            assert status == 200
        samples.sort()
        p50, p95 = samples[len(samples) // 2], samples[int(len(samples) * 0.95)]
        print(f"[asgend-mcp] benchmark {label}: p50 {p50:.2f} ms, p95 {p95:.2f} ms (200 requests)", flush=True)
        assert p95 < 250, (label, p95)


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="asgend-mcp-server-") as tmp_name:
        tmp = Path(tmp_name)
        (tmp / "project").mkdir()
        daemon = integration.start_server(free_port(), tmp / "state.sqlite3", model_registry=REGISTRY,
                                          project_root=tmp / "project", runtime_workers=2)
        http = None
        try:
            env = dict(os.environ, ASGEND_TOKEN="integration-secret")
            env.pop("ASGEND_SOCKET", None)
            socket_path = str(tmp / "runtime.sock")
            stdio = {"command": str(SERVER), "args": ["stdio", "--socket", socket_path, "--docs", str(PROJECT / "docs" / "connector-sdk")],
                     "env": {"ASGEND_TOKEN": "integration-secret"}}
            check(run_client(stdio, "auto", env), "2026-07-28", "stdio 2026-07-28")
            check(run_client(stdio, "legacy", env), "2025-11-25", "stdio initialize")

            port = free_port()
            http = subprocess.Popen([str(SERVER), "http", "--port", str(port), "--host", "127.0.0.1",
                                     "--port-daemon", str(daemon.test_port)], env=env,
                                    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            url = f"http://127.0.0.1:{port}/mcp"
            wait_for(lambda: post(url, {"jsonrpc": "2.0", "id": 0, "method": "server/discover",
                                        "params": {"_meta": envelope()}})[0] == 200 or None, timeout=10, label="asgend-mcp http")
            check(run_client(url, "auto", env), "2026-07-28", "HTTP 2026-07-28")
            check(run_client(url, "legacy", env), "2025-11-25", "HTTP initialize")
            raw_http_checks(url)
            http.terminate()
            http.wait(timeout=10)

            # Bearer protection of the HTTP endpoint.
            port = free_port()
            http = subprocess.Popen([str(SERVER), "http", "--port", str(port), "--http-token-env", "MCP_HTTP_TOKEN",
                                     "--socket", socket_path], env=dict(env, MCP_HTTP_TOKEN="front-door"),
                                    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            url = f"http://127.0.0.1:{port}/mcp"
            discover = {"jsonrpc": "2.0", "id": 1, "method": "server/discover", "params": {"_meta": envelope()}}
            wait_for(lambda: post(url, discover)[0] == 401 or None, timeout=10, label="protected asgend-mcp")
            status, reply = post(url, discover, {"Authorization": "Bearer front-door"})
            assert status == 200 and "2026-07-28" in reply["result"]["supportedVersions"], reply
            print("[asgend-mcp] HTTP bearer: ok", flush=True)

            # Interop: a second daemon uses asgend-mcp (over stdio) through its own MCP client.
            (tmp / "mcp").mkdir()
            (tmp / "peer").mkdir()
            (tmp / "mcp" / "asgend.md").write_text("---\ntitle: ASGEND\nserver: asgend\n---\nAnother ASGEND.\n")
            peer = integration.start_server(
                free_port(), tmp / "peer" / "state.sqlite3",
                model_registry=REGISTRY, project_root=tmp / "project", resource_dirs={"mcp": tmp / "mcp"},
                sandbox_enabled=False, runtime_workers=2,
                mcp_servers=[{"name": "asgend", "command": str(SERVER), "args": ["stdio", "--socket", socket_path],
                              "env": {"ASGEND_TOKEN": "integration-secret"}, "timeout_seconds": 30}])
            try:
                state = integration.rpc(peer.test_port, {"op": "mcp_status"})["servers"][0]
                assert state["health"] == "alive" and state["protocol_version"] == "2026-07-28" and state["functions"] == 7, state
                args = json.dumps({"task": "peer-greeting"}, separators=(",", ":"))
                accepted = integration.rpc(peer.test_port, {"op": "submit", "task":
                    f"Use the asgend server. MOCK_CLASS=low MOCK_CALL:mcp__asgend__task_submit MOCK_ARGS={args}"})
                final = wait_for(lambda: (lambda st: st if st.get("status") in ("completed", "failed") else None)(
                    integration.rpc(peer.test_port, {"op": "status", "task_id": accepted["task_id"]})), timeout=30, label="peer task")
                events = integration.rpc(peer.test_port, {"op": "events", "task_id": accepted["task_id"], "limit": 500})["events"]
                outputs = [json.loads(e["payload"]["output"]) for e in events if e["type"] == "function_call_completed"]
                assert final["status"] == "completed" and outputs and outputs[-1]["ok"], (final, outputs)
                remote = outputs[-1]["result"]["structuredContent"]
                assert remote["ok"] and remote["task_id"], remote
                print("[asgend-mcp] ASGEND client -> asgend-mcp: ok", flush=True)
            finally:
                integration.stop_server(peer)
        finally:
            if http and http.poll() is None:
                http.terminate()
                http.wait(timeout=10)
            integration.stop_server(daemon)
    print("asgend-mcp conformance passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
