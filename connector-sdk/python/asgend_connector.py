"""ASGEND Connector SDK for Python (standard library only).

A Connector talks JSON-RPC 2.0 with the ASGEND host over one connection:

* process transport - the host starts the Connector; stdin/stdout are the
  connection (ASGEND_CONNECTOR_TRANSPORT=stdio is set);
* external transport - the Connector connects to the host's Unix socket or
  TCP port and authenticates with the token from `asgend-cli connector approve`.

    from asgend_connector import Connector

    conn = Connector("example.hello")

    @conn.hook("pre_classify")
    def tag(task_id, payload):
        return {"action": "modify", "patch": {"task": payload["task"] + " (checked)"}}

    conn.start()                       # connect, connector.hello, register hooks
    conn.call("ui.panel.register", {"panel_id": "main", "title": "Hello", "kind": "text", "text": "Hi"})
    conn.wait()                        # serve host requests until shutdown

Methods and their schemas: docs/connector-sdk/reference/protocol.md.
"""
from __future__ import annotations

import concurrent.futures
import itertools
import json
import os
import socket
import sys
import threading
from typing import Any, Callable

SDK_VERSION = "1.0"

__all__ = ["Connector", "ConnectorError", "SDK_VERSION"]


class ConnectorError(Exception):
    """A JSON-RPC error answered by the host."""

    def __init__(self, code: int, message: str, data: Any = None):
        super().__init__(f"{code}: {message}")
        self.code, self.message, self.data = code, message, data


class _StdioStream:
    """stdin/stdout as one line-oriented connection (raw file descriptors:
    no buffered-reader lock is held by the reader thread at exit)."""

    def __init__(self) -> None:
        self._pending = b""

    def readline(self) -> bytes:
        while b"\n" not in self._pending:
            chunk = os.read(0, 65536)
            if not chunk:
                line, self._pending = self._pending, b""
                return line
            self._pending += chunk
        line, _, self._pending = self._pending.partition(b"\n")
        return line + b"\n"

    def write(self, data: bytes) -> None:
        view = memoryview(data)
        while view:
            written = os.write(1, view)
            view = view[written:]

    def close(self) -> None:
        pass


class _SocketStream:
    def __init__(self, sock: socket.socket) -> None:
        self._sock = sock
        self._file = sock.makefile("rb")

    def readline(self) -> bytes:
        return self._file.readline()

    def write(self, data: bytes) -> None:
        self._sock.sendall(data)

    def close(self) -> None:
        try:
            self._sock.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        self._sock.close()


