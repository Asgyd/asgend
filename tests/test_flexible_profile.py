#!/usr/bin/env python3
"""Phase 3 acceptance: classification and the flexible agent profile.

Spec §4.2–§4.3, §6: the orchestrator classifies the task (class, type, tier),
runs four independent selections in parallel (skills, system prompts, MCP,
knowledge) with templates whose {{FILES}} come from the live directories,
validates every decision-model answer against its JSON schema, retries with
the reason and falls back to BM25; the agent is assembled per task.

Scenarios:
  1. built-in mock decision model: profile from folder files, JSON valid;
     selected skill/prompt/knowledge reach the agent, MCP grants only the
     selected server's functions; agent-creation RPC is gone;
  2. invalid answers: a retry fixes them, persistent ones fall back to BM25;
  3. no decision model: heuristic classification and local BM25;
  4. a slow HTTP decision model: the four selections overlap in time;
  5. large catalog: BM25 preselection limits {{FILES}}; a file added after
     start is picked up without restart.
"""
from __future__ import annotations

import importlib.util
import json
import re
import shutil
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

BINARY = Path(sys.argv[1]).resolve()
PROJECT = Path(sys.argv[2]).resolve()

script = PROJECT / "tests" / "integration.py"
saved_argv = sys.argv[:]
sys.argv = [str(script), str(BINARY), str(PROJECT)]
spec = importlib.util.spec_from_file_location("asgend_profile_integration", script)
integration = importlib.util.module_from_spec(spec)
spec.loader.exec_module(integration)
sys.argv = saved_argv
rpc, free_port, wait_for = integration.rpc, integration.free_port, integration.wait_for

CLASSES, TIERS = {"low", "medium", "high"}, {"ultra-fast", "fast", "medium", "high"}
KINDS = ("skills", "system_prompts", "mcp", "knowledge")
MODES = {"model", "fallback_bm25", "local_bm25", "empty_catalog"}


def node():
    return {"id": "local", "name": "local", "type": "local", "enabled": True, "endpoint": "",
            "health_url": "", "api_key": "", "api_key_env": ""}


def mock_registry(with_decision=True):
    registry = {
        "defaults": {"model_id": "mock-agent", "decision_model_id": "mock-decision" if with_decision else "",
                     "analysis_model_id": "mock-agent"},
        "nodes": [node()],
        "models": [{"id": "mock-agent", "name": "Mock agent", "api_type": "mock", "enabled": True,
                    "node_id": "local", "tier": "medium"}],
        "decision_models": [],
    }
    if with_decision:
        registry["decision_models"].append({"id": "mock-decision", "name": "Mock decision", "api_type": "mock",
                                            "enabled": True, "node_id": "local", "tier": "decision"})
    return registry


def project_dir(root: Path) -> Path:
    """An empty project root, separate from the configuration and resources."""
    path = root / "project"
    path.mkdir(exist_ok=True)
    return path


def make_resources(root: Path) -> dict:
    """A small catalog of each kind, plus the instruction templates."""
    dirs = {name: root / name for name in ("skills", "system_prompts", "mcp", "knowledge")}
    files = {
        "skills/c_language/testing/unit_tests.md": "---\ntitle: C unit tests\ndescription: Write unit tests for C modules.\n---\nUse assert-based tests. SKILL_MARKER_TESTING\n",
        "skills/c_language/style/naming.md": "---\ntitle: C naming\ndescription: Naming rules for C.\n---\nsnake_case everywhere.\n",
        "skills/finance/npv.md": "# NPV evaluation\nDiscount cash flows to compare projects.\n",
        "system_prompts/security_review.md": "# Security reviewer\nYou review for vulnerabilities. PROMPT_MARKER_SECURITY\n",
        "system_prompts/coding_style.md": "# Coding style\nPrefer small modules.\n",
        "knowledge/project-principles.md": "# Project principles\nAll modules are written in C11. KNOWLEDGE_MARKER_PRINCIPLES\n",
        "knowledge/release-process.md": "# Release process\nTag, build, sign.\n",
        "mcp/testserver.md": "---\ntitle: Test server\ndescription: Echo and resources for tests.\nserver: testserver\n---\n# testserver\nEchoes text.\n",
    }
    for rel, text in files.items():
        path = root / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")
    dirs["instructions"] = root / "instructions"  # seeded by the daemon from its built-in templates
    return dirs


