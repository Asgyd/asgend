#!/usr/bin/env python3
"""Acceptance of phase 7: sandbox, checkpoints and rollbacks (spec §13.2, §20).

Library level (asgend-sandbox, the shared execution library from the CLI):
  * rollback test: create -> modify -> roll back -> identical tree (contents,
    modes, symlinks, empty and read-only directories, type changes);
    the rollback itself is undoable;
  * a symlink planted where a directory was never redirects a restore outside;
  * revert of a single action, refused on conflict, forced on request;
  * review / apply / reject against a host directory, with a host conflict;
  * isolated commands: writes outside the workspace, reads of host files and
    the network are denied; the command policy and the timeout hold.
Daemon level (agent-orchestrator), in each server mode:
  * local: workspace.write is a checkpointed action; checkpoint.create/list/diff/
    rollback, action.revert, sandbox.exec, changes.import/review/apply over
    JSON-RPC; clients see sandbox_* events;
  * relay: sandbox.status says execution is off, mutating ops are refused,
    reads still work;
  * both: execution is on.

Usage: test_sandbox.py <agent-orchestrator> <asgend-sandbox> <project root>
"""
from __future__ import annotations

import hashlib
import importlib.util
import json
import os
import shutil
import stat
import subprocess
import sys
import tempfile
from pathlib import Path

BINARY = Path(sys.argv[1]).resolve()
SANDBOX = Path(sys.argv[2]).resolve()
PROJECT = Path(sys.argv[3]).resolve()

spec = importlib.util.spec_from_file_location("asgend_sandbox_test", PROJECT / "tests" / "integration.py")
integration = importlib.util.module_from_spec(spec)
sys.argv = [sys.argv[0], str(BINARY), str(PROJECT)]
spec.loader.exec_module(integration)
rpc, free_port, wait_for = integration.rpc, integration.free_port, integration.wait_for


def tree(root: Path) -> dict:
    """Everything a rollback must restore: type, mode, content or target."""
    out = {}
    for dirpath, dirnames, filenames in os.walk(root):
        for name in dirnames + filenames:
            path = Path(dirpath) / name
            rel = str(path.relative_to(root))
            st = path.lstat()
            if stat.S_ISLNK(st.st_mode):
                out[rel] = ("l", os.readlink(path))
            elif stat.S_ISDIR(st.st_mode):
                out[rel] = ("d", oct(st.st_mode & 0o7777))
            else:
                out[rel] = ("f", oct(st.st_mode & 0o7777), hashlib.sha256(path.read_bytes()).hexdigest())
    return out


class Box:
    def __init__(self, workspace: Path, state: Path):
        self.workspace, self.state = workspace, state

    def __call__(self, *args: str, ok: bool = True) -> dict:
        proc = subprocess.run([str(SANDBOX), "--workspace", str(self.workspace), "--state", str(self.state), *args],
                              capture_output=True, text=True, timeout=120)
        report = json.loads(proc.stdout)
        assert report["ok"] == ok, (args, report, proc.stderr)
        return report


def build_tree(ws: Path) -> None:
    (ws / "src" / "deep" / "er").mkdir(parents=True)
    (ws / "src" / "main.c").write_text("int main(void) { return 0; }\n")
    (ws / "src" / "deep" / "er" / "note.txt").write_text("deep\n")
    (ws / "run.sh").write_text("#!/bin/sh\necho run\n")
    (ws / "run.sh").chmod(0o755)
    (ws / "blob.bin").write_bytes(bytes(range(256)) * 64)
    (ws / "empty").mkdir()
    (ws / "link").symlink_to("src/main.c")
    (ws / "dangling").symlink_to("does/not/exist")
    (ws / "ro").mkdir()
    (ws / "ro" / "fixed.txt").write_text("read-only directory content\n")
    (ws / "ro").chmod(0o555)
    (ws / "becomes_dir").write_text("a file at first\n")


def modify_tree(ws: Path) -> None:
    (ws / "src" / "main.c").write_text("int main(void) { return 1; }\n")
    shutil.rmtree(ws / "src" / "deep")
    (ws / "added.txt").write_text("new\n")
    (ws / "run.sh").chmod(0o644)
    (ws / "link").unlink()
    (ws / "link").symlink_to("run.sh")
    (ws / "dangling").unlink()
    (ws / "empty").rmdir()
    (ws / "empty").write_text("now a file\n")
    (ws / "becomes_dir").unlink()
    (ws / "becomes_dir").mkdir()
    (ws / "becomes_dir" / "child").write_text("inside\n")
    (ws / "ro").chmod(0o755)
    (ws / "ro" / "fixed.txt").write_text("changed\n")
    (ws / "blob.bin").write_bytes(b"\x00" * 10)


