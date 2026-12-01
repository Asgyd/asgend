#!/usr/bin/env python3
"""Phase 1 acceptance: JSON-RPC 2.0 over TCP/UDS -> built-in mock model -> result.

Covers persistent sessions, session authentication, the durable event stream
(events.subscribe), JSON-RPC error codes, batches, notifications, the
multiple-questions flow and compatibility with the legacy {"op": ...} format.
"""
from __future__ import annotations

import importlib.util
import json
import socket
import sys
import tempfile
import time
from pathlib import Path

BINARY = Path(sys.argv[1]).resolve()
PROJECT = Path(sys.argv[2]).resolve()
TOKEN = "integration-secret"

script = PROJECT / "tests" / "integration.py"
saved_argv = sys.argv[:]
sys.argv = [str(script), str(BINARY), str(PROJECT)]
spec = importlib.util.spec_from_file_location("asgend_jsonrpc_integration", script)
integration = importlib.util.module_from_spec(spec)
spec.loader.exec_module(integration)
sys.argv = saved_argv

MOCK_REGISTRY = {
    "defaults": {"model_id": "mock-agent", "decision_model_id": "mock-decision", "analysis_model_id": "mock-agent"},
    "nodes": [{"id": "local", "name": "local", "type": "local", "enabled": True, "endpoint": "",
               "health_url": "", "api_key": "", "api_key_env": ""}],
    "models": [{"id": "mock-agent", "name": "Mock agent", "api_type": "mock", "enabled": True,
                "node_id": "local", "tier": "medium"}],
    "decision_models": [{"id": "mock-decision", "name": "Mock decision", "api_type": "mock", "enabled": True,
                         "node_id": "local", "tier": "decision"}],
}


class Session:
    """Line-delimited JSON-RPC 2.0 client over one persistent connection."""

    def __init__(self, sock: socket.socket):
        self.sock = sock
        self.sock.settimeout(10)
        self.buffer = b""
        self.next_id = 1
        self.notifications: list[dict] = []

    def send_raw(self, text: str) -> None:
        self.sock.sendall(text.encode() + b"\n")

    def read(self):
        while b"\n" not in self.buffer:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise ConnectionError("server closed the session")
            self.buffer += chunk
        line, self.buffer = self.buffer.split(b"\n", 1)
        return json.loads(line)

    def response(self, request_id):
        """Next response with this id; notifications are queued."""
        while True:
            message = self.read()
            if isinstance(message, dict) and message.get("method") == "events.event":
                self.notifications.append(message["params"])
                continue
            if isinstance(message, list) or message.get("id") == request_id:
                return message
            raise AssertionError(f"unexpected message {message}")

    def call(self, method: str, params: dict | None = None):
        request_id = self.next_id
        self.next_id += 1
        payload = {"jsonrpc": "2.0", "id": request_id, "method": method}
        if params is not None:
            payload["params"] = params
        self.send_raw(json.dumps(payload))
        return self.response(request_id)

    def result(self, method: str, params: dict | None = None):
        reply = self.call(method, params)
        assert "result" in reply, reply
        return reply["result"]

    def wait_event(self, predicate, timeout: float = 30.0) -> dict:
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            for event in self.notifications:
                if predicate(event):
                    return event
            message = self.read()
            assert message.get("method") == "events.event", message
            self.notifications.append(message["params"])
        raise AssertionError("event not received; got " + str([e.get("type") for e in self.notifications][-20:]))


def wait_status(session: Session, task_id: str, wanted: set[str]) -> dict:
    deadline = time.monotonic() + 30
    while time.monotonic() < deadline:
        status = session.result("task.status", {"task_id": task_id})
        if status["status"] in wanted:
            return status
        time.sleep(0.1)
    raise AssertionError(f"task {task_id} stuck in {status['status']}")


