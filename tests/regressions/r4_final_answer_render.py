#!/usr/bin/env python3
"""Regression §16.2.4: the final answer "drifted" in the CLI.

The real CLI (line mode, on a pseudo-terminal, C locale) watches a task whose
model streams an awkward answer in small deltas: long Cyrillic lines, CJK,
emoji, tabs, a carriage return, and escape sequences (colour without reset,
window title, clear screen). The byte stream is replayed on a scrolling
terminal model with xterm autowrap at 40 and 100 columns:

  * the streamed text and the final answer block are complete (the status
    spinner used to erase a half-written row);
  * answer rows end with explicit newlines, never by terminal autowrap, and
    every row of the final block keeps its two-space indent;
  * no escape sequence from the model reaches the terminal and the colour
    state is default after each block;
  * snapshot of the final block at each width (golden text in this file).

Writer-level snapshots (widths, splitting, escapes) are in cli_text_unit.
"""
from __future__ import annotations

import re
import tempfile
import unicodedata
from pathlib import Path

from common import (BINARY, PtyScreen, SseScript, cli_env, free_port, mock_registry, ok, start_server,
                    stop_server)

ANSWER = ("Итоговый ответ: сборка прошла, тесты зелёные, а длинная строка без переносов должна аккуратно "
          "переноситься по словам. 中文混合文本 и эмодзи 👍🚀 рядом.\n"
          "\tТабуляция в начале строки.\n"
          "\x1b[31mКрасный текст без сброса цвета \x1b]0;hijacked title\x07и заголовок окна.\x1b[2J\n"
          "Возврат\rкаретки и последнее слово.")


def deltas(text: str, size: int = 5):
    """Small stream pieces; escape sequences are cut in the middle too."""
    return [("content", text[i:i + size], 0.03) for i in range(0, len(text), size)]


def visible(text: str) -> str:
    text = re.sub(r"\x1b\[[0-?]*[ -/]*[@-~]", "", text)
    text = re.sub(r"\x1b\][^\x07]*\x07", "", text)
    return "".join(ch for ch in text if not ch.isspace() and ch >= " ")


def width(ch: str) -> int:
    if unicodedata.combining(ch):
        return 0
    return 2 if unicodedata.east_asian_width(ch) in ("W", "F") else 1


