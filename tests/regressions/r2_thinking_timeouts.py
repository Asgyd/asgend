#!/usr/bin/env python3
"""Regression §16.2.2: the first-token timeout fired during reasoning/thinking.

Any token, thinking included, is progress. The three timeouts are separate and
configured per model (first_token_timeout_seconds, stream_idle_timeout_seconds,
total_timeout_seconds):

  long thinking   4 s of thinking deltas every 0.4 s with first-token and idle
                  deadlines of 1 s -> completes, no timeout;
  thinking stall  thinking, then 2.5 s of silence -> idle timeout (not first-token);
  hard cap        thinking forever with total_timeout_seconds = 2 -> total timeout;
  no token        nothing at all -> first-token timeout.
"""
from __future__ import annotations

import tempfile
from pathlib import Path

from common import (SseScript, events, free_port, mock_registry, ok, rpc, start_server, stop_server,
                    wait_task)


def run_case(name: str, steps, expect: str, **timeouts) -> None:
    endpoint = SseScript(steps)
    registry = mock_registry(api_type="openai_compatible", base_url=endpoint.base_url, model_name="scripted",
                             request_timeout_seconds=30, **timeouts)
    with tempfile.TemporaryDirectory(prefix="asgend-r2-") as tmp_name:
        tmp = Path(tmp_name)
        (tmp / "project").mkdir()
        proc = start_server(free_port(), tmp / "r2.sqlite3", model_registry=registry, project_root=tmp / "project")
        try:
            port = proc.test_port
            task = rpc(port, {"op": "submit", "task": f"Regression {name}. MOCK_CLASS=low"})
            assert task.get("ok"), task
            final = wait_task(port, task["task_id"], timeout=60)
            rows = events(port, task["task_id"])
            statuses = [str(r.get("message", "")).lower() for r in rows if r.get("type") == "llm_status"]
            thinking = [r for r in rows if r.get("type") == "llm_thinking_delta"]
            assert endpoint.requests > 0, "the scripted model was never called"
            if expect == "completed":
                assert final["status"] == "completed", (name, final, statuses[-6:])
                assert thinking, (name, "thinking deltas were not recorded as activity")
                assert not any("timeout" in s for s in statuses), (name, statuses)
            else:
                assert any(expect in s for s in statuses), (name, expect, statuses)
                others = {"first-token timeout", "idle timeout", "total hard timeout"} - {expect}
                assert not any(o in s for s in statuses for o in others), (name, statuses)
        finally:
            stop_server(proc)
            endpoint.close()
    ok(name)


def main() -> int:
    long_thinking = [("thinking", f"step {i} of a long chain of thought. ", 0.4) for i in range(10)]
    long_thinking.append(("content", "Готово.", 0))
    run_case("long thinking counts as progress", long_thinking, "completed",
             first_token_timeout_seconds=1, stream_idle_timeout_seconds=1)
    run_case("stall after thinking hits the idle timeout",
             [("thinking", "thinking... ", 0.3), ("thinking", "still thinking ", 2.5), ("content", "late", 0)],
             "idle timeout", first_token_timeout_seconds=1, stream_idle_timeout_seconds=1)
    run_case("endless thinking hits the total cap",
             [("thinking", "loop ", 0.4) for _ in range(15)], "total hard timeout",
             first_token_timeout_seconds=1, stream_idle_timeout_seconds=1, total_timeout_seconds=2)
    run_case("no token at all hits the first-token timeout",
             [("none", "", 2.5), ("content", "late", 0)], "first-token timeout",
             first_token_timeout_seconds=1, stream_idle_timeout_seconds=5)
    print("regression 2 (thinking and timeouts) passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
