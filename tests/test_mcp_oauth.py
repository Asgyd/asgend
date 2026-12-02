#!/usr/bin/env python3
"""OAuth 2.x for Streamable HTTP MCP servers (spec §9).

Against tests/mcp_oauth_mock.py:
  * client_credentials: 401 -> RFC 9728/8414 discovery -> token with the
    resource indicator -> the call succeeds; the token is stored 0600;
  * authorization_code: the daemon starts while the server waits for consent,
    mcp.authorize returns a PKCE S256 URL, dynamic client registration runs,
    the redirect reaches the loopback listener, the server then starts and its
    function is callable; short-lived tokens are refreshed with refresh_token.
"""
from __future__ import annotations

import importlib.util
import json
import os
import stat
import subprocess
import sys
import tempfile
import urllib.parse
import urllib.request
from pathlib import Path

BINARY = Path(sys.argv[1]).resolve()
PROJECT = Path(sys.argv[2]).resolve()

script = PROJECT / "tests" / "integration.py"
saved_argv = sys.argv[:]
sys.argv = [str(script), str(BINARY), str(PROJECT)]
spec = importlib.util.spec_from_file_location("asgend_mcp_oauth", script)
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


def call_whoami(port: int, server: str) -> str:
    accepted = rpc(port, {"op": "submit", "task": f"Use the {server} server. MOCK_CLASS=low MOCK_CALL:mcp__{server}__whoami"})
    assert accepted.get("ok"), accepted
    task_id = accepted["task_id"]
    final = wait_for(lambda: (lambda s: s if s.get("status") in TERMINAL else None)(
        rpc(port, {"op": "status", "task_id": task_id})), timeout=30, label="whoami task")
    events = rpc(port, {"op": "events", "task_id": task_id, "limit": 500})["events"]
    rows = [json.loads(e["payload"]["output"]) for e in events if e["type"] == "function_call_completed"]
    assert final["status"] == "completed" and rows and rows[-1].get("ok"), (final, rows)
    return "".join(block.get("text", "") for block in rows[-1]["result"]["content"])


def stats(as_port: int) -> dict:
    with urllib.request.urlopen(f"http://127.0.0.1:{as_port}/stats", timeout=5) as response:
        return json.loads(response.read())


def server_state(port: int, name: str) -> dict:
    return next(s for s in rpc(port, {"op": "mcp_status"})["servers"] if s["name"] == name)


def main() -> int:
    as_port = free_port()
    mock = subprocess.Popen([sys.executable, str(PROJECT / "tests" / "mcp_oauth_mock.py"), str(as_port)],
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    proc = None
    try:
        wait_for(lambda: stats(as_port) if mock.poll() is None else None, timeout=10, label="OAuth mock")
        url = f"http://127.0.0.1:{as_port}/mcp"
        os.environ["ASGEND_TEST_MCP_SECRET"] = "svc-secret"
        with tempfile.TemporaryDirectory(prefix="asgend-mcp-oauth-") as tmp_name:
            tmp = Path(tmp_name)
            (tmp / "project").mkdir()
            (tmp / "mcp").mkdir()
            for name in ("svc", "user"):
                (tmp / "mcp" / f"{name}.md").write_text(f"---\ntitle: {name}\nserver: {name}\n---\nProtected {name} server.\n")
            proc = integration.start_server(
                free_port(), tmp / "state.sqlite3", model_registry=REGISTRY, project_root=tmp / "project",
                resource_dirs={"mcp": tmp / "mcp"}, runtime_workers=2,
                mcp_servers=[
                    {"name": "svc", "transport": "streamable_http", "url": url, "allow_insecure_http": True,
                     "timeout_seconds": 10,
                     "oauth": {"grant": "client_credentials", "client_id": "svc-client",
                               "client_secret_env": "ASGEND_TEST_MCP_SECRET", "scope": "mcp"}},
                    {"name": "user", "transport": "streamable_http", "url": url, "allow_insecure_http": True,
                     "timeout_seconds": 10, "oauth": {"grant": "authorization_code"}},
                ])
            port = proc.test_port

            # client_credentials: discovery and the token happened during startup.
            svc = server_state(port, "svc")
            assert svc["health"] == "alive" and svc["oauth"]["authorized"], svc
            assert svc["oauth"]["authorization_server"] == f"http://127.0.0.1:{as_port}", svc
            assert call_whoami(port, "svc") == "subject:service"
            first = stats(as_port)
            assert first["unauthorized"] >= 1 and first["grants"].get("client_credentials", 0) >= 1, first
            assert first["bad_resource"] == 0, first
            token_file = tmp / "asgend-home" / "oauth" / "svc.json"
            assert stat.S_IMODE(token_file.stat().st_mode) == 0o600, oct(token_file.stat().st_mode)

            # authorization_code: the daemon is up, the server waits for consent.
            user = server_state(port, "user")
            assert user["health"] == "dead" and not user["oauth"]["authorized"], user
            assert "authorization" in user.get("last_error", ""), user
            flow = rpc(port, {"op": "mcp_authorize", "server": "user"})
            assert flow.get("ok"), flow
            query = dict(urllib.parse.parse_qsl(urllib.parse.urlparse(flow["authorization_url"]).query))
            assert query["code_challenge_method"] == "S256" and query["resource"] == url, query
            assert query["redirect_uri"] == flow["redirect_uri"] and query["client_id"].startswith("dcr-"), query
            # The "browser": follow the consent redirect to the loopback listener.
            with urllib.request.urlopen(flow["authorization_url"], timeout=10) as page:
                assert b"authorized" in page.read()
            wait_for(lambda: server_state(port, "user")["health"] == "alive" or None, timeout=15,
                     label="server starts after consent")
            assert call_whoami(port, "user") == "subject:user"
            after = stats(as_port)
            assert after["registered"] == 1 and after["grants"].get("authorization_code") == 1, after
            # Tokens live 20 s, under the 30 s margin: the call above refreshed.
            assert after["grants"].get("refresh_token", 0) >= 1, after
            assert after["bad_resource"] == 0, after

            # A state that does not match is refused by the listener.
            flow = rpc(port, {"op": "mcp_authorize", "server": "user"})
            bad = flow["redirect_uri"] + "?code=x&state=forged"
            try:
                urllib.request.urlopen(bad, timeout=10)
                raise AssertionError("forged state accepted")
            except urllib.error.HTTPError as exc:
                assert exc.code == 400
            assert "state" in server_state(port, "user")["oauth"].get("last_error", "")
            assert not rpc(port, {"op": "mcp_authorize", "server": "svc"}).get("ok")
    finally:
        if proc is not None:
            integration.stop_server(proc)
        mock.terminate()
        mock.wait(timeout=10)
    print("MCP OAuth passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