def library_tests(tmp: Path) -> None:
    ws, state = tmp / "ws", tmp / "state"
    ws.mkdir()
    box = Box(ws, state)
    build_tree(ws)
    original = tree(ws)
    first = box("checkpoint", "original")
    assert first["stats"]["files"] == 6 and first["stats"]["links"] == 2, first
    modify_tree(ws)
    modified = tree(ws)
    assert modified != original
    diff = box("diff", first["id"], "--text")
    kinds = {c["path"]: c["change"] for c in diff["changes"]}
    assert kinds["src/main.c"] == "modified" and kinds["added.txt"] == "added" and kinds["empty"] == "type", kinds
    assert kinds["src/deep/er/note.txt"] == "deleted" and kinds["run.sh"] == "mode", kinds
    main_diff = next(c for c in diff["changes"] if c["path"] == "src/main.c")["diff"]
    assert "-int main(void) { return 0; }" in main_diff and "+int main(void) { return 1; }" in main_diff, main_diff
    assert next(c for c in diff["changes"] if c["path"] == "blob.bin").get("binary") is True
    # rollback -> identity
    rolled = box("rollback", first["id"])
    assert rolled["identical"] and not rolled["failed"], rolled
    assert tree(ws) == original, "rollback must restore the tree exactly"
    print(f"[sandbox] rollback to {first['id']}: identical ({len(rolled['changes'])} paths restored, {rolled['ms']} ms)", flush=True)
    # the rollback is undoable: its safety checkpoint holds the modified state
    again = box("rollback", rolled["safety_checkpoint"])
    assert again["identical"] and tree(ws) == modified
    box("rollback", first["id"])
    assert tree(ws) == original
    print("[sandbox] rollback of the rollback: ok", flush=True)

    # a symlink planted in place of a directory never redirects a restore
    outside = tmp / "outside"
    outside.mkdir()
    (ws / "ro").chmod(0o755)
    shutil.rmtree(ws / "src")
    (ws / "src").symlink_to(outside)
    rolled = box("rollback", first["id"])
    assert rolled["identical"] and tree(ws) == original and list(outside.iterdir()) == [], (rolled, list(outside.iterdir()))
    print("[sandbox] symlink in place of a directory: restore stayed inside", flush=True)

    # single action revert (actions come from isolated commands)
    a1 = box("exec", "--no-isolation", "--", "sh", "-c", "echo one >> src/main.c; echo a1 > a1.txt")
    a2 = box("exec", "--no-isolation", "--", "sh", "-c", "echo a2 > a2.txt")
    a3 = box("exec", "--no-isolation", "--", "sh", "-c", "echo three >> src/main.c")
    listing = box("list")
    action = next(a for a in listing["actions"] if a["id"] == a1["action"])
    assert sorted(t["path"] for t in action["touched"]) == ["a1.txt", "src/main.c"], action
    refused = box("revert", a1["action"], ok=False)
    assert [c["path"] for c in refused["conflicts"]] == ["src/main.c"], refused
    reverted = box("revert", a2["action"])
    assert reverted["reverted"] == ["a2.txt"] and not (ws / "a2.txt").exists() and (ws / "a1.txt").exists()
    box("revert", a3["action"])
    box("revert", a1["action"])   # no conflict once a3 is undone
    assert tree(ws) == original, "reverting every action in reverse order returns to the start"
    print("[sandbox] single-action revert: conflict refused, reverse order restores the start", flush=True)

    # review / apply / reject
    host, ws2 = tmp / "host", tmp / "ws2"
    host.mkdir()
    (host / "keep.txt").write_text("keep\n")
    (host / "edit.txt").write_text("v1\n")
    (host / "drop.txt").write_text("drop\n")
    (host / "conflict.txt").write_text("base\n")
    review_box = Box(ws2, tmp / "state2")
    imported = review_box("import", str(host))
    assert imported["files"] == 4
    (ws2 / "edit.txt").write_text("v2\n")
    (ws2 / "drop.txt").unlink()
    (ws2 / "made.txt").write_text("made\n")
    (ws2 / "conflict.txt").write_text("sandbox\n")
    (ws2 / "unwanted.txt").write_text("no\n")
    (host / "conflict.txt").write_text("host changed it\n")
    review = review_box("review")
    assert {c["path"] for c in review["changes"]} == {"edit.txt", "drop.txt", "made.txt", "conflict.txt", "unwanted.txt"}
    assert "+v2" in next(c for c in review["changes"] if c["path"] == "edit.txt")["diff"]
    refused = review_box("apply", ok=False)
    assert [c["path"] for c in refused["conflicts"]] == ["conflict.txt"] and (host / "edit.txt").read_text() == "v1\n"
    rejected = review_box("reject", "unwanted.txt", "conflict.txt")
    assert {r["path"] for r in rejected["rejected"]} == {"unwanted.txt", "conflict.txt"} and not (ws2 / "unwanted.txt").exists()
    applied = review_box("apply")
    assert {a["path"] for a in applied["applied"]} == {"edit.txt", "drop.txt", "made.txt"}, applied
    assert (host / "edit.txt").read_text() == "v2\n" and not (host / "drop.txt").exists() and (host / "made.txt").exists()
    assert (host / "conflict.txt").read_text() == "host changed it\n" and not (host / "unwanted.txt").exists()
    assert review_box("review")["changes"] == [], "after apply the base matches the host"
    print("[sandbox] review/apply/reject: host conflict refused, accepted paths written, rejected paths restored", flush=True)

    # isolation and policy
    caps = box("caps")
    secret = tmp / "host-secret.txt"
    secret.write_text("secret\n")
    escape = tmp / "escape.txt"
    probe = (f"echo in > inside.txt; echo out > {escape} 2>/dev/null; echo write=$?; "
             f"cat {secret} >/dev/null 2>&1; echo read=$?; "
             "python3 -c 'import socket; socket.create_connection((\"1.1.1.1\", 53), 2)' >/dev/null 2>&1; echo net=$?")
    if caps["userns"] and caps["landlock_abi"] > 0:
        run = box("exec", "--require-isolation", "--", "sh", "-c", probe)
        iso = run["isolation"]
        assert iso["landlock"] and iso["seccomp"] and iso["user_namespace"] and iso["network_namespace"], iso
        assert "write=1" in run["stdout"] or "write=2" in run["stdout"], run
        assert "read=0" not in run["stdout"] and "net=0" not in run["stdout"], run
        assert (ws / "inside.txt").exists() and not escape.exists()
        print(f"[sandbox] isolated exec: outside write/host read/network denied; layers {sorted(k for k, v in iso.items() if v is True)}", flush=True)
    else:
        print(f"[sandbox] isolation layers unavailable here ({caps}); isolation checks skipped", flush=True)
    denied = box("exec", "--deny", "rm", "--", "rm", "-rf", "src", ok=False)
    assert "denied" in denied["error"] and (ws / "src").exists()
    denied = box("exec", "--allow", "echo", "--", "cat", "run.sh", ok=False)
    assert "not in the allowed" in denied["error"]
    slow = box("exec", "--timeout", "300", "--", "sleep", "10")
    assert slow["timed_out"] and slow["duration_ms"] < 5000, slow
    audit = [json.loads(line) for line in (state / "audit.jsonl").read_text().splitlines()]
    assert any(r["decision"] == "deny" and r["subject"].startswith("rm") for r in audit), audit[-3:]
    print("[sandbox] command policy (deny/allow), timeout and audit log: ok", flush=True)


