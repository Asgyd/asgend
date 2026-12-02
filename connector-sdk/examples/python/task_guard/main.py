#!/usr/bin/env python3
"""Task guard: three orchestrator hooks.

pre_classify  blocks tasks containing FORBIDDEN, appends a tag to tasks containing GUARD_TAG;
post_classify makes tasks containing MAKE_LOW class "low";
post_agent    signs every agent result.
"""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "python"))
from asgend_connector import Connector

conn = Connector("example.task-guard")


@conn.hook("pre_classify", priority=10)
def guard(task_id, payload):
    task = payload.get("task", "")
    if "FORBIDDEN" in task:
        return {"action": "block", "reason": "the task contains a forbidden marker"}
    if "GUARD_TAG" in task:
        return {"action": "modify", "patch": {"task": task + " [guarded]"}}
    return None


@conn.hook("post_classify")
def lower(task_id, payload):
    if "MAKE_LOW" in payload.get("task", ""):
        return {"action": "modify", "patch": {"class": "low"}}
    return None


@conn.hook("post_agent")
def sign(task_id, payload):
    return {"action": "modify", "patch": {"result": payload.get("result", "") + "\n-- checked by task guard"}}


conn.start()
conn.wait()
