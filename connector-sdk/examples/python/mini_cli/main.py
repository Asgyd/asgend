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


print_lock = threading.Lock()


@conn.on_event
def show(event):
    if event.get("task_id") == task["id"]:
        with print_lock:
            print(f"[{event['type']}] {event.get('message', '')}", flush=True)
        if event["type"] in ("task_completed", "task_failed", "task_cancelled", "task_blocked"):
            done.set()


SHOWN = ["task_created", "task_classified", "agent_started", "agent_completed", "task_completed", "task_failed",
         "task_cancelled", "task_blocked"]

conn.start()
task["id"] = conn.call("task.submit", {"task": " ".join(sys.argv[1:]) or "hello"})["task_id"]
# This task's events from its start, only the kinds a terminal shows.
conn.call("events.subscribe", {"task_id": task["id"], "after_id": 0, "types": SHOWN})
status = {}
for _ in range(300):
    status = conn.call("task.status", {"task_id": task["id"]})
    if status.get("status") in FINAL:
        break
    done.wait(0.1)
done.wait(5)   # let the final event arrive before printing the summary
results = (status.get("result") or {}).get("agent_results") or []
with print_lock:
    print("STATUS", status.get("status"), flush=True)
    print("RESULT", results[0]["result"].replace("\n", " ") if results else "", flush=True)
conn.close()
