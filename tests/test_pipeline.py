#!/usr/bin/env python3
"""Phase 4 acceptance: the task pipeline by class (spec §4.2, §5).

  low     decomposition and formalization are skipped: one subtask on the
          task-level agent ("low пропускает loops");
  medium  decomposition -> formalization: subtasks with contracts, a tier per
          subtask (route_agent), a flexible agent per subtask, results
          {solved, result, compaction}, compactions passed to dependents;
  high    dense questioning, check_downscale splits an intellectual subtask
          routed to a weaker tier, final verification against the goal;
and asgend.dispatch over JSON-RPC, invalid planner answers and resuming a
formalized task after an agent question.
"""
from __future__ import annotations

import importlib.util
import json
import socket
import sys
import tempfile
from pathlib import Path

BINARY = Path(sys.argv[1]).resolve()
PROJECT = Path(sys.argv[2]).resolve()

script = PROJECT / "tests" / "integration.py"
saved_argv = sys.argv[:]
sys.argv = [str(script), str(BINARY), str(PROJECT)]
spec = importlib.util.spec_from_file_location("asgend_pipeline_integration", script)
integration = importlib.util.module_from_spec(spec)
spec.loader.exec_module(integration)
sys.argv = saved_argv
rpc, free_port, wait_for = integration.rpc, integration.free_port, integration.wait_for
TOKEN = "integration-secret"

REGISTRY = {
    "defaults": {"model_id": "mock-agent", "decision_model_id": "mock-decision", "analysis_model_id": "mock-planner"},
    "nodes": [{"id": "local", "name": "local", "type": "local", "enabled": True, "endpoint": "",
               "health_url": "", "api_key": "", "api_key_env": ""}],
    "models": [
        {"id": "mock-agent", "name": "Mock agent", "api_type": "mock", "enabled": True, "node_id": "local", "tier": "fast"},
        {"id": "mock-planner", "name": "Mock planner", "api_type": "mock", "enabled": True, "node_id": "local", "tier": "large"},
    ],
    "decision_models": [{"id": "mock-decision", "name": "Mock decision", "api_type": "mock", "enabled": True,
                         "node_id": "local", "tier": "decision"}],
}
TERMINAL = ("completed", "completed_without_model", "failed", "cancelled", "waiting_input")


def run_task(port: int, task: str, timeout: float = 40) -> tuple[dict, list[dict]]:
    accepted = rpc(port, {"op": "submit", "task": task})
    assert accepted.get("ok"), accepted
    return wait_task(port, accepted["task_id"], timeout)


def wait_task(port: int, task_id: str, timeout: float = 40) -> tuple[dict, list[dict]]:
    final = wait_for(lambda: (lambda s: s if s.get("status") in TERMINAL else None)(
        rpc(port, {"op": "status", "task_id": task_id})), timeout=timeout, label=f"task {task_id}")
    events = rpc(port, {"op": "events", "task_id": task_id, "limit": 1000})["events"]
    return final, events


def types(events: list[dict]) -> list[str]:
    return [e["type"] for e in events]


def payload(events: list[dict], kind: str) -> dict:
    rows = [e for e in events if e["type"] == kind]
    assert rows, f"no {kind} in {types(events)}"
    return rows[-1]["payload"]


def assert_contract(contract: dict) -> None:
    assert set(contract) == {"inputs", "outputs", "acceptance", "constraints"}, contract
    assert all(isinstance(v, list) and all(isinstance(x, str) for x in v) for v in contract.values()), contract


def scenario_low(port: int) -> None:
    final, events = run_task(port, "Rename a variable. MOCK_CLASS=low MOCK_REPORT_DEPS")
    assert final["status"] == "completed", final
    result = final["result"]
    assert payload(events, "task_classified")["class"] == "low"
    assert "loops_skipped" in types(events)
    for skipped in ("analysis_started", "decomposition_completed", "formalization_completed"):
        assert skipped not in types(events), (skipped, types(events))
    assert result["decomposition"]["skipped"] is True and result["decomposition"]["steps"] == [], result["decomposition"]
    assert len(result["formalization"]) == 1 and result["formalization_record"]["mode"] == "skipped", result
    row = result["agent_results"][0]
    assert row["solved"] is True and "prerequisites seen: 0" in row["result"] and row["compaction"] == "compact-step-1", row


