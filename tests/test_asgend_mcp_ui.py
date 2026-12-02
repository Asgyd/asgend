#!/usr/bin/env python3
"""asgend-mcp-ui (spec §9.2): snapshots of Connector interfaces for models.

A daemon runs the Python example Connectors and a test Connector with secret
fields, a url tab that supplies its own image (ui.surface.capture, with a
masked node) and a ticker tab. asgend-mcp-ui is driven over stdio and HTTP:
deny by default, surfaces, capture options, masking, Connector captures and
descriptions, sequences, diffs, trees, headless renders, interaction, limits,
audit, determinism; the official MCP SDK client reads the image content when
it is installed. Benchmark: capture latency and tree accuracy.

Usage: test_asgend_mcp_ui.py <agent-orchestrator> <asgend-mcp-ui> <build dir> <project root>
"""
from __future__ import annotations

import base64
import hashlib
import importlib.util
import json
import os
import struct
import subprocess
import sys
import tempfile
import time
import urllib.request
import zlib
from pathlib import Path

BINARY = Path(sys.argv[1]).resolve()
SERVER = Path(sys.argv[2]).resolve()
BUILD = Path(sys.argv[3]).resolve()
PROJECT = Path(sys.argv[4]).resolve()

script = PROJECT / "tests" / "integration.py"
saved_argv = sys.argv[:]
sys.argv = [str(script), str(BINARY), str(PROJECT)]
spec = importlib.util.spec_from_file_location("asgend_mcp_ui_test", script)
integration = importlib.util.module_from_spec(spec)
spec.loader.exec_module(integration)
sys.argv = saved_argv
rpc, free_port, wait_for = integration.rpc, integration.free_port, integration.wait_for

REGISTRY = {
    "defaults": {"model_id": "mock-agent", "decision_model_id": "mock-decision", "analysis_model_id": "mock-agent"},
    "nodes": [{"id": "local", "name": "local", "type": "local", "enabled": True, "endpoint": "", "health_url": "", "api_key": "", "api_key_env": ""}],
    "models": [{"id": "mock-agent", "name": "Mock agent", "api_type": "mock", "enabled": True, "node_id": "local", "tier": "fast"}],
    "decision_models": [{"id": "mock-decision", "name": "Mock decision", "api_type": "mock", "enabled": True, "node_id": "local", "tier": "decision"}],
}

SECRET_UI = '''
import base64, struct, sys, threading, time, zlib
sys.path.insert(0, {sdk!r})
from asgend_connector import Connector

conn = Connector("example.secret-ui")

def png(width, height, rgb):
    raw = b"".join(b"\\x00" + bytes(rgb) * width for _ in range(height))
    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data) & 0xffffffff)
    return b"\\x89PNG\\r\\n\\x1a\\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)) + \\
        chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b"")

@conn.on("ui.surface.capture")
def capture(params):
    if params["panel_id"] != "page":
        raise ConnectorError(-32004, "only the page tab has its own image")
    return {{"mime_type": "image/png", "data": base64.b64encode(png(200, 100, (250, 250, 250))).decode(),
            "tree": {{"nodes": [{{"role": "input", "text": "password", "x": 10, "y": 10, "w": 50, "h": 20, "masked": True}}]}}}}

@conn.on("ui.surface.describe")
def describe(params):
    return {{"kind": "text", "text": "described " + params["panel_id"]}}

from asgend_connector import ConnectorError
conn.start()
conn.call("ui.panel.register", {{"panel_id": "secrets", "title": "Secrets", "kind": "html",
    "html": "<h2>Account</h2><p>User: ada</p><p>Key: <span data-secret>hunter2-very-secret</span></p>"
            "<p>config api_key=sk-live-0123456789abcdef</p><input type=password value=pw123 aria-label=Password>"}})
conn.call("ui.panel.register", {{"panel_id": "page", "title": "Page", "kind": "url", "url": "https://example.invalid/page"}})
conn.call("ui.panel.register", {{"panel_id": "ticker", "title": "Ticker", "kind": "text", "text": "tick 0"}})

def tick():
    n = 0
    while True:
        n += 1
        time.sleep(0.15)
        try:
            conn.call("ui.panel.update", {{"panel_id": "ticker", "text": f"tick {{n}}"}})
        except Exception:
            return

threading.Thread(target=tick, daemon=True).start()
conn.wait()
'''