def main() -> None:
    with tempfile.TemporaryDirectory(prefix="asgend-jsonrpc-") as td:
        root = Path(td)
        port = integration.free_port()
        proc = integration.start_server(port, root / "tasks.sqlite3", model_registry=MOCK_REGISTRY, sandbox_enabled=False)
        try:
            tcp = Session(socket.create_connection(("127.0.0.1", port)))

            # Authentication is required because server.auth_token is set.
            denied = tcp.call("system.health")
            assert denied["error"]["code"] == -32001, denied
            assert tcp.call("session.authenticate", {"token": "wrong"})["error"]["code"] == -32001
            assert tcp.result("session.authenticate", {"token": TOKEN}) is True

            assert tcp.result("system.ping")["version"]
            health = tcp.result("system.health")
            assert health["ui_mode"] == "normal" and health["protocol"] == "jsonrpc-2.0", health
            assert "task.submit" in tcp.result("system.methods")["methods"]

            # Protocol errors.
            tcp.send_raw("{not json")
            assert tcp.read()["error"]["code"] == -32700
            assert tcp.call("no.such.method")["error"]["code"] == -32601
            tcp.send_raw(json.dumps({"jsonrpc": "2.0", "id": 99, "method": "task.status", "params": [1]}))
            assert tcp.response(99)["error"]["code"] == -32602
            tcp.send_raw(json.dumps({"jsonrpc": "1.0", "id": 98, "method": "system.ping"}))
            assert tcp.response(98)["error"]["code"] == -32600
            assert tcp.call("task.status", {"task_id": "missing-task-id"})["error"]["code"] == -32004
            assert tcp.call("task.submit", {"task": ""})["error"]["code"] == -32602

            # Notification: no response; the next call still lines up by id.
            tcp.send_raw(json.dumps({"jsonrpc": "2.0", "method": "system.ping"}))
            assert tcp.result("system.ping")["service"]

            # Batch with one notification yields exactly the two responses.
            tcp.send_raw(json.dumps([
                {"jsonrpc": "2.0", "id": "a", "method": "system.ping"},
                {"jsonrpc": "2.0", "method": "system.ping"},
                {"jsonrpc": "2.0", "id": "b", "method": "no.such.method"},
            ]))
            batch = tcp.read()
            assert isinstance(batch, list) and [r["id"] for r in batch] == ["a", "b"], batch
            assert "result" in batch[0] and batch[1]["error"]["code"] == -32601

            # Stream all events, then run a task through the mock model.
            subscribed = tcp.result("events.subscribe", {})
            assert subscribed["subscribed"] is True and isinstance(subscribed["cursor"], int)
            accepted = tcp.result("task.submit", {"task": "Summarize the release notes MOCK_THINKING", "priority": 7})
            task_id = accepted["task_id"]
            tcp.wait_event(lambda e: e["task_id"] == task_id and e["type"] == "llm_thinking_delta")
            tcp.wait_event(lambda e: e["task_id"] == task_id and e["type"] == "assistant_delta")
            done = tcp.wait_event(lambda e: e["task_id"] == task_id and e["type"] in ("task_completed", "task_failed"))
            assert done["type"] == "task_completed", done
            ids = [e["event_id"] for e in tcp.notifications]
            assert ids == sorted(ids) and len(ids) == len(set(ids)), "events must arrive once, in order"
            final = wait_status(tcp, task_id, {"completed", "completed_without_model"})
            assert final["status"] == "completed", final
            outputs = json.dumps(final["result"]["agent_results"])
            assert "Mock agent result" in outputs, outputs
            assert tcp.result("events.unsubscribe") is True

            # Resume from a cursor: a new subscription replays the task's durable events.
            replay = Session(socket.create_connection(("127.0.0.1", port)))
            replay.result("session.authenticate", {"token": TOKEN})
            replay.result("events.subscribe", {"task_id": task_id, "after_id": 0, "types": ["task_completed"]})
            event = replay.wait_event(lambda e: e["type"] == "task_completed")
            assert event["task_id"] == task_id and all(e["type"] == "task_completed" for e in replay.notifications)
            replay.sock.close()

            # Several questions at once over the Unix socket, answered together.
            uds = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            uds.connect(str(root / "runtime.sock"))
            unix = Session(uds)
            unix.result("session.authenticate", {"token": TOKEN})
            asked = unix.result("task.submit", {"task": "Deploy the service NEEDS_MULTIPLE_CLARIFICATIONS"})
            waiting = wait_status(unix, asked["task_id"], {"waiting_input", "failed"})
            assert waiting["status"] == "waiting_input", waiting
            questions = waiting["result"]["questions"]
            assert len(questions) == 2 and all(q["options"] for q in questions), questions
            unix.result("task.answer", {"task_id": asked["task_id"],
                                        "answer": "1. Locally on this device\n2. Full integration tests"})
            resumed = wait_status(unix, asked["task_id"], {"completed", "failed", "waiting_input"})
            assert resumed["status"] == "completed", resumed
            uds.close()
            tcp.sock.close()

            # Legacy {"op": ...} requests keep working (one reply, then close).
            legacy = integration.rpc(port, {"op": "status", "task_id": task_id}, token=TOKEN)
            assert legacy["ok"] is True and legacy["status"] == "completed", legacy
        finally:
            integration.stop_server(proc)
    print("JSON-RPC protocol and mock-model acceptance passed")


if __name__ == "__main__":
    main()
