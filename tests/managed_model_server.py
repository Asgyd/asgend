#!/usr/bin/env python3
"""Small OpenAI-compatible HTTP process used to test managed model startup/routing."""
import argparse
import json
import re
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

parser = argparse.ArgumentParser()
parser.add_argument("--port", type=int, required=True)
parser.add_argument("--tag", required=True)
parser.add_argument("--requests", required=True)
args = parser.parse_args()

STEPS = [
    {"title": "Inspect inputs", "instruction": "Inspect the task and its constraints.", "acceptance_criteria": "Inputs and constraints are listed."},
    {"title": "Implement change", "instruction": "Implement the requested change and report what was done.", "acceptance_criteria": "Implementation is described concretely."},
    {"title": "Verify output", "instruction": "Run relevant verification and report limitations.", "acceptance_criteria": "Verification outcome is recorded."},
]

def planning_answer(system_text, prompt):
    """Deterministic answers for the planning-model and routing instructions (phase 4)."""
    import re as _re
    if "Instruction: formalize" in system_text:
        steps_text = prompt.split("## Reviewed steps", 1)[-1].split("## Answer", 1)[0].strip()
        try:
            steps = json.loads(steps_text)
        except ValueError:
            steps = []
        subtasks = [{"title": s.get("title", "Step"), "task": s.get("instruction", s.get("title", "Step")),
                     "kind": "routine", "depends_on": [i - 1] if i else [],
                     "contract": {"inputs": [], "outputs": [s.get("title", "Step")],
                                  "acceptance": [s.get("acceptance_criteria", "Done.")], "constraints": []}}
                    for i, s in enumerate(steps if isinstance(steps, list) else [])]
        return {"subtasks": subtasks}
    if "Instruction: route_agent" in system_text:
        return {"tier": "medium", "rationale": "deterministic test routing"}
    if "Instruction: check_downscale" in system_text:
        return {"feasible": True, "reason": "deterministic test check"}
    if "Instruction: final_verification" in system_text:
        return {"passed": True, "summary": "deterministic test verification", "issues": []}
    return None

class Handler(BaseHTTPRequestHandler):
    def do_GET(self):
        if self.path in ("/health", "/v1/models"):
            body = b'{"ok":true}'
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        else:
            self.send_error(404)

    def do_POST(self):
        size = int(self.headers.get("Content-Length", "0"))
        request = json.loads(self.rfile.read(size).decode("utf-8"))
        messages = request.get("messages", [])
        system = next((m.get("content", "") for m in messages if m.get("role") == "system"), "")
        user = next((m.get("content", "") for m in reversed(messages) if m.get("role") == "user"), "")
        log_entry = {"tag": args.tag, "model": request.get("model"), "purpose": "agent"}
        log_entry["memory_probe_in_context"] = "ASGEND_MEMORY_CONTEXT_INTEGRATION_PROBE" in system
        log_entry["memory_document_in_context"] = "project-memory-proof.md" in system
        log_entry["auto_resource_v1_in_context"] = "ASGEND_AUTO_RESOURCE_DISCOVERY_V1" in system
        log_entry["auto_resource_refresh_v2_in_context"] = "ASGEND_AUTO_RESOURCE_REFRESH_V2" in system
        log_entry["auto_project_refresh_v2_in_context"] = "ASGEND_AUTO_PROJECT_REFRESH_V2" in system
        planned = planning_answer(system, user)
        if planned is not None:
            content = json.dumps(planned)
            log_entry.update({"purpose": "planning", "instruction": re.search(r"Instruction: ([a-z_]+)", system).group(1)})
        elif "Instruction: classify_task" in system:
            task = user.split("## Task", 1)[-1].split("## Task types", 1)[0]
            lowered = task.lower()
            planning = any(w in lowered for w in ("plan", "architecture", "design", "trade-off", "compare"))
            coding = any(w in lowered for w in ("implement", "code", "fix"))
            # Execution tier: coding needs medium; pure planning high; the rest fast.
            tier = "medium" if coding else ("high" if planning else "fast")
            task_class = "high" if planning else ("medium" if coding else "low")
            content = json.dumps({"class": task_class, "type": "code_writing" if coding else ("plan" if planning else "summary"),
                                  "tier": tier, "rationale": "deterministic integration-test classifier"})
            log_entry.update({"purpose": "classifier", "tier": tier})
        elif "Instruction: select_" in system:
            # One of the four parallel profile selections (spec §4.3). A catalog entry
            # is chosen when its file stem or an upper-case marker from its preview
            # occurs in the task; select_mcp grants every live server.
            kind = re.search(r"Instruction: (select_[a-z_]+)", system).group(1)
            task = user.split("## Task", 1)[-1].split("## Classification", 1)[0]
            entries = re.split(r"^### FILE: ", user.split("## Catalog", 1)[-1], flags=re.MULTILINE)[1:]
            limit = int((re.search(r'"maxItems":(\d+)', user) or [0, 8])[1])
            selected = []
            for entry in entries:
                path, _, body = entry.partition("\n")
                stem = path.rsplit("/", 1)[-1].removesuffix(".md")
                markers = set(re.findall(r"[A-Z][A-Z0-9_]{11,}", body)) & set(re.findall(r"[A-Z][A-Z0-9_]{11,}", task))
                if kind == "select_mcp" or (stem not in ("SKILL", "README") and stem in task) or markers:
                    selected.append(path)
            content = json.dumps({"selected": selected[:limit], "reason": "deterministic integration-test selector"})
            log_entry.update({"purpose": "resource_selector", "instruction": kind, "selected": selected[:limit],
                              "catalog_files": [e.partition("\n")[0] for e in entries]})
        elif "clarification stage of a task decomposition loop" in system:
            needs_question = "NEEDS_CLARIFICATION" in user and "User clarifications:" not in user
            questions = ([{"question": "Which environment should be targeted?", "options": [
                {"id": "local", "label": "Local device"}, {"id": "lan", "label": "Local network"}]}] if needs_question else [])
            content = json.dumps({"title": "Review ASGEND task editor and safely preserve existing project history",
                                  "goal": "Implement requested change", "known_information": ["Task provided"],
                                  "questions": questions, "assumptions": [], "constraints": [],
                                  "clarification_needed": "NEEDS_CLARIFICATION" in user})
            log_entry.update({"purpose": "clarification"})
        elif "stage 2 of a task decomposition loop" in system or "independent quality reviewer" in system:
            obj = {"steps": STEPS}
            if "independent quality reviewer" in system:
                obj["review"] = {"score": 9, "summary": "All requirements have verifiable criteria.", "issues": [], "changes": []}
            content = json.dumps(obj)
            log_entry.update({"purpose": "decomposition" if "stage 2 of a task decomposition loop" in system else "quality_review"})
        elif "AGENT_INPUT_NEEDED" in user and "User clarifications:" not in user and "Implement" in user:
            content = json.dumps({"type": "question", "question": {
                "question": "Which implementation strategy should I use?",
                "options": [{"id": "minimal", "label": "Smallest safe change"},
                            {"id": "modular", "label": "More modular implementation"}]}})
            log_entry.update({"purpose": "agent_question"})
        else:
            content = f"managed model reply from {args.tag}"
            log_entry.update({"purpose": "agent"})
        with Path(args.requests).open("a", encoding="utf-8") as stream:
            stream.write(json.dumps(log_entry, ensure_ascii=False) + "\n")
        body = json.dumps({"choices": [{"index": 0, "message": {"role": "assistant", "content": content}, "finish_reason": "stop"}]}).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, fmt, *values):
        return

ThreadingHTTPServer(("127.0.0.1", args.port), Handler).serve_forever()
