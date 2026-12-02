#!/usr/bin/env python3
"""Protected MCP resource plus OAuth authorization server, standard library only.

Used by tests/test_mcp_oauth.py. One HTTP server on 127.0.0.1 plays both roles:

  POST /mcp                                   MCP 2026-07-28 endpoint; Bearer token required,
                                              otherwise 401 with WWW-Authenticate resource_metadata
  GET  /.well-known/oauth-protected-resource/mcp   RFC 9728 metadata
  GET  /.well-known/oauth-authorization-server     RFC 8414 metadata (PKCE S256)
  POST /register                              RFC 7591 dynamic client registration
  GET  /authorize                             consent is automatic: 302 to redirect_uri with code, state, iss
  POST /token                                 client_credentials, authorization_code (PKCE), refresh_token

Tokens are bound to the resource indicator (RFC 8707). State is reported at GET /stats.
"""
from __future__ import annotations

import base64
import hashlib
import json
import secrets
import sys
import threading
import urllib.parse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PORT = int(sys.argv[1])
ORIGIN = f"http://127.0.0.1:{PORT}"
RESOURCE = f"{ORIGIN}/mcp"
CLIENT_ID, CLIENT_SECRET = "svc-client", "svc-secret"
TOKEN_LIFETIME = 20          # below the client's 30 s margin: every use refreshes

lock = threading.Lock()
tokens: dict[str, str] = {}          # access token -> subject
refresh_tokens: dict[str, str] = {}
codes: dict[str, dict] = {}
clients: set[str] = {CLIENT_ID}
stats = {"unauthorized": 0, "grants": {}, "registered": 0, "bad_resource": 0}