# ------------------------------------------------------------------ daemon

def call(port: int, op: str, **params) -> dict:
    return rpc(port, {"op": op, **params}, timeout=60)


def daemon_tests(tmp: Path) -> None:
    host = tmp / "projects" / "demo"
    host.mkdir(parents=True)
    (host / "README.md").write_text("demo\n")
    for mode in ("local", "relay", "both"):
        port = free_port()
        db = tmp / mode / "asgend.sqlite3"
        db.parent.mkdir()
        proc = integration.start_server(port, db, sandbox_enabled=True, sandbox_require_landlock=False, extra_config={
            "server": {"mode": mode},
            "sandbox": {"import_roots": [str(tmp / "projects")], "deny_commands": ["curl"], "exec_timeout_ms": 20000}})
        try:
            status = call(port, "sandbox_status")
            assert status["ok"] and status["mode"] == mode and status["execution"] == (mode != "relay"), status
            task = call(port, "submit", task="write a file")
            task_id = task["task_id"]
            if mode == "relay":
                refused = call(port, "checkpoint_create", task_id=task_id)
                assert not refused["ok"] and "relay" in refused["error"], refused
                refused = call(port, "sandbox_exec", task_id=task_id, argv=["true"])
                assert not refused["ok"] and "relay" in refused["error"], refused
                assert call(port, "checkpoint_list", task_id=task_id)["ok"], "reads stay available in relay mode"
                print("[sandbox] relay mode: execution refused, reads allowed", flush=True)
                continue
            written = call(port, "workspace_write", task_id=task_id, path="notes.txt", content="first\n")
            assert written["ok"] and written["action_id"].startswith("act-"), written
            listing = call(port, "checkpoint_list", task_id=task_id)
            assert listing["ok"] and len(listing["checkpoints"]) >= 2 and listing["actions"][-1]["kind"] == "workspace_write"
            before = listing["actions"][-1]["before"]
            created = call(port, "checkpoint_create", task_id=task_id, label="manual")
            assert created["ok"]
            call(port, "workspace_write", task_id=task_id, path="notes.txt", content="second\n")
            diff = call(port, "checkpoint_diff", task_id=task_id, **{"from": created["id"], "text": True})
            assert diff["changes"][0]["path"] == "notes.txt" and "+second" in diff["changes"][0]["diff"], diff
            rolled = call(port, "checkpoint_rollback", task_id=task_id, checkpoint_id=before)
            assert rolled["ok"] and rolled["identical"] and rolled["context"]["task_id"] == task_id, rolled
            assert "notes.txt" not in [e["name"] for e in call(port, "workspace_list", task_id=task_id).get("entries", [])]
            ran = call(port, "sandbox_exec", task_id=task_id, argv=["sh", "-c", "echo made > made.txt; echo hi"])
            assert ran["ok"] and ran["exit_code"] == 0 and ran["stdout"] == "hi\n", ran
            reverted = call(port, "action_revert", task_id=task_id, action_id=ran["action"])
            assert reverted["ok"] and reverted["reverted"] == ["made.txt"], reverted
            denied = call(port, "sandbox_exec", task_id=task_id, argv=["curl", "http://example.com"])
            assert not denied["ok"] and "denied" in denied["error"]
            outside = call(port, "changes_import", task_id=task_id, source=str(tmp))
            assert not outside["ok"] and "import_roots" in outside["error"]
            # a fresh task imports the host project, changes it, applies after review
            review_task = call(port, "submit", task="edit the project")["task_id"]
            imported = call(port, "changes_import", task_id=review_task, source=str(host))
            assert imported["ok"] and imported["files"] == 1, imported
            call(port, "workspace_write", task_id=review_task, path="README.md", content=f"demo ({mode})\n")
            review = call(port, "changes_review", task_id=review_task)
            assert [c["path"] for c in review["changes"]] == ["README.md"], review
            applied = call(port, "changes_apply", task_id=review_task)
            assert applied["ok"] and (host / "README.md").read_text() == f"demo ({mode})\n", applied
            events = call(port, "events", task_id=task_id, limit=200)
            types = {e.get("event_type") or e.get("type") for e in events.get("events", [])}
            for needed in ("sandbox_action", "sandbox_checkpoint", "sandbox_rollback", "sandbox_exec", "sandbox_action_reverted"):
                assert needed in types, (needed, sorted(t for t in types if t))
            if mode == "local":   # the terminal client shows checkpoints, actions and diffs
                env = dict(os.environ, ASGEND_PORT=str(port), ASGEND_TOKEN="integration-secret")
                cli = BINARY.parent / "asgend-cli"
                shown = subprocess.run([str(cli), "sandbox", "checkpoints", task_id], capture_output=True, text=True, env=env, timeout=30)
                assert shown.returncode == 0 and "checkpoints (backend" in shown.stdout and "workspace_write" in shown.stdout, shown
                assert "(reverted)" in shown.stdout, shown.stdout
                ran = subprocess.run([str(cli), "sandbox", "exec", task_id, "--", "sh", "-c", "echo cli"], capture_output=True, text=True, env=env, timeout=30)
                assert ran.returncode == 0 and "cli" in ran.stdout and "[action act-" in ran.stdout, ran
            print(f"[sandbox] {mode} mode: actions checkpointed, rollback/revert/exec/review/apply over RPC, events seen", flush=True)
        finally:
            integration.stop_server(proc)


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="asgend-sandbox-") as name:
        tmp = Path(name)
        (tmp / "lib").mkdir()
        library_tests(tmp / "lib")
        (tmp / "daemon").mkdir()
        daemon_tests(tmp / "daemon")
    print("sandbox acceptance passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