MCP_SERVERS = [{"name": "testserver", "command": sys.executable,
                "args": [str(PROJECT / "tests" / "mock_mcp_server.py")], "timeout_seconds": 5}]


def submit_and_wait(port: int, task: str, timeout: float = 30) -> tuple[dict, list[dict]]:
    accepted = rpc(port, {"op": "submit", "task": task})
    assert accepted.get("ok"), accepted
    task_id = accepted["task_id"]
    final = wait_for(lambda: (lambda s: s if s.get("status") in ("completed", "completed_without_model", "failed",
                                                                   "waiting_input", "cancelled") else None)(
        rpc(port, {"op": "status", "task_id": task_id})), timeout=timeout, label=f"task {task_id} finishes")
    events = rpc(port, {"op": "events", "task_id": task_id, "limit": 1000})["events"]
    return final, events


def event(events: list[dict], kind: str) -> dict:
    found = [e for e in events if e.get("type") == kind]
    assert found, f"no {kind} event in {[e.get('type') for e in events]}"
    return found[-1]["payload"]


def catalog(dirs: dict, kind: str) -> set[str]:
    base = dirs[kind]
    pattern = "*.md" if kind == "mcp" else "**/*.md"
    return {str(p.relative_to(base)) for p in base.glob(pattern)}


def assert_profile_valid(profile: dict, dirs: dict, live_mcp_servers: set[str]) -> None:
    """The profile record matches its schema and only names catalog files."""
    for key in ("agent", "class", "type", "tier", "model_id", "selections", "capabilities"):
        assert key in profile, (key, profile)
    assert profile["agent"] == "flexible"
    assert profile["class"] in CLASSES and profile["tier"] in TIERS, profile
    assert isinstance(profile["capabilities"], list)
    for kind in KINDS:
        sel = profile["selections"][kind]
        assert sel["mode"] in MODES, sel
        assert isinstance(sel["selected"], list) and isinstance(sel["reason"], str), sel
        assert isinstance(sel["attempts"], int) and sel["attempts"] >= 0, sel
        assert sel["candidates"] <= sel["catalog_size"], sel
        assert len(set(sel["selected"])) == len(sel["selected"]), sel
        allowed = {f"{s}.md" for s in live_mcp_servers} if kind == "mcp" else catalog(dirs, kind)
        assert set(sel["selected"]) <= allowed, (kind, sel["selected"], allowed)


