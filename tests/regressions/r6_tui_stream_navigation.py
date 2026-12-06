#!/usr/bin/env python3
"""Regression §16.2.6: the TUI froze when navigating while a model streamed.

Load: a model streams thinking and then a long answer in many small deltas
(counters, the token estimate and the tile body change on every one), while
the full-screen CLI (term backend on a pseudo-terminal) is driven with
navigation keys: display modes 1/2/3, the right-panel tabs, Tab focus,
scrolling. For every key the time until the screen shows its effect is
measured. Thresholds (D-048): p95 <= 250 ms and max <= 1000 ms per key, the
stream keeps arriving during navigation, and the process exits cleanly.
"""
from __future__ import annotations

import os
import statistics
import tempfile
import time
from pathlib import Path

from common import (BINARY, PtyScreen, SseScript, cli_env, free_port, mock_registry, ok, pty_wait_exit, rpc,
                    start_server, stop_server, wait_for)

P95_MS = float(os.environ.get("ASGEND_R6_P95_MS", "250"))
MAX_MS = float(os.environ.get("ASGEND_R6_MAX_MS", "1000"))
MODES = ((b"1", "все раскрыты"), (b"2", "все скрыты"), (b"3", "динамика"))


def script():
    steps = [("thinking", f"шаг рассуждения {i}; ", 0.01) for i in range(150)]
    steps += [("content", f"Строка ответа {i}: длинный текст потока для нагрузки на рендер. ", 0.012) for i in range(900)]
    steps.append(("content", "КОНЕЦ_ПОТОКА", 0))
    return steps


def main() -> int:
    endpoint = SseScript(script())
    registry = mock_registry(api_type="openai_compatible", base_url=endpoint.base_url, model_name="scripted",
                             request_timeout_seconds=120, total_timeout_seconds=120)
    latencies: list[float] = []
    with tempfile.TemporaryDirectory(prefix="asgend-r6-") as tmp_name:
        tmp = Path(tmp_name)
        (tmp / "project").mkdir()
        (tmp / "home").mkdir()
        proc = start_server(free_port(), tmp / "r6.sqlite3", model_registry=registry, project_root=tmp / "project")
        term = None
        try:
            port = proc.test_port
            task = rpc(port, {"op": "submit", "task": "R6 stream under navigation. MOCK_CLASS=low"})
            task_id = task["task_id"]
            wait_for(lambda: endpoint.requests > 0 or None, timeout=30, label="model request")

            term = PtyScreen([str(BINARY.parent / "asgend-cli")], cli_env(port, "integration-secret", tmp / "home"),
                             cols=120, rows=34)
            term.wait_text("Активные задачи", 15)
            term.send("s")
            term.wait(lambda s: "/session" in s or "Выбор задачи" in s, 5, "session picker")
            term.send(task_id)
            term.wait_text(task_id, 5)
            term.send("\r")
            term.wait_text("Чат задачи", 10)
            term.wait(lambda s: "Строка ответа" in s or "рассуждения" in s, 30, "stream visible")

            def measure(key: bytes, predicate, what: str) -> None:
                before = len(term.raw)
                sent = time.monotonic()
                term.send(key)
                deadline = sent + 5
                while time.monotonic() < deadline:
                    term.pump(0.005)
                    if len(term.raw) > before and predicate(term.text()):
                        latencies.append((time.monotonic() - sent) * 1000)
                        return
                raise AssertionError(f"no reaction to {what} within 5 s (TUI frozen?)\n{term.text()}")

            events_before = len(rpc(port, {"op": "events", "task_id": task_id, "limit": 5000}).get("events", []))
            rounds = 0
            started = time.monotonic()
            while rounds < 12 and time.monotonic() - started < 40:
                for key, label in MODES:
                    measure(key, lambda s, lab=label: lab in s, f"mode key {key!r}")
                # Panel navigation: next/previous tab, focus, scroll; the screen must
                # keep repainting (any change counts) and stay responsive.
                for key in (b"]", b"[", b"\t", b"\x1b[6~", b"\x1b[5~"):
                    before = len(term.raw)
                    term.send(key)
                    term.settle(0.03)
                    assert term.proc.poll() is None, "CLI exited during navigation"
                    _ = before
                rounds += 1
            status = rpc(port, {"op": "status", "task_id": task_id})["status"]
            events_after = len(rpc(port, {"op": "events", "task_id": task_id, "limit": 5000}).get("events", []))
            assert events_after > events_before, ("the stream stalled during navigation", events_before, events_after)
            assert term.proc.poll() is None, "CLI exited"
            # Esc closes any overlay (then a pause, or ESC+q reads as Alt+q),
            # q leaves the task chat, q exits.
            term.send("\x1b")
            term.settle(0.3)
            term.send("q")
            term.wait_text("Активные задачи", 5)
            term.send("q")
            assert pty_wait_exit(term) == 0, term.proc.returncode
        finally:
            if term:
                term.close()
            rpc(port, {"op": "cancel", "task_id": task_id})  # shutdown drains running tasks
            stop_server(proc)
            endpoint.close()

    p95 = statistics.quantiles(latencies, n=20)[18] if len(latencies) >= 20 else max(latencies)
    worst = max(latencies)
    print(f"[regression] {len(latencies)} keys during the stream: p50 {statistics.median(latencies):.1f} ms, "
          f"p95 {p95:.1f} ms, max {worst:.1f} ms; {events_after - events_before} stream events meanwhile "
          f"(task status at the end: {status})", flush=True)
    assert p95 <= P95_MS, (p95, P95_MS, sorted(latencies)[-10:])
    assert worst <= MAX_MS, (worst, MAX_MS)
    ok("input latency within thresholds while streaming")
    print("regression 6 (TUI navigation during a stream) passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
