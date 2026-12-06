#!/usr/bin/env python3
"""Regression §16.2.3: with several questions at once only the first was handled.

The agent asks two questions in one turn (mock marker MOCK_AGENT_QUESTIONS).
Every front end must show both and send both answers in one reply; the task
then continues with both answers in its context:

  core    the waiting payload carries the array, an RPC answer resumes it;
  cli     line mode (--no-tui) asks "Уточнение 1/2", "Уточнение 2/2";
  tui     the full-screen question window steps through both questions;
  webui   one dialog with two fields (Playwright).
"""
from __future__ import annotations

import subprocess
import tempfile
from pathlib import Path

from common import (BINARY, PtyScreen, cli_env, events, free_port, mock_registry, ok, rpc, run_webui,
                    start_server, stop_server, wait_task)

QUESTIONS = ("Where should this be deployed?", "Which verification level is required?")
TOKEN = "integration-secret"


def task_by_text(port: int, marker: str) -> dict:
    tasks = rpc(port, {"op": "list_tasks", "limit": 50}).get("tasks", [])
    found = [t for t in tasks if marker in (t.get("task") or t.get("title") or "")]
    assert found, (marker, [t.get("title") for t in tasks])
    return found[0]


def check_batch(port: int, task_id: str, front: str, expected_answers) -> None:
    """Both questions were asked at once and both answers reached the task."""
    rows = events(port, task_id)
    asked = [r for r in rows if r["type"] == "agent_question"]
    assert asked, (front, [r["type"] for r in rows])
    batch = asked[0]["payload"].get("questions", [])
    assert [q["question"] for q in batch] == list(QUESTIONS), (front, batch)
    answers = [r for r in rows if r["type"] == "user_answer"]
    assert len(answers) == 1, (front, "both answers must go in one reply", answers)
    text = (answers[0].get("message") or "") + str(answers[0].get("payload") or "")
    for question in QUESTIONS:
        assert question in text, (front, question, text)
    for answer in expected_answers:
        assert answer in text, (front, answer, text)
    final = wait_task(port, task_id, timeout=40, statuses=("completed", "failed", "cancelled"))
    assert final["status"] == "completed", (front, final.get("status"), final.get("error"))
    # The resumed run saw both answers: the mock asks again if it did not.
    assert len(asked) == 1, (front, "questions were asked again after the answer")
    ok(f"{front}: 2 questions shown, both answers delivered, task completed")


def core(port: int) -> None:
    task = rpc(port, {"op": "submit", "task": "R3 core. MOCK_CLASS=low MOCK_AGENT_QUESTIONS"})
    waiting = wait_task(port, task["task_id"])
    assert waiting["status"] == "waiting_input", waiting
    combined = "Ответы на уточняющие вопросы:\n" + "\n".join(
        f"{i + 1}. {q} — {a}" for i, (q, a) in enumerate(zip(QUESTIONS, ("Locally", "Full"))))
    reply = rpc(port, {"op": "answer", "task_id": task["task_id"], "answer": combined})
    assert reply.get("ok"), reply
    check_batch(port, task["task_id"], "core", ("Locally", "Full"))


def cli_line(port: int, home: Path) -> None:
    cli = BINARY.parent / "asgend-cli"
    run = subprocess.run([str(cli), "--no-tui"], input="2\nR3 cli. MOCK_CLASS=low MOCK_AGENT_QUESTIONS\n5\n1\n2\nq\n",
                         text=True, capture_output=True, timeout=60, env=cli_env(port, TOKEN, home))
    assert run.returncode == 0, (run.returncode, run.stdout[-4000:], run.stderr[-2000:])
    out = run.stdout
    assert "Уточнение 1" in out and "Уточнение 2" in out, out[-4000:]
    assert QUESTIONS[0] in out and QUESTIONS[1] in out, out[-4000:]
    assert "Ответы отправлены" in out, out[-4000:]
    check_batch(port, task_by_text(port, "R3 cli.")["task_id"], "cli line mode", ("Locally on this device", "Full integration tests"))


def tui(port: int, home: Path) -> None:
    cli = BINARY.parent / "asgend-cli"
    term = PtyScreen([str(cli)], cli_env(port, TOKEN, home), cols=120, rows=32)
    try:
        term.wait_text("Активные задачи", 15)
        term.send("n")
        term.wait(lambda s: "Enter" in s and "задач" in s, 5, "new task input")
        term.send("R3 tui. MOCK_CLASS=low MOCK_AGENT_QUESTIONS")
        term.wait_text("R3 tui.", 5)
        term.send("\r")
        term.wait_text(QUESTIONS[0], 30)
        term.send("\r")  # first option
        screen = term.wait_text(QUESTIONS[1], 10)
        assert "Unit tests only" in screen, screen
        term.send("\x1b[B\r")  # second option of the second question
        term.wait(lambda s: QUESTIONS[1] not in s or "Вы · ответы" in s, 10, "question window closed")
        task_id = task_by_text(port, "R3 tui.")["task_id"]
        check_batch(port, task_id, "tui", ("— local", "— full"))  # the window sends option ids
        term.wait_text("Вы · ответы", 10)
    finally:
        term.close()


def webui(ui_port: int, port: int, tmp: Path) -> None:
    report = run_webui(ui_port, "questions", "R3 webui. MOCK_CLASS=low MOCK_AGENT_QUESTIONS", tmp / "r3.png")
    assert report["question_count"] == 2, report
    assert "2 вопроса" in report["title"], report
    assert all(a for a in report["answers"]), report
    assert report["status"] == "Завершена", report
    assert not report["errors"], report["errors"]
    check_batch(port, task_by_text(port, "R3 webui.")["task_id"], "webui", tuple(report["answers"]))


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="asgend-r3-") as tmp_name:
        tmp = Path(tmp_name)
        (tmp / "project").mkdir()
        (tmp / "home").mkdir()
        proc = start_server(free_port(), tmp / "r3.sqlite3", model_registry=mock_registry(), ui_enabled=True,
                            project_root=tmp / "project")
        try:
            port = proc.test_port
            core(port)
            cli_line(port, tmp / "home")
            tui(port, tmp / "home")
            webui(proc.ui_port, port, tmp)
        finally:
            stop_server(proc)
    print("regression 3 (several questions at once) passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