def scenario_mock_decision(tmp: Path) -> None:
    dirs = make_resources(tmp / "res")
    proc = integration.start_server(free_port(), tmp / "a.sqlite3", project_root=project_dir(tmp), model_registry=mock_registry(),
                                    resource_dirs=dirs, mcp_servers=MCP_SERVERS)
    try:
        port = proc.test_port
        # The instruction templates were seeded into the configured directory.
        for name in ("classify_task.md", "select_skills.md", "select_system_prompt.md", "select_mcp.md",
                     "select_knowledge.md", "agent_base.md", "task_types/testing.md"):
            assert (dirs["instructions"] / name).is_file(), name
        task = ("Write unit_tests for the parser and do a security_review; follow project-principles; "
                "verify with testserver. MOCK_CLASS=low MOCK_TYPE=testing MOCK_TIER=fast MOCK_CALL:mcp__testserver__echo")
        final, events = submit_and_wait(port, task)
        assert final["status"] == "completed", final
        classified = event(events, "task_classified")
        assert (classified["class"], classified["type"], classified["tier"], classified["mode"]) == \
            ("low", "testing", "fast", "model"), classified
        profile = event(events, "profile_selected")
        assert_profile_valid(profile, dirs, {"testserver"})
        sel = profile["selections"]
        assert sel["skills"]["selected"] == ["c_language/testing/unit_tests.md"], sel["skills"]
        assert sel["system_prompts"]["selected"] == ["security_review.md"], sel["system_prompts"]
        assert sel["knowledge"]["selected"] == ["project-principles.md"], sel["knowledge"]
        assert sel["mcp"]["selected"] == ["testserver.md"], sel["mcp"]
        assert all(sel[k]["mode"] == "model" and sel[k]["attempts"] == 1 for k in KINDS), sel
        assert profile["capabilities"] and all(c.startswith("mcp__testserver__") for c in profile["capabilities"]), profile
        # The agent used a function of the selected server.
        calls = [e for e in events if e.get("type") == "function_call_completed"]
        assert calls and calls[0]["payload"]["function"] == "mcp__testserver__echo" and calls[0]["payload"]["ok"], calls
        result = final.get("result")
        result = json.loads(result) if isinstance(result, str) else result
        assert result["profile"]["agent"] == "flexible" and result["classification"]["class"] == "low", result.keys()
        step = result["formalization"][0]
        assert step["agent_id"] == "flexible" and step["skills"] == ["c_language/testing/unit_tests.md"], step
        assert step["capabilities"] == profile["capabilities"], step
        # Selected files reach the agent's context; unselected ones do not.
        final, events = submit_and_wait(port, "Write unit_tests with a security_review per project-principles. MOCK_REPORT_CONTEXT MOCK_CLASS=low")
        reply = [e["payload"]["content"] for e in events if e.get("type") == "agent_message"][-1]
        for marker in ("SKILL_MARKER_TESTING", "PROMPT_MARKER_SECURITY", "KNOWLEDGE_MARKER_PRINCIPLES"):
            assert marker in reply, (marker, reply)
        names = {"c_language/style/naming.md", "coding_style.md", "release-process.md"}
        profile = event(events, "profile_selected")
        assert not names & {p for k in KINDS for p in profile["selections"][k]["selected"]}, profile
        # No pre-created agents: the RPC and the HTTP endpoint are gone; an "agent" field is ignored.
        reply = rpc(port, {"op": "list_agents"})
        assert not reply.get("ok"), reply
        ignored = rpc(port, {"op": "submit", "task": "Say hello. MOCK_CLASS=low MOCK_TYPE=summary MOCK_TIER=ultra-fast",
                             "agent": "generalist"})
        assert ignored.get("ok"), ignored
        status = rpc(port, {"op": "resources"})
        assert status["selection"] == "decision_model_parallel", status
        assert set(status["files"]["task_types"]) >= {"testing.md", "code_writing.md", "summary.md"}, status
    finally:
        integration.stop_server(proc)


def scenario_invalid_answers(tmp: Path) -> None:
    dirs = make_resources(tmp / "res")
    proc = integration.start_server(free_port(), tmp / "b.sqlite3", project_root=project_dir(tmp), model_registry=mock_registry(),
                                    resource_dirs=dirs, mcp_servers=MCP_SERVERS)
    try:
        port = proc.test_port
        _, events = submit_and_wait(port, "Write unit_tests. MOCK_SELECT_INVALID MOCK_INVALID_CLASSIFICATION")
        classified = event(events, "task_classified")
        assert classified["mode"] == "model" and classified["attempts"] == 2, classified
        profile = event(events, "profile_selected")
        assert_profile_valid(profile, dirs, {"testserver"})
        for kind in KINDS:
            sel = profile["selections"][kind]
            assert sel["mode"] == "model" and sel["attempts"] == 2, (kind, sel)
        assert profile["selections"]["skills"]["selected"] == ["c_language/testing/unit_tests.md"], profile

        _, events = submit_and_wait(port, "Write unit_tests for the C parser. MOCK_SELECT_ALWAYS_INVALID")
        profile = event(events, "profile_selected")
        assert_profile_valid(profile, dirs, {"testserver"})
        skills = profile["selections"]["skills"]
        assert skills["mode"] == "fallback_bm25" and skills["attempts"] == 3, skills  # 1 + selection_retries(2)
        assert "not a path from the catalog" in skills["error"], skills
        assert "c_language/testing/unit_tests.md" in skills["selected"], skills
    finally:
        integration.stop_server(proc)