class Connector:
    """One Connector connection.

    connector_id  the manifest id.
    token         external transport: the Connector token (or the host token);
                  default $ASGEND_CONNECTOR_TOKEN.
    socket_path   external transport over a Unix socket; default $ASGEND_SOCKET.
    host, port    external transport over TCP; default $ASGEND_HOST/$ASGEND_PORT.
    Without ASGEND_CONNECTOR_TRANSPORT=stdio and without socket or port, the
    Connector cannot connect and start() raises.
    """

    def __init__(self, connector_id: str, *, token: str | None = None, socket_path: str | None = None,
                 host: str | None = None, port: int | None = None, workers: int = 4) -> None:
        self.id = connector_id
        self.token = token if token is not None else os.environ.get("ASGEND_CONNECTOR_TOKEN")
        self.socket_path = socket_path or os.environ.get("ASGEND_SOCKET")
        self.host = host or os.environ.get("ASGEND_HOST", "127.0.0.1")
        env_port = os.environ.get("ASGEND_PORT")
        self.port = port or (int(env_port) if env_port else None)
        self.granted: list[str] = []
        self.session_id = ""
        self._stream: _StdioStream | _SocketStream | None = None
        self._write_lock = threading.Lock()
        self._ids = itertools.count(1)
        self._pending: dict[str, tuple[threading.Event, list]] = {}
        self._pending_lock = threading.Lock()
        self._handlers: dict[str, Callable[[dict], Any]] = {}
        self._hooks: dict[str, tuple[Callable[[str, dict], Any], int, int | None]] = {}
        self._event_handlers: list[Callable[[dict], None]] = []
        self._pool = concurrent.futures.ThreadPoolExecutor(max_workers=workers, thread_name_prefix="connector")
        self._reader: threading.Thread | None = None
        self._stopped = threading.Event()
        self.on("connector.ping")(lambda params: {})
        self.on("connector.shutdown")(self._on_shutdown)
        self.on("hook.invoke")(self._on_hook)

    # ---- registration of handlers ----

    def on(self, method: str) -> Callable:
        """Decorator: handle a host request (file.open, ui.command.run, node.complete,
        capability.invoke, sink.deliver, ...). The function receives params and
        returns the result object; raise ConnectorError to answer with an error."""
        def register(fn: Callable[[dict], Any]) -> Callable[[dict], Any]:
            self._handlers[method] = fn
            return fn
        return register

    def hook(self, name: str, *, priority: int = 0, timeout_ms: int | None = None) -> Callable:
        """Decorator: an orchestrator hook. The function gets (task_id, payload) and
        returns None (continue) or {"action": "modify", "patch": {...}} /
        {"action": "block", "reason": "..."}. Registered by start()."""
        def register(fn: Callable[[str, dict], Any]) -> Callable[[str, dict], Any]:
            self._hooks[name] = (fn, priority, timeout_ms)
            return fn
        return register

    def on_event(self, fn: Callable[[dict], None]) -> Callable[[dict], None]:
        """Decorator: receive events.event notifications (needs events.subscribe)."""
        self._event_handlers.append(fn)
        return fn

    # ---- connection ----

    def start(self) -> dict:
        """Connect, send connector.hello and register the declared hooks."""
        if os.environ.get("ASGEND_CONNECTOR_TRANSPORT") == "stdio":
            self._stream = _StdioStream()
        elif self.socket_path:
            sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            sock.connect(self.socket_path)
            self._stream = _SocketStream(sock)
        elif self.port:
            self._stream = _SocketStream(socket.create_connection((self.host, self.port)))
        else:
            raise RuntimeError("no transport: run under the host, or set ASGEND_SOCKET or ASGEND_PORT")
        self._reader = threading.Thread(target=self._read_loop, name="connector-reader", daemon=True)
        self._reader.start()
        hello: dict[str, Any] = {"id": self.id, "sdk_version": SDK_VERSION}
        if self.token and not isinstance(self._stream, _StdioStream):
            hello["token"] = self.token
        result = self.call("connector.hello", hello)
        self.granted = result.get("granted", [])
        self.session_id = result.get("session_id", "")
        for name, (_, priority, timeout_ms) in self._hooks.items():
            params: dict[str, Any] = {"hook": name, "priority": priority}
            if timeout_ms is not None:
                params["timeout_ms"] = timeout_ms
            self.call("hooks.register", params)
        return result

    def call(self, method: str, params: dict | None = None, timeout: float = 30.0) -> Any:
        """Call a host method and return its result; raises ConnectorError."""
        request_id = f"c{next(self._ids)}"
        event, slot = threading.Event(), []
        with self._pending_lock:
            self._pending[request_id] = (event, slot)
        self._send({"jsonrpc": "2.0", "id": request_id, "method": method, "params": params or {}})
        if not event.wait(timeout):
            with self._pending_lock:
                self._pending.pop(request_id, None)
            raise TimeoutError(f"{method}: no answer within {timeout} s")
        response = slot[0]
        if "error" in response:
            error = response["error"]
            raise ConnectorError(error.get("code", 0), error.get("message", ""), error.get("data"))
        return response.get("result")

    def notify(self, method: str, params: dict | None = None) -> None:
        self._send({"jsonrpc": "2.0", "method": method, "params": params or {}})

    def log(self, message: str, level: str = "info") -> None:
        self.call("connector.log", {"level": level, "message": message})

    def wait(self, timeout: float | None = None) -> bool:
        """Serve host requests until connector.shutdown or the connection closes."""
        return self._stopped.wait(timeout)

    def close(self) -> None:
        self._stopped.set()
        if self._stream:
            self._stream.close()
        self._pool.shutdown(wait=False, cancel_futures=True)

    # ---- internals ----

    def _send(self, message: dict) -> None:
        data = (json.dumps(message, ensure_ascii=False, separators=(",", ":")) + "\n").encode()
        with self._write_lock:
            if self._stream is None:
                raise RuntimeError("not connected")
            self._stream.write(data)

    def _read_loop(self) -> None:
        assert self._stream is not None
        while True:
            try:
                line = self._stream.readline()
            except (OSError, ValueError):
                break
            if not line:
                break
            try:
                message = json.loads(line)
            except json.JSONDecodeError:
                continue
            if "method" not in message:
                with self._pending_lock:
                    waiter = self._pending.pop(str(message.get("id")), None)
                if waiter:
                    waiter[1].append(message)
                    waiter[0].set()
            elif message["method"] == "events.event" and "id" not in message:
                for fn in self._event_handlers:
                    self._pool.submit(fn, message.get("params", {}))
            else:
                self._pool.submit(self._serve, message)
        self._stopped.set()
        with self._pending_lock:
            for event, slot in self._pending.values():
                slot.append({"error": {"code": -32000, "message": "connection closed"}})
                event.set()
            self._pending.clear()

    def _serve(self, message: dict) -> None:
        method, request_id = message["method"], message.get("id")
        handler = self._handlers.get(method)
        try:
            if handler is None:
                raise ConnectorError(-32601, f"no handler for {method}")
            result = handler(message.get("params") or {})
            response = {"jsonrpc": "2.0", "id": request_id, "result": result if result is not None else {}}
        except ConnectorError as exc:
            error = {"code": exc.code, "message": exc.message}
            if exc.data is not None:
                error["data"] = exc.data
            response = {"jsonrpc": "2.0", "id": request_id, "error": error}
        except Exception as exc:  # a failing handler answers with an error, never crashes the Connector
            response = {"jsonrpc": "2.0", "id": request_id, "error": {"code": -32603, "message": f"{type(exc).__name__}: {exc}"}}
        if request_id is not None:
            try:
                self._send(response)
            except OSError:
                pass
        if method == "connector.shutdown":
            self._stopped.set()

    def _on_shutdown(self, params: dict) -> dict:
        return {}

    def _on_hook(self, params: dict) -> dict:
        entry = self._hooks.get(params.get("hook", ""))
        if entry is None:
            return {"action": "continue"}
        answer = entry[0](params.get("task_id", ""), params.get("payload") or {})
        return answer if answer else {"action": "continue"}