def decode_png(data: bytes) -> tuple[int, int, bytes]:
    """RGB8 PNG (all filters) -> width, height, pixels."""
    assert data[:8] == b"\x89PNG\r\n\x1a\n"
    pos, idat, width, height = 8, b"", 0, 0
    while pos < len(data):
        length, kind = struct.unpack(">I4s", data[pos:pos + 8])
        body = data[pos + 8:pos + 8 + length]
        if kind == b"IHDR":
            width, height, depth, color = struct.unpack(">IIBB", body[:10])
            assert depth == 8 and color == 2
        elif kind == b"IDAT":
            idat += body
        pos += 12 + length
    raw, stride, out, prev = zlib.decompress(idat), width * 3, bytearray(), bytearray(width * 3)
    for y in range(height):
        f, row = raw[y * (stride + 1)], bytearray(raw[y * (stride + 1) + 1:(y + 1) * (stride + 1)])
        for i in range(stride):
            a, b, c = (row[i - 3] if i >= 3 else 0), prev[i], (prev[i - 3] if i >= 3 else 0)
            p = a + b - c
            pred = [0, a, b, (a + b) // 2, a if abs(p - a) <= abs(p - b) and abs(p - a) <= abs(p - c) else b if abs(p - b) <= abs(p - c) else c][f]
            row[i] = (row[i] + pred) & 0xFF
        out += row
        prev = row
    return width, height, bytes(out)


class McpStdio:
    def __init__(self, args: list[str], env: dict):
        self.proc = subprocess.Popen([str(SERVER), "stdio", *args], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     stderr=subprocess.DEVNULL, text=True, env=env)
        self.next_id = 0

    def call(self, name: str, arguments: dict | None = None) -> dict:
        self.next_id += 1
        params = {"name": name, "arguments": arguments or {},
                  "_meta": {"io.modelcontextprotocol/protocolVersion": "2026-07-28", "io.modelcontextprotocol/clientCapabilities": {}}}
        self.proc.stdin.write(json.dumps({"jsonrpc": "2.0", "id": self.next_id, "method": "tools/call", "params": params}) + "\n")
        self.proc.stdin.flush()
        response = json.loads(self.proc.stdout.readline())
        assert "result" in response, response
        return response["result"]

    def close(self) -> None:
        self.proc.stdin.close()
        self.proc.wait(timeout=10)


def ok(result: dict) -> dict:
    assert result["isError"] is False, result["structuredContent"]
    return result["structuredContent"]


def image_of(result: dict, index: int = 0) -> tuple[int, int, bytes]:
    images = [c for c in result["content"] if c["type"] == "image"]
    assert images and images[index]["mimeType"] == "image/png", [c["type"] for c in result["content"]]
    return decode_png(base64.b64decode(images[index]["data"]))


def tree_matches_text(tree: dict, text: str) -> tuple[int, int]:
    """Nodes whose text starts where their rectangle says: (matched, checked)."""
    lines = text.split("\n")
    matched = checked = 0
    for node in tree["nodes"]:
        t = (node.get("text") or "").strip()
        if not t or node["role"] in ("listitem", "list", "table", "row"):
            continue
        checked += 1
        # the node's rectangle holds the start of its text
        rows = lines[node["y"]:node["y"] + node["h"]]
        if any(t[:3] in row[node["x"]:node["x"] + node["w"]] for row in rows):
            matched += 1
        else:
            print("  tree mismatch:", node["role"], repr(t[:20]), node["x"], node["y"], node["w"], node["h"], rows[:1], flush=True)
    return matched, checked


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="asgend-mcp-ui-") as tmp_name:
        tmp = Path(tmp_name)
        (tmp / "project").mkdir()
        extra = tmp / "connectors" / "secret_ui"
        extra.mkdir(parents=True)
        (extra / "connector.json").write_text(json.dumps({
            "id": "example.secret-ui", "version": "1.0.0", "sdk_version": "1.0",
            "transport": {"type": "process", "command": sys.executable, "args": ["main.py"]},
            "permissions": ["ui.panel", "ui.surface"]}))
        (extra / "main.py").write_text(SECRET_UI.format(sdk=str(PROJECT / "connector-sdk" / "python")))
        daemon = integration.start_server(free_port(), tmp / "state.sqlite3", model_registry=REGISTRY, project_root=tmp / "project",
                                          runtime_workers=2, connectors={"dirs": [str(PROJECT / "connector-sdk/examples/python"), str(tmp / "connectors")]})
        port = daemon.test_port
        servers = []
        try:
            for cid in ("example.hello-panel", "example.secret-ui", "example.word-tools"):
                assert rpc(port, {"op": "connector_approve", "id": cid}).get("ok")
            wait_for(lambda: len(rpc(port, {"op": "ui_panels"})["panels"]) >= 5 or None, timeout=20, label="panels")
            env = dict(os.environ, ASGEND_TOKEN="integration-secret")
            audit = tmp / "audit.jsonl"
            base = ["--socket", str(tmp / "runtime.sock"), "--audit", str(audit), "--connector-tool", str(BUILD / "asgend-connector")]

            # ---- deny by default ----
            closed = McpStdio(base, env)
            servers.append(closed)
            listed = ok(closed.call("ui_list_surfaces"))
            assert listed["surfaces"] == [] and "--allow" in listed["note"], listed
            refused = closed.call("ui_capture", {"surface_id": "panel:example.hello-panel/main"})
            assert refused["isError"] and "not allowed" in refused["structuredContent"]["error"], refused
            print("[mcp-ui] deny by default: ok", flush=True)

            ui = McpStdio(base + ["--allow", "example.hello-panel", "--allow", "example.secret-*", "--allow-interact", "--rate", "200"], env)
            servers.append(ui)
            surfaces = {s["surface_id"]: s for s in ok(ui.call("ui_list_surfaces"))["surfaces"]}
            expected = {"panel:example.hello-panel/main", "panel:example.secret-ui/secrets", "panel:example.secret-ui/page",
                        "panel:example.secret-ui/ticker", "status-bar"}
            assert set(surfaces) == expected, sorted(surfaces)   # word-tools is approved but not allowed
            assert surfaces["panel:example.hello-panel/main"]["size"]["width"] == 900, surfaces
            print("[mcp-ui] surfaces filtered by --allow: ok", flush=True)

            # ---- capture options ----
            result = ui.call("ui_capture", {"surface_id": "panel:example.hello-panel/main"})
            summary = ok(result)
            width, height, pixels = image_of(result)
            assert (width, height) == (summary["width"], summary["height"]) == (900, summary["rows"] * 18), summary
            assert summary["tree"]["nodes"][0]["role"] == "tab" and summary["snapshot_id"].startswith("snap-"), summary
            again = ui.call("ui_capture", {"surface_id": "panel:example.hello-panel/main"})
            assert hashlib.sha256(image_of(again)[2]).hexdigest() == hashlib.sha256(pixels).hexdigest(), "rendering must be deterministic"
            light = ui.call("ui_capture", {"surface_id": "panel:example.hello-panel/main", "theme": "light", "include_tree": False})
            assert image_of(light)[2] != pixels and "tree" not in ok(light)
            unfocused = ui.call("ui_capture", {"surface_id": "panel:example.hello-panel/main", "state": "unfocused"})
            assert image_of(unfocused)[2] != pixels
            region = ui.call("ui_capture", {"surface_id": "panel:example.hello-panel/main", "region": {"x": 0, "y": 0, "w": 200, "h": 36}})
            assert image_of(region)[:2] == (200, 36)
            half = ui.call("ui_capture", {"surface_id": "panel:example.hello-panel/main", "scale": 0.5, "viewport": {"width": 400}})
            assert image_of(half)[0] == round(ok(half)["cols"] * 9 * 0.5) and ok(half)["tree"]["cell"]["w"] == 4.5, ok(half)
            webp = ui.call("ui_capture", {"surface_id": "panel:example.hello-panel/main", "format": "webp"})
            assert webp["isError"] and "png" in webp["structuredContent"]["error"]
            status = ok(ui.call("ui_capture", {"surface_id": "status-bar"}))
            assert any(n["role"] == "status_item" and n["text"] == "hello ready" for n in status["tree"]["nodes"]), status["tree"]
            print("[mcp-ui] capture: size, determinism, theme, state, region, scale, format, status bar: ok", flush=True)

            # ---- masking ----
            tree = ok(ui.call("ui_snapshot_tree", {"surface_id": "panel:example.secret-ui/secrets"}))
            for secret in ("hunter2", "sk-live", "0123456789abcdef", "pw123"):
                assert secret not in tree["text"] and secret not in json.dumps(tree["tree"]), secret
            assert "User: ada" in tree["text"] and "api_key=" in tree["text"] and tree["tree"]["masked_cells"] >= 19 + 22 + 5, tree["tree"]["masked_cells"]
            captured = ok(ui.call("ui_capture", {"surface_id": "panel:example.secret-ui/secrets"}))
            assert captured["masked_cells"] == tree["tree"]["masked_cells"]
            print("[mcp-ui] masking: data-secret, password input, key patterns: ok", flush=True)

            # ---- the Connector's own image (url tab) and descriptions ----
            page = ui.call("ui_capture", {"surface_id": "panel:example.secret-ui/page"})
            summary = ok(page)
            w, h, px = image_of(page)
            assert summary["source"] == "connector_capture" and (w, h) == (200, 100), summary
            masked_pixel = px[(20 * 200 + 20) * 3:(20 * 200 + 20) * 3 + 3]
            clear_pixel = px[(80 * 200 + 150) * 3:(80 * 200 + 150) * 3 + 3]
            assert masked_pixel == bytes([0x31, 0x32, 0x44]) and clear_pixel == bytes([250, 250, 250]), (masked_pixel, clear_pixel)
            assert summary["tree"]["masked_nodes"] == 1
            described = ok(ui.call("ui_capture", {"surface_id": "panel:example.hello-panel/main", "source": "connector"}))
            assert described["source"] == "connector_description" and any("Rendered offscreen" in (n.get("text") or "")
                                                                          for n in described["tree"]["nodes"]), described["tree"]["nodes"]
            print("[mcp-ui] ui.surface.capture (masked node blacked out) and ui.surface.describe: ok", flush=True)

            # ---- sequences ----
            sequence = ui.call("ui_capture_sequence", {"surface_id": "panel:example.secret-ui/ticker", "frames": 4, "interval_ms": 400})
            frames = ok(sequence)
            images = [c for c in sequence["content"] if c["type"] == "image"]
            assert frames["images_returned"] == len(images) >= 3, frames
            static = ok(ui.call("ui_capture_sequence", {"surface_id": "panel:example.hello-panel/main", "frames": 3, "interval_ms": 100}))
            assert static["images_returned"] == 1 and [f["changed"] for f in static["frames"]] == [True, False, False], static
            too_many = ui.call("ui_capture_sequence", {"surface_id": "status-bar", "frames": 50})
            assert too_many["isError"]
            print("[mcp-ui] sequences: changed frames only, frame limit: ok", flush=True)

            # ---- interact + diff ----
            before = ok(ui.call("ui_capture", {"surface_id": "panel:example.hello-panel/main", "include_tree": False}))["snapshot_id"]
            note = tmp / "visible.hello"
            note.write_text("now visible")
            interacted = ok(ui.call("ui_interact", {"surface_id": "panel:example.hello-panel/main", "action": "open_file", "path": str(note)}))
            assert interacted["action_result"]["action"] == "open_file"
            diff = ui.call("ui_capture_diff", {"before": before, "after": "panel:example.hello-panel/main"})
            changes = ok(diff)
            assert changes["changed_pixels"] > 0 and changes["changed_cells"] > 0 and not changes["identical"], changes
            assert any("now visible" in row["after"] for row in changes["changed_rows"]), changes["changed_rows"]
            image_of(diff)
            same = ok(ui.call("ui_capture_diff", {"before": before, "after": before}))
            assert same["identical"] and same["changed_pixels"] == 0
            command = ok(ui.call("ui_interact", {"surface_id": "panel:example.hello-panel/main", "action": "command", "command": "/hello", "args": "Ada"}))
            assert command["action_result"]["text"] == "Hello, Ada!"
            assert closed.call("ui_interact", {"surface_id": "panel:example.hello-panel/main", "action": "command", "command": "/hello"})["isError"]
            print("[mcp-ui] ui_interact (needs --allow-interact) and ui_capture_diff: ok", flush=True)

            # ---- headless ----
            headless = ui.call("ui_render_headless", {"connector_dir": str(PROJECT / "connector-sdk/examples/python/hello_panel"),
                                                      "open_file": str(note), "viewport": {"width": 540}})
            rendered = ok(headless)["panels"][0]
            assert rendered["surface_id"] == "headless:example.hello-panel/main" and image_of(headless)[0] == 540, rendered
            assert any("now visible" in (n.get("text") or "") for n in rendered["tree"]["nodes"]), rendered["tree"]["nodes"]
            not_allowed = ui.call("ui_render_headless", {"connector_dir": str(PROJECT / "connector-sdk/examples/python/word_tools")})
            assert not_allowed["isError"] and "not allowed" in not_allowed["structuredContent"]["error"]
            print("[mcp-ui] headless render from a Connector directory: ok", flush=True)

            # ---- limits ----
            tight = McpStdio(base + ["--allow", "example.*", "--max-pixels", "50000", "--max-bytes", "12000", "--rate", "5"], env)
            servers.append(tight)
            big = tight.call("ui_capture", {"surface_id": "panel:example.secret-ui/secrets"})
            assert big["isError"] and "limit" in big["structuredContent"]["error"], big["structuredContent"]
            small = ok(tight.call("ui_capture", {"surface_id": "status-bar", "viewport": {"width": 400}}))
            assert small["bytes"] <= 12000
            reduced = McpStdio(base + ["--allow", "example.*", "--max-bytes", "3000"], env)
            servers.append(reduced)
            shrunk = ok(reduced.call("ui_capture", {"surface_id": "panel:example.secret-ui/secrets"}))
            assert shrunk.get("downscaled") and shrunk["bytes"] <= 3000 and shrunk["scale"] < 1, shrunk
            for _ in range(5):
                tight.call("ui_capture", {"surface_id": "status-bar", "viewport": {"width": 400}})
            limited = tight.call("ui_capture", {"surface_id": "status-bar", "viewport": {"width": 400}})
            assert limited["isError"] and "rate limit" in limited["structuredContent"]["error"], limited["structuredContent"]
            print("[mcp-ui] limits: pixels, bytes (automatic downscale), rate: ok", flush=True)

            # ---- audit ----
            rows = [json.loads(line) for line in audit.read_text().splitlines()]
            tools = {row["tool"] for row in rows}
            assert {"ui_capture", "ui_snapshot_tree", "ui_capture_sequence", "ui_capture_diff", "ui_render_headless", "ui_interact"} <= tools, tools
            assert all(row["owner"] for row in rows if row["tool"] == "ui_capture" and row["outcome"] == "ok")
            assert oct(audit.stat().st_mode & 0o777) == "0o600"
            print(f"[mcp-ui] audit: {len(rows)} rows: ok", flush=True)

            # ---- benchmark and tree accuracy ----
            timings, sizes, matched_total, checked_total = [], [], 0, 0
            for surface in ("panel:example.hello-panel/main", "panel:example.secret-ui/secrets", "status-bar"):
                for _ in range(8):
                    started = time.perf_counter()
                    result = ui.call("ui_capture", {"surface_id": surface})
                    timings.append((time.perf_counter() - started) * 1000)
                    sizes.append(ok(result)["bytes"])
                tree = ok(ui.call("ui_snapshot_tree", {"surface_id": surface}))
                matched, checked = tree_matches_text(tree["tree"], tree["text"])
                matched_total += matched
                checked_total += checked
            timings.sort()
            accuracy = matched_total / checked_total
            print(f"[mcp-ui] benchmark: capture p50 {timings[len(timings) // 2]:.1f} ms, p95 {timings[int(len(timings) * 0.95)]:.1f} ms, "
                  f"PNG {min(sizes)}..{max(sizes)} bytes; tree accuracy {matched_total}/{checked_total} = {accuracy:.0%}", flush=True)
            assert accuracy == 1.0 and timings[int(len(timings) * 0.95)] < 500

            # ---- HTTP transport ----
            http_port = free_port()
            http = subprocess.Popen([str(SERVER), "http", "--port", str(http_port), *base, "--allow", "example.*"], env=env,
                                    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            try:
                body = {"jsonrpc": "2.0", "id": 1, "method": "tools/call",
                        "params": {"name": "ui_capture", "arguments": {"surface_id": "status-bar"},
                                   "_meta": {"io.modelcontextprotocol/protocolVersion": "2026-07-28", "io.modelcontextprotocol/clientCapabilities": {}}}}

                def post():
                    request = urllib.request.Request(f"http://127.0.0.1:{http_port}/mcp", data=json.dumps(body).encode(), method="POST",
                                                     headers={"Content-Type": "application/json", "Accept": "application/json, text/event-stream"})
                    with urllib.request.urlopen(request, timeout=10) as response:
                        return json.loads(response.read())

                answer = wait_for(lambda: (lambda r: r if r else None)(post()), timeout=10, label="HTTP capture")
                assert answer["result"]["content"][0]["type"] == "image", answer["result"]["content"][0]["type"]
            finally:
                http.terminate()
                http.wait(timeout=10)
            print("[mcp-ui] Streamable HTTP: ok", flush=True)

            # ---- official SDK client (optional) ----
            python = os.environ.get("ASGEND_MCP_PYTHON") or sys.executable
            if subprocess.run([python, "-c", "import mcp"], capture_output=True).returncode == 0:
                client = f'''
import asyncio, json
from mcp import Client
from mcp.client.stdio import StdioServerParameters
async def main():
    server = StdioServerParameters(command={str(SERVER)!r}, args={["stdio", *base, "--allow", "example.*"]!r}, env={env!r})
    async with Client(server) as c:
        names = sorted(t.name for t in (await c.list_tools()).tools)
        r = await c.call_tool("ui_capture", {{"surface_id": "status-bar"}})
        print(json.dumps({{"names": names, "types": [b.type for b in r.content], "mime": r.content[0].mime_type}}))
asyncio.run(main())
'''
                out = subprocess.run([python, "-c", client], capture_output=True, text=True, timeout=60)
                assert out.returncode == 0, out.stderr[-2000:]
                parsed = json.loads(out.stdout.strip().splitlines()[-1])
                assert "ui_render_headless" in parsed["names"] and parsed["types"] == ["image", "text"] and parsed["mime"] == "image/png", parsed
                print("[mcp-ui] official MCP SDK client reads the image content: ok", flush=True)
            else:
                print("[mcp-ui] official MCP SDK client: skipped (no `mcp` package)", flush=True)
        finally:
            for server in servers:
                server.close()
            integration.stop_server(daemon)
    print("asgend-mcp-ui passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