def scenario_without_decision_model(tmp: Path) -> None:
    dirs = make_resources(tmp / "res")
    proc = integration.start_server(free_port(), tmp / "c.sqlite3", project_root=project_dir(tmp), model_registry=mock_registry(with_decision=False),
                                    resource_dirs=dirs)
    try:
        final, events = submit_and_wait(proc.test_port, "Summarize the release process notes into key points.")
        assert final["status"] == "completed", final
        classified = event(events, "task_classified")
        assert classified["mode"] == "heuristic" and classified["type"] == "summary", classified
        assert classified["class"] in CLASSES and classified["tier"] in TIERS, classified
        profile = event(events, "profile_selected")
        assert_profile_valid(profile, dirs, set())
        assert profile["selections"]["knowledge"]["mode"] == "local_bm25", profile
        assert "release-process.md" in profile["selections"]["knowledge"]["selected"], profile
        assert profile["selections"]["mcp"]["mode"] == "empty_catalog" and profile["capabilities"] == [], profile
    finally:
        integration.stop_server(proc)


class SlowDecisionHandler(BaseHTTPRequestHandler):
    """OpenAI-compatible decision model: 0.6 s per answer, records concurrency."""
    lock = threading.Lock()
    in_flight = 0
    peak_select = 0
    select_windows: list[tuple[float, float]] = []

    def log_message(self, *args):
        pass

    def do_GET(self):
        self._reply({"data": []})

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers.get("Content-Length", "0"))) or b"{}")
        messages = body.get("messages", [])
        system = next((m["content"] for m in messages if m.get("role") == "system"), "")
        prompt = next((m["content"] for m in messages if m.get("role") == "user"), "")
        is_select = "Instruction: select_" in system
        started = time.monotonic()
        with type(self).lock:
            type(self).in_flight += 1
            if is_select:
                type(self).peak_select = max(type(self).peak_select, type(self).in_flight)
        time.sleep(0.6)
        with type(self).lock:
            type(self).in_flight -= 1
            if is_select:
                type(self).select_windows.append((started, time.monotonic()))
        if "Instruction: classify_task" in system:
            answer = {"class": "medium", "type": "code_writing", "tier": "medium", "rationale": "http mock"}
        elif is_select:
            paths = re.findall(r"^### FILE: (.+)$", prompt, flags=re.MULTILINE)
            answer = {"selected": paths[:1], "reason": "first catalog entry"}
        else:
            answer = {"note": "unused"}
        self._reply({"choices": [{"index": 0, "message": {"role": "assistant", "content": json.dumps(answer)},
                                  "finish_reason": "stop"}]})

    def _reply(self, payload):
        data = json.dumps(payload).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)