def scenario_medium(port: int) -> None:
    final, events = run_task(port, "Implement a parser module with tests. MOCK_CLASS=medium MOCK_REPORT_DEPS")
    assert final["status"] == "completed", final
    result = final["result"]
    assert "loops_skipped" not in types(events)
    order = types(events)
    assert order.index("decomposition_completed") < order.index("formalization_completed") < order.index("subtask_started")
    subtasks = result["formalization"]
    assert [s["subtask_id"] for s in subtasks] == ["step-1", "step-2", "step-3"], subtasks
    assert [s["depends_on"] for s in subtasks] == [[], ["step-1"], ["step-2"]], subtasks
    for s in subtasks:
        assert_contract(s["contract"])
        assert s["tier"] == "fast" and s["routing"]["mode"] == "model", s      # route_agent, decision model
        assert s["agent_id"] == "flexible" and s["profile"]["tier"] == "fast", s  # a profile per subtask
    assert result["formalization_record"]["mode"] == "model", result["formalization_record"]
    assert types(events).count("subtask_profile_selected") == 3
    rows = result["agent_results"]
    assert [r["compaction"] for r in rows] == ["compact-step-1", "compact-step-2", "compact-step-3"], rows
    assert "prerequisites seen: 0" in rows[0]["result"] and "prerequisites seen: 1" in rows[1]["result"], rows
    assert all(r["solved"] and "contract: yes" in r["result"] for r in rows), rows
    assert "verification" not in result and "final_verification" not in types(events)


def scenario_high(port: int) -> None:
    # Dense questioning: the same marker asks the whole batch (2 questions) for a high task.
    final, _ = run_task(port, "Design a storage engine. MOCK_CLASS=high NEEDS_CLARIFICATION")
    assert final["status"] == "waiting_input" and len(final["result"]["questions"]) == 2, final
    final, _ = run_task(port, "Design a storage engine. MOCK_CLASS=medium NEEDS_CLARIFICATION")
    assert final["status"] == "waiting_input" and len(final["result"].get("questions", [1])) == 1, final

    final, events = run_task(port, "Design and build a cache layer. MOCK_CLASS=high MOCK_INTELLECTUAL MOCK_REPORT_DEPS")
    assert final["status"] == "completed", final
    result = final["result"]
    checks = payload(events, "downscale_checked")
    assert len(checks) == 3 and [c["feasible"] for c in checks] == [True, False, True], checks
    subtasks = result["formalization"]
    titles = [s["title"] for s in subtasks]
    assert titles == ["Inspect inputs and constraints", "Implement the core change", "Wire and document the change",
                      "Run verification and report"], titles
    assert subtasks[1]["downscaled_from"] == subtasks[2]["downscaled_from"] == "Implement the requested change", subtasks
    assert [s["depends_on"] for s in subtasks] == [[], ["step-1"], ["step-2"], ["step-3"]], subtasks
    assert subtasks[1]["kind"] == "routine" and subtasks[1]["tier"] == "fast", subtasks[1]
    verification = result["verification"]
    assert verification["passed"] is True and verification["mode"] == "model", verification
    assert payload(events, "final_verification")["passed"] is True

    final, events = run_task(port, "Design a scheduler. MOCK_CLASS=high MOCK_VERIFY_FAIL")
    assert final["status"] == "completed" and final["result"]["verification"]["passed"] is False, final
    assert final["result"]["verification"]["issues"], final["result"]["verification"]


def scenario_invalid_planner_answer(port: int) -> None:
    final, _ = run_task(port, "Implement an exporter. MOCK_CLASS=medium MOCK_INVALID_FORMALIZATION")
    record = final["result"]["formalization_record"]
    assert record["mode"] == "model" and record["attempts"] == 2, record