def issue(subject: str, refresh: bool) -> dict:
    access = secrets.token_urlsafe(24)
    answer = {"access_token": access, "token_type": "Bearer", "expires_in": TOKEN_LIFETIME, "scope": "mcp"}
    with lock:
        tokens[access] = subject
        if refresh:
            token = secrets.token_urlsafe(24)
            refresh_tokens[token] = subject
            answer["refresh_token"] = token
    return answer


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *args):  # quiet
        pass

    def reply(self, code: int, body: dict | None = None, headers: dict | None = None):
        data = json.dumps(body).encode() if body is not None else b""
        self.send_response(code)
        for key, value in (headers or {}).items():
            self.send_header(key, value)
        if body is not None:
            self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def form(self) -> dict:
        length = int(self.headers.get("Content-Length") or 0)
        return {k: v[0] for k, v in urllib.parse.parse_qs(self.rfile.read(length).decode()).items()}

    def do_GET(self):
        url = urllib.parse.urlparse(self.path)
        if url.path == "/.well-known/oauth-protected-resource/mcp":
            return self.reply(200, {"resource": RESOURCE, "authorization_servers": [ORIGIN], "scopes_supported": ["mcp"]})
        if url.path == "/.well-known/oauth-authorization-server":
            return self.reply(200, {"issuer": ORIGIN, "authorization_endpoint": f"{ORIGIN}/authorize",
                                    "token_endpoint": f"{ORIGIN}/token", "registration_endpoint": f"{ORIGIN}/register",
                                    "code_challenge_methods_supported": ["S256"],
                                    "grant_types_supported": ["authorization_code", "client_credentials", "refresh_token"]})
        if url.path == "/authorize":
            q = {k: v[0] for k, v in urllib.parse.parse_qs(url.query).items()}
            ok = (q.get("response_type") == "code" and q.get("client_id") in clients and
                  q.get("code_challenge_method") == "S256" and q.get("resource") == RESOURCE and
                  q.get("redirect_uri", "").startswith("http://127.0.0.1:"))
            if not ok:
                return self.reply(400, {"error": "invalid_request", "query": q})
            code = secrets.token_urlsafe(16)
            with lock:
                codes[code] = {"challenge": q["code_challenge"], "redirect_uri": q["redirect_uri"], "client": q["client_id"]}
            target = q["redirect_uri"] + "?" + urllib.parse.urlencode({"code": code, "state": q["state"], "iss": ORIGIN})
            return self.reply(302, None, {"Location": target})
        if url.path == "/stats":
            with lock:
                return self.reply(200, stats)
        self.reply(404, {"error": "not found"})

    def do_POST(self):
        url = urllib.parse.urlparse(self.path)
        if url.path == "/register":
            body = json.loads(self.rfile.read(int(self.headers.get("Content-Length") or 0)) or b"{}")
            client = "dcr-" + secrets.token_hex(4)
            with lock:
                clients.add(client)
                stats["registered"] += 1
            return self.reply(201, {"client_id": client, "redirect_uris": body.get("redirect_uris", [])})
        if url.path == "/token":
            return self.token()
        if url.path == "/mcp":
            return self.mcp()
        self.reply(404, {"error": "not found"})

    def token(self):
        form = self.form()
        grant = form.get("grant_type", "")
        with lock:
            stats["grants"][grant] = stats["grants"].get(grant, 0) + 1
        if form.get("resource") != RESOURCE:
            with lock:
                stats["bad_resource"] += 1
            return self.reply(400, {"error": "invalid_target"})
        if grant == "client_credentials":
            auth = self.headers.get("Authorization", "")
            expected = "Basic " + base64.b64encode(f"{CLIENT_ID}:{CLIENT_SECRET}".encode()).decode()
            if auth != expected:
                return self.reply(401, {"error": "invalid_client"})
            return self.reply(200, issue("service", refresh=False))
        if grant == "authorization_code":
            with lock:
                entry = codes.pop(form.get("code", ""), None)
            verifier = form.get("code_verifier", "")
            challenge = base64.urlsafe_b64encode(hashlib.sha256(verifier.encode()).digest()).rstrip(b"=").decode()
            if not entry or entry["challenge"] != challenge or entry["redirect_uri"] != form.get("redirect_uri") \
                    or entry["client"] != form.get("client_id"):
                return self.reply(400, {"error": "invalid_grant"})
            return self.reply(200, issue("user", refresh=True))
        if grant == "refresh_token":
            with lock:
                subject = refresh_tokens.pop(form.get("refresh_token", ""), None)
            if not subject:
                return self.reply(400, {"error": "invalid_grant"})
            return self.reply(200, issue(subject, refresh=True))
        self.reply(400, {"error": "unsupported_grant_type"})

    def mcp(self):
        message = json.loads(self.rfile.read(int(self.headers.get("Content-Length") or 0)) or b"{}")
        auth = self.headers.get("Authorization", "")
        with lock:
            subject = tokens.get(auth[7:]) if auth.startswith("Bearer ") else None
            if subject is None:
                stats["unauthorized"] += 1
        if subject is None:
            challenge = (f'Bearer resource_metadata="{ORIGIN}/.well-known/oauth-protected-resource/mcp", '
                         f'scope="mcp"')
            return self.reply(401, {"error": "unauthorized"}, {"WWW-Authenticate": challenge})
        if "id" not in message:
            return self.reply(202)
        method = message.get("method")
        if method == "server/discover":
            result = {"supportedVersions": ["2026-07-28"], "capabilities": {"tools": {}},
                      "_meta": {"io.modelcontextprotocol/serverInfo": {"name": "oauth-mock", "version": "1"}}}
        elif method == "tools/list":
            result = {"tools": [{"name": "whoami", "description": "Report the authorized subject.",
                                 "inputSchema": {"type": "object", "properties": {}}}]}
        elif method == "tools/call":
            result = {"content": [{"type": "text", "text": f"subject:{subject}"}], "isError": False}
        else:
            return self.reply(200, {"jsonrpc": "2.0", "id": message["id"],
                                    "error": {"code": -32601, "message": "method not found"}})
        result["resultType"] = "complete"
        self.reply(200, {"jsonrpc": "2.0", "id": message["id"], "result": result})


ThreadingHTTPServer(("127.0.0.1", PORT), Handler).serve_forever()
