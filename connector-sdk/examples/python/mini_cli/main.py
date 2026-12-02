#!/usr/bin/env python3
"""Mini CLI: submit a task, follow its events, print the result.

    ASGEND_SOCKET=/path/to/runtime.sock ASGEND_CONNECTOR_TOKEN=<token> python3 main.py "task text"
"""
import sys
import threading
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "python"))
from asgend_connector import Connector

FINAL = {"completed", "completed_without_model", "failed", "cancelled", "waiting_input"}
conn = Connector("example.mini-cli")
done = threading.Event()
task = {"id": None}


@conn.on_event
def show(event):
    if event.get("task_id") == task["id"]:
        print(f"[{event['type']}] {event.get('message', '')}", flush=True)
        if event["type"] in ("task_completed", "task_failed", "task_cancelled"):
            done.set()


conn.start()
conn.call("events.subscribe", {})
task["id"] = conn.call("task.submit", {"task": " ".join(sys.argv[1:]) or "hello"})["task_id"]
status = {}
for _ in range(300):
    status = conn.call("task.status", {"task_id": task["id"]})
    if status.get("status") in FINAL:
        break
    done.wait(0.1)
done.wait(5)   # let the final event arrive before printing the summary
print("STATUS", status.get("status"))
results = (status.get("result") or {}).get("agent_results") or []
print("RESULT", results[0]["result"] if results else "")
conn.close()