def scenario_resume(port: int) -> None:
    final, events = run_task(port, "Implement a feature. MOCK_CLASS=medium MOCK_AGENT_QUESTIONS")
    assert final["status"] == "waiting_input", final
    task_id = final["task_id"]
    formalized_before = final["result"]["checkpoint"]["formalized"]
    reply = rpc(port, {"op": "answer", "task_id": task_id, "answer": "Locally", "option_id": "local"})
    assert reply.get("ok"), reply
    final, events = wait_task(port, task_id)
    assert final["status"] == "completed", final
    # The saved subtasks and their profiles are reused: no new formalization.
    resumed_at = max(i for i, e in enumerate(events) if e["type"] == "task_resumed")
    assert "formalization_completed" not in types(events[resumed_at:]), types(events[resumed_at:])
    assert [s["subtask_id"] for s in final["result"]["formalization"]] == [s["subtask_id"] for s in formalized_before]


class Session:
    def __init__(self, port: int):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=60)
        self.buffer = b""
        self.next_id = 1
        self.call("session.authenticate", {"token": TOKEN})

    def call(self, method: str, params: dict) -> dict:
        request_id = self.next_id
        self.next_id += 1
        self.sock.sendall(json.dumps({"jsonrpc": "2.0", "id": request_id, "method": method, "params": params}).encode() + b"\n")
        while True:
            while b"\n" not in self.buffer:
                chunk = self.sock.recv(65536)
                if not chunk:
                    raise ConnectionError("server closed the session")
                self.buffer += chunk
            line, self.buffer = self.buffer.split(b"\n", 1)
            message = json.loads(line)
            if message.get("id") == request_id:
                return message


def scenario_dispatch(port: int) -> None:
    session = Session(port)
    reply = session.call("asgend.dispatch", {
        "subagent_id": "writer-1", "task": "Write the changelog entry for the parser. MOCK_REPORT_DEPS",
        "contract": {"inputs": ["parser diff"], "outputs": ["changelog entry"],
                     "acceptance": ["mentions the parser"], "constraints": ["one paragraph"]}})
    assert "result" in reply, reply
    result = reply["result"]
    assert result["status"] == "completed" and result["subagent_id"] == "writer-1" and result["timed_out"] is False, result
    assert result["solved"] is True and "writer-1 finished" in result["result"] and "contract: yes" in result["result"], result
    assert result["compaction"] == "compact-writer-1" and result["profile"]["agent"] == "flexible", result
    status = rpc(port, {"op": "status", "task_id": result["task_id"]})
    task_result = status["result"]
    assert task_result["decomposition"]["skipped"] is True and task_result["formalization_record"]["mode"] == "dispatch"
    assert task_result["formalization"][0]["contract"]["constraints"] == ["one paragraph"], task_result["formalization"]

    for bad, needle in (({"task": "x"}, "subagent_id"), ({"subagent_id": "a b", "task": "x"}, "subagent_id"),
                        ({"subagent_id": "a", "task": "x", "contract": {"inputs": "x"}}, "contract.inputs"),
                        ({"subagent_id": "a", "task": ""}, "task")):
        reply = session.call("asgend.dispatch", bad)
        assert "error" in reply and needle in reply["error"]["message"], (bad, reply)
    # timeout_seconds = 0 returns at once with the task id, for polling.
    reply = session.call("asgend.dispatch", {"subagent_id": "async-1", "task": "Summarize notes.", "timeout_seconds": 0})
    assert reply["result"]["timed_out"] is True and reply["result"]["task_id"], reply
    wait_task(port, reply["result"]["task_id"])


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="asgend-pipeline-") as tmp_name:
        tmp = Path(tmp_name)
        project = tmp / "project"
        project.mkdir()
        proc = integration.start_server(free_port(), tmp / "tasks.sqlite3", model_registry=REGISTRY,
                                        project_root=project, runtime_workers=2)
        try:
            for name, scenario in (("low skips loops", scenario_low), ("medium formalization", scenario_medium),
                                   ("high: dense questions, downscale, verification", scenario_high),
                                   ("invalid planner answer", scenario_invalid_planner_answer),
                                   ("resume formalized task", scenario_resume), ("asgend.dispatch", scenario_dispatch)):
                scenario(proc.test_port)
                print(f"[pipeline] {name}: ok", flush=True)
        finally:
            integration.stop_server(proc)
    print("task pipeline acceptance passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