def scenario_parallel_selection(tmp: Path) -> None:
    dirs = make_resources(tmp / "res")
    http_port = free_port()
    server = ThreadingHTTPServer(("127.0.0.1", http_port), SlowDecisionHandler)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    registry = mock_registry(with_decision=False)
    registry["defaults"]["decision_model_id"] = "http-decision"
    registry["decision_models"] = [{
        "id": "http-decision", "name": "HTTP decision", "enabled": True, "node_id": "local", "tier": "decision",
        "api_type": "openai_compatible", "base_url": f"http://127.0.0.1:{http_port}/v1",
        "health_url": f"http://127.0.0.1:{http_port}/v1/models", "model_name": "d1", "api_key": "",
        "request_timeout_seconds": 10}]
    proc = integration.start_server(free_port(), tmp / "d.sqlite3", project_root=project_dir(tmp), model_registry=registry, resource_dirs=dirs,
                                    mcp_servers=MCP_SERVERS)
    try:
        before = time.monotonic()
        _, events = submit_and_wait(proc.test_port, "Write unit tests for the C parser.", timeout=40)
        profile = event(events, "profile_selected")
        assert_profile_valid(profile, dirs, {"testserver"})
        assert all(profile["selections"][k]["mode"] == "model" for k in KINDS), profile
        # One profile for the task and one per formalized subtask; the four
        # selections of each profile are in flight at once (~0.6 s, not ~2.4 s).
        windows = sorted(SlowDecisionHandler.select_windows)
        assert len(windows) >= 4 and len(windows) % 4 == 0, windows
        assert SlowDecisionHandler.peak_select == 4, SlowDecisionHandler.peak_select
        for group in range(0, len(windows), 4):
            batch = windows[group:group + 4]
            span = max(end for _, end in batch) - min(start for start, _ in batch)
            assert span < 1.5, (group, span)
        span = max(end for _, end in windows[:4]) - min(start for start, _ in windows[:4])
        print(f"four selections: peak concurrency {SlowDecisionHandler.peak_select}, span {span:.2f}s "
              f"(sequential would be {0.6 * 4:.1f}s); task took {time.monotonic() - before:.1f}s")
    finally:
        integration.stop_server(proc)
        server.shutdown()


def scenario_large_catalog(tmp: Path) -> None:
    dirs = make_resources(tmp / "res")
    for i in range(30):
        (dirs["skills"] / "bulk" / f"topic_{i:02d}.md").parent.mkdir(parents=True, exist_ok=True)
        (dirs["skills"] / "bulk" / f"topic_{i:02d}.md").write_text(f"# Topic {i}\nUnrelated filler {i}.\n")
    config_patch = {"catalog_max_files": 8}
    proc = integration.start_server(free_port(), tmp / "e.sqlite3", project_root=project_dir(tmp), model_registry=mock_registry(),
                                    resource_dirs=dirs, orchestrator=config_patch)
    try:
        port = proc.test_port
        _, events = submit_and_wait(port, "Write unit_tests for the parser.")
        skills = event(events, "profile_selected")["selections"]["skills"]
        assert skills["catalog_size"] == 33 and skills["candidates"] == 8, skills
        assert skills["selected"] == ["c_language/testing/unit_tests.md"], skills  # BM25 kept it among the 8
        # Directories are live: a file added now is used by the next task.
        (dirs["skills"] / "rust").mkdir()
        (dirs["skills"] / "rust" / "borrowck.md").write_text("# Borrow checker\nFix borrowck errors.\n")
        _, events = submit_and_wait(port, "Fix the borrowck error in the parser.")
        skills = event(events, "profile_selected")["selections"]["skills"]
        assert skills["catalog_size"] == 34 and "rust/borrowck.md" in skills["selected"], skills
    finally:
        integration.stop_server(proc)


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="asgend-profile-") as tmp_name:
        tmp = Path(tmp_name)
        for name, scenario in (("mock decision model", scenario_mock_decision),
                               ("invalid answers", scenario_invalid_answers),
                               ("no decision model", scenario_without_decision_model),
                               ("parallel selections", scenario_parallel_selection),
                               ("large catalog", scenario_large_catalog)):
            work = tmp / name.replace(" ", "_")
            work.mkdir()
            scenario(work)
            print(f"[profile] {name}: ok", flush=True)
            shutil.rmtree(work, ignore_errors=True)
    print("flexible agent profile acceptance passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
