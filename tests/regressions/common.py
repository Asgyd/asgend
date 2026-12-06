"""Shared helpers for the §16.2 regression tests.

Every test is run as `python3 rNN_*.py AGENT_ORCHESTRATOR PROJECT_ROOT [extra...]`
and loads the integration helpers (daemon start/stop, RPC) from
tests/integration.py, so the daemon is configured exactly as in the
acceptance suite.
"""
from __future__ import annotations

import importlib.util
import json
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

SKIP = 77  # ctest SKIP_RETURN_CODE

BINARY = Path(sys.argv[1]).resolve()
PROJECT = Path(sys.argv[2]).resolve()
TESTS = PROJECT / "tests"
sys.path.insert(0, str(TESTS))

_script = TESTS / "integration.py"
_saved = sys.argv[:]
sys.argv = [str(_script), str(BINARY), str(PROJECT)]
_spec = importlib.util.spec_from_file_location("asgend_regression_integration", _script)
integration = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(integration)
sys.argv = _saved

rpc = integration.rpc
free_port = integration.free_port
wait_for = integration.wait_for
start_server = integration.start_server
stop_server = integration.stop_server
UI_TOKEN = "ui-test-token-with-at-least-32-characters"
TERMINAL = ("completed", "completed_without_model", "failed", "cancelled")

LOCAL_NODE = {"id": "local", "name": "local", "type": "local", "enabled": True, "endpoint": "",
              "health_url": "", "api_key": "", "api_key_env": ""}


def mock_registry(**agent_overrides) -> dict:
    """Built-in deterministic mock model (api_type = mock) for agent and decisions."""
    agent = {"id": "mock-agent", "name": "Mock agent", "api_type": "mock", "enabled": True,
             "node_id": "local", "tier": "fast"}
    agent.update(agent_overrides)
    return {
        "defaults": {"model_id": "mock-agent", "decision_model_id": "mock-decision", "analysis_model_id": "mock-agent"},
        "nodes": [LOCAL_NODE],
        "models": [agent],
        "decision_models": [{"id": "mock-decision", "name": "Mock decision", "api_type": "mock", "enabled": True,
                             "node_id": "local", "tier": "decision"}],
    }


def wait_task(port: int, task_id: str, timeout: float = 40, statuses=TERMINAL + ("waiting_input",)) -> dict:
    return wait_for(lambda: (lambda cur: cur if cur.get("status") in statuses else None)(
        rpc(port, {"op": "status", "task_id": task_id})), timeout=timeout, label=f"task {task_id}")


def events(port: int, task_id: str, limit: int = 2000) -> list[dict]:
    return rpc(port, {"op": "events", "task_id": task_id, "limit": limit}).get("events", [])


class SseScript:
    """A local OpenAI-compatible endpoint that streams a scripted response.

    `steps` is a list of (kind, text, delay_after_seconds) with kind in
    {"thinking", "content"}; every request gets the same script."""

    def __init__(self, steps):
        self.steps = steps
        self.requests = 0
        script = self

        class Handler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, *_args):
                pass

            def do_GET(self):
                body = b'{"data":[{"id":"scripted"}]}'
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def do_POST(self):
                length = int(self.headers.get("Content-Length", "0"))
                _ = self.rfile.read(length)
                script.requests += 1
                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream")
                self.send_header("Transfer-Encoding", "chunked")
                self.end_headers()

                def chunk(data: bytes) -> None:
                    self.wfile.write(f"{len(data):x}\r\n".encode() + data + b"\r\n")
                    self.wfile.flush()

                def event(delta: dict, finish=None) -> None:
                    payload = {"id": "c", "object": "chat.completion.chunk",
                               "choices": [{"index": 0, "delta": delta, "finish_reason": finish}]}
                    chunk(b"data: " + json.dumps(payload).encode() + b"\n\n")

                try:
                    event({"role": "assistant"})
                    for kind, text, delay in script.steps:
                        if kind == "thinking":
                            event({"reasoning_content": text})
                        elif kind == "content":
                            event({"content": text})
                        if delay:
                            time.sleep(delay)
                    event({}, "stop")
                    chunk(b"data: [DONE]\n\n")
                    chunk(b"")
                except (BrokenPipeError, ConnectionResetError):
                    pass

        self.server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.server.daemon_threads = True
        self.port = self.server.server_address[1]
        threading.Thread(target=self.server.serve_forever, daemon=True).start()

    @property
    def base_url(self) -> str:
        return f"http://127.0.0.1:{self.port}/v1"

    def close(self) -> None:
        self.server.shutdown()
        self.server.server_close()


def ok(name: str) -> None:
    print(f"[regression] {name}: ok", flush=True)


_SEQUENCE = None