class LineTerminal:
    """xterm-like scrolling screen with autowrap (pending-wrap state), enough
    for line-mode output. Records rows created by autowrap and SGR state."""

    def __init__(self, columns: int):
        self.columns = columns
        self.rows = [[]]
        self.wrapped = set()      # indices of rows that were started by autowrap
        self.x = 0
        self.pending_wrap = False
        self.sgr_default = True
        self.foreign = []         # escape sequences that are not the CLI's own

    def _row(self):
        return self.rows[-1]

    def _newline(self, by_wrap=False):
        self.rows.append([])
        if by_wrap:
            self.wrapped.add(len(self.rows) - 1)
        self.pending_wrap = False

    def _put(self, ch):
        w = width(ch)
        if w == 0:
            return
        if self.pending_wrap or self.x + w > self.columns:
            self._newline(by_wrap=True)
            self.x = 0
        row = self._row()
        while len(row) < self.x:
            row.append(" ")
        row[self.x:self.x + w] = [ch] + [""] * (w - 1)
        self.x += w
        if self.x >= self.columns:
            self.x = self.columns
            self.pending_wrap = True

    def _csi(self, params, final):
        if final == "m":
            codes = [int(c) if c.isdigit() else 0 for c in params.split(";")] if params else [0]
            self.sgr_default = codes[-1] == 0 or (codes == [0])
            if any(c not in (0, 1, 22, 36, 35, 39, 2, 3) for c in codes):
                self.foreign.append("SGR " + params)
        elif final == "K":
            row = self._row()
            mode = int(params) if params.isdigit() else 0
            if mode == 2:
                self.rows[-1] = []
            elif mode == 0:
                del row[self.x:]
        elif final == "G":
            self.x = max(0, int(params or 1) - 1)
            self.pending_wrap = False
        elif final in "JH" or final == "A":
            self.foreign.append(f"CSI {params}{final}")

    def feed(self, data: bytes):
        text = data.decode("utf-8", "replace")
        i = 0
        while i < len(text):
            c = text[i]
            if c == "\x1b":
                if text[i + 1:i + 2] == "[":
                    m = re.match(r"\x1b\[([0-?]*)([ -/]*)([@-~])", text[i:])
                    if m:
                        self._csi(m.group(1), m.group(3))
                        i += m.end()
                        continue
                if text[i + 1:i + 2] == "]":
                    end = text.find("\x07", i)
                    self.foreign.append("OSC")
                    i = end + 1 if end >= 0 else len(text)
                    continue
                self.foreign.append("ESC " + text[i + 1:i + 2])
                i += 2
                continue
            if c == "\r":
                self.x = 0
                self.pending_wrap = False
            elif c == "\n":
                self._newline()
                self.x = 0
            elif c == "\t":
                self.x = min(self.columns - 1, (self.x // 8 + 1) * 8)
            elif c >= " ":
                self._put(c)
            i += 1

    def lines(self):
        return ["".join(row).rstrip() for row in self.rows]


def run_cli(port: int, home: Path, columns: int, marker: str) -> LineTerminal:
    env = cli_env(port, "integration-secret", home)
    env.update(LANG="C", LC_ALL="C")  # widths must not depend on the locale
    term = PtyScreen([str(BINARY.parent / "asgend-cli"), "--no-tui"], env, cols=columns, rows=40)
    try:
        term.wait(lambda _s: b"\xd0\x92\xd1\x8b\xd0\xb1\xd0\xbe\xd1\x80>" in term.raw, 15, "menu")  # "Выбор>"
        term.send("2\n")
        term.wait(lambda _s: "Опишите задачу:".encode() in term.raw, 10, "task prompt")
        term.send(f"{marker} MOCK_CLASS=low\n")
        term.wait(lambda _s: "Приоритет".encode() in term.raw, 10, "priority prompt")
        term.send("\n")
        term.wait(lambda _s: "Задача завершена.".encode() in term.raw, 60, "task finished")
        term.send("q\n")
        term.proc.wait(timeout=10)
        while term.pump(0.1):
            pass
    finally:
        term.close()
    screen = LineTerminal(columns)
    screen.feed(bytes(term.raw))
    return screen


def answer_block(lines, header_pattern):
    """Rows after the last header matching the pattern up to the blank row."""
    starts = [i for i, line in enumerate(lines) if re.search(header_pattern, line)]
    assert starts, (header_pattern, lines[-60:])
    start = starts[-1] + 1
    end = start
    while end < len(lines) and lines[end].strip():
        end += 1
    return start, end


def check(screen: LineTerminal, columns: int) -> list[str]:
    lines = screen.lines()
    want = visible(ANSWER)
    assert not screen.foreign, ("escape sequences from the model reached the terminal", screen.foreign[:10])
    assert screen.sgr_default, "colour state is not reset at the end"

    # The streamed block: between "• Streaming ↓" and the completion line.
    s_start, _ = answer_block(lines, r"Streaming ↓")
    s_end = next(i for i in range(s_start, len(lines)) if "Model stream completed" in lines[i] or "✓" in lines[i])
    stream_rows = lines[s_start:s_end]
    assert visible("".join(stream_rows)) == want, ("stream text lost or changed", stream_rows)
    for i in range(s_start, s_end):
        assert i not in screen.wrapped, ("stream row produced by terminal autowrap", i, lines[i])

    # The final answer block: "ASGEND · HH:MM" then indented rows.
    b_start, b_end = answer_block(lines, r"^ASGEND · \d\d:\d\d$")
    block = lines[b_start:b_end]
    assert visible("".join(block)) == want, ("final answer text lost or changed", block)
    for i in range(b_start, b_end):
        assert i not in screen.wrapped, ("final answer row produced by terminal autowrap", lines[i])
        assert lines[i].startswith("  "), ("final answer row lost its indent", lines[i])
        assert sum(width(c) for c in lines[i]) <= columns, ("row wider than the terminal", lines[i])
    return block


GOLDEN = {
    40: [
        "  Итоговый ответ: сборка прошла, тесты",
        "  зелёные, а длинная строка без",
        "  переносов должна аккуратно",
        "  переноситься по словам. 中文混合文本 и",
        "  эмодзи 👍🚀 рядом.",
        "          Табуляция в начале строки.",
        "  Красный текст без сброса цвета и",
        "  заголовок окна.",
        "  Возвраткаретки и последнее слово.",
    ],
    100: [
        "  Итоговый ответ: сборка прошла, тесты зелёные, а длинная строка без переносов должна аккуратно",
        "  переноситься по словам. 中文混合文本 и эмодзи 👍🚀 рядом.",
        "          Табуляция в начале строки.",
        "  Красный текст без сброса цвета и заголовок окна.",
        "  Возвраткаретки и последнее слово.",
    ],
}


def main() -> int:
    endpoint = SseScript(deltas(ANSWER))
    registry = mock_registry(api_type="openai_compatible", base_url=endpoint.base_url, model_name="scripted",
                             request_timeout_seconds=30)
    with tempfile.TemporaryDirectory(prefix="asgend-r4-") as tmp_name:
        tmp = Path(tmp_name)
        (tmp / "project").mkdir()
        (tmp / "home").mkdir()
        proc = start_server(free_port(), tmp / "r4.sqlite3", model_registry=registry, project_root=tmp / "project")
        try:
            for columns in (40, 100):
                screen = run_cli(proc.test_port, tmp / "home", columns, f"R4 width {columns}.")
                block = check(screen, columns)
                assert block == GOLDEN[columns], ("snapshot differs", columns, block)
                ok(f"{columns} columns: stream and final block complete, no autowrap, indent kept, "
                   f"no foreign escapes, snapshot matches ({len(block)} rows)")
        finally:
            stop_server(proc)
            endpoint.close()
    print("regression 4 (final answer rendering in the CLI) passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