def _split_complete(data: bytes):
    """Split off a trailing incomplete escape sequence or UTF-8 character so
    the emulator never sees half of one (reads end at arbitrary bytes)."""
    import re
    global _SEQUENCE
    if _SEQUENCE is None:
        _SEQUENCE = re.compile(rb"\x1b(?:\[[0-?]*[ -/]*[@-~]|[\]_P^X][^\x07\x1b]*(?:\x07|\x1b\\)|[()#%].|[^\[\]_P^X()#%])", re.S)
    cut = data.rfind(b"\x1b")
    if cut >= 0 and not _SEQUENCE.match(data, cut):
        return data[:cut], data[cut:]
    # incomplete UTF-8 at the end
    for back in range(1, 4):
        if len(data) < back:
            break
        byte = data[-back]
        if byte & 0xC0 == 0x80:
            continue
        need = 2 if byte & 0xE0 == 0xC0 else 3 if byte & 0xF0 == 0xE0 else 4 if byte & 0xF8 == 0xF0 else 1
        if need > back:
            return data[:-back], data[-back:]
        break
    return data, b""


class PtyScreen:
    """Run a program on a pseudo-terminal and replay its output on the VT emulator."""

    def __init__(self, argv, env, cols=120, rows=30, cwd=None):
        import fcntl
        import os
        import pty
        import struct
        import subprocess
        import termios
        from vt_screen import Screen
        self._os = os
        self.cols, self.rows = cols, rows
        self.master, slave = pty.openpty()
        fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))
        self.proc = subprocess.Popen(argv, stdin=slave, stdout=slave, stderr=slave, close_fds=True,
                                     env=env, cwd=cwd, start_new_session=True)
        os.close(slave)
        self.screen = Screen(cols, rows)
        self._tail = b""
        self.raw = bytearray()
        self.chunks = []  # (monotonic time, byte offset after chunk)

    def pump(self, timeout=0.0) -> bool:
        import select
        ready, _, _ = select.select([self.master], [], [], timeout)
        if not ready:
            return False
        try:
            data = self._os.read(self.master, 65536)
        except OSError:
            return False
        if not data:
            return False
        self.raw.extend(data)
        self._tail += data
        ready, self._tail = _split_complete(self._tail)
        if ready:
            self.screen.feed(ready)
        self.chunks.append((time.monotonic(), len(self.raw)))
        return True

    def settle(self, seconds: float) -> None:
        """Read output for the whole period (pump() returns at the first read)."""
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            self.pump(max(0.0, min(0.05, deadline - time.monotonic())))

    def text(self) -> str:
        return "\n".join(self.screen.lines())

    def send(self, data) -> None:
        self._os.write(self.master, data.encode() if isinstance(data, str) else data)

    def wait(self, predicate, timeout=10, what="screen state") -> str:
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            self.pump(0.05)
            current = self.text()
            if predicate(current):
                return current
            if self.proc.poll() is not None:
                while self.pump(0):
                    pass
                break
        raise AssertionError(f"timed out waiting for {what}; rc={self.proc.poll()}\n{self.text()}")

    def wait_text(self, fragment, timeout=10) -> str:
        return self.wait(lambda s: fragment in s, timeout, repr(fragment))

    def close(self) -> None:
        import signal
        if self.proc.poll() is None:
            try:
                self._os.killpg(self.proc.pid, signal.SIGTERM)
                self.proc.wait(timeout=3)
            except Exception:
                try:
                    self._os.killpg(self.proc.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                self.proc.wait(timeout=3)
        try:
            self._os.close(self.master)
        except OSError:
            pass


def cli_env(port: int, token: str, home=None) -> dict:
    import os
    env = dict(os.environ, ASGEND_HOST="127.0.0.1", ASGEND_PORT=str(port), ASGEND_TOKEN=token,
               TERM="xterm-256color", ASGEND_TUI_RENDERER="term", LANG="C.UTF-8")
    env.pop("DISPLAY", None)
    if home:
        env["HOME"] = str(home)
        env["XDG_CONFIG_HOME"] = str(Path(home) / ".config")
    return env


def run_webui(ui_port: int, mode: str, task_text: str, screenshot=None, timeout=120) -> dict:
    """Run tests/regressions/webui.js; returns its JSON report or exits with SKIP."""
    import shutil
    import subprocess
    node = shutil.which("node")
    if not node:
        print("[regression] node is not installed; WebUI check skipped", flush=True)
        raise SystemExit(SKIP)
    argv = [node, str(Path(__file__).with_name("webui.js")), f"http://127.0.0.1:{ui_port}/", UI_TOKEN, mode, task_text]
    if screenshot:
        argv.append(str(screenshot))
    run = subprocess.run(argv, capture_output=True, text=True, timeout=timeout, cwd=str(Path(__file__).parent))
    lines = [line for line in run.stdout.splitlines() if line.startswith("{")]
    report = json.loads(lines[-1]) if lines else {}
    if run.returncode == SKIP:
        print(f"[regression] WebUI check skipped: {report.get('skip')}", flush=True)
        raise SystemExit(SKIP)
    assert run.returncode == 0 and report.get("ok"), (run.returncode, report, run.stderr[-3000:])
    return report


def pty_wait_exit(term: "PtyScreen", timeout: float = 10) -> int:
    """Wait for the program to exit while draining its output (a full PTY
    buffer would block it)."""
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        term.pump(0.05)
        if term.proc.poll() is not None:
            while term.pump(0):
                pass
            return term.proc.returncode
    raise AssertionError(f"program did not exit within {timeout} s\n{term.text()}")
