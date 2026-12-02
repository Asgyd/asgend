#!/usr/bin/env python3
"""Exercise the TUI renderer inside real pseudo-terminals of varied sizes."""
from __future__ import annotations

import fcntl
import os
import pty
import re
import select
import struct
import subprocess
import sys
import termios
import time
import unicodedata

from vt_screen import Screen, display_width

ANSI_RE = re.compile(rb"\x1b\[[0-?]*[ -/]*[@-~]")


def render_at_size(binary: str, columns: int, rows: int, mode: str = "--render") -> list[str]:
    master, slave = pty.openpty()
    fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", rows, columns, 0, 0))
    process = subprocess.Popen(
        [binary, mode], stdin=slave, stdout=slave, stderr=slave, close_fds=True
    )
    os.close(slave)
    output = bytearray()
    deadline = time.monotonic() + 5
    try:
        while time.monotonic() < deadline:
            ready, _, _ = select.select([master], [], [], 0.1)
            if not ready:
                if process.poll() is not None:
                    break
                continue
            try:
                chunk = os.read(master, 65536)
            except OSError:  # Linux PTY master returns EIO after the slave closes.
                break
            if not chunk:
                break
            output.extend(chunk)
        process.wait(timeout=1)
    finally:
        os.close(master)
        if process.poll() is None:
            process.kill()
            process.wait()
    if process.returncode != 0:
        raise AssertionError(
            f"TUI renderer exited {process.returncode} at {columns}x{rows}: "
            f"{ANSI_RE.sub(b'', bytes(output)).decode('utf-8', 'replace')}"
        )
    # libtui repaints only dirty spans; replay the byte stream on an emulated
    # screen and read the last frame shown before the alternate screen closed.
    screen = Screen(columns, rows)
    screen.feed(bytes(output))
    if screen.overflow:
        raise AssertionError(f"TUI wrote outside the {columns}x{rows} screen: {screen.overflow[:5]}")
    lines = screen.lines()
    if not any(line.strip() for line in lines):
        raise AssertionError(f"TUI renderer produced an empty screen for terminal {columns}x{rows}")
    return lines


def main() -> int:
    if len(sys.argv) != 2:
        print("usage: test_tui_terminal_layout.py PATH_TO_TEST_BINARY", file=sys.stderr)
        return 2
    binary = sys.argv[1]
    border_chars = set("╭╮╰╯│─┌┐└┘")
    for columns, rows in ((80, 10), (40, 12), (120, 30), (30, 6), (80, 7), (36, 8)):
        lines = render_at_size(binary, columns, rows)
        text = "\n".join(lines)
        if any(char in text for char in border_chars):
            raise AssertionError(f"box-drawing border glyph found at {columns}x{rows}")
        if rows >= 8 and columns >= 100 and ("Goals · MCP" not in text or "Проект" not in text):
            raise AssertionError("wide terminals must show both project and Goals/MCP panels")
        if rows >= 8 and 68 <= columns < 100 and ("Проект" not in text or "Goals · MCP" in text):
            raise AssertionError("medium terminals must hide the right pane before the left pane")
        if 36 <= columns < 68 and ("Проект ·" in text or "Goals · MCP" in text or "Чат" not in text):
            raise AssertionError("narrow terminals must keep only the chat pane")
        if columns < 36 and "окно" not in text:
            raise AssertionError("terminals below the minimum size must show a compact warning")
        if len(lines) > rows:
            raise AssertionError(
                f"TUI rendered {len(lines)} physical lines in a {rows}-row terminal ({columns}x{rows})"
            )
        for index, line in enumerate(lines, 1):
            width = display_width(line)
            if width > columns:
                raise AssertionError(
                    f"TUI line {index} occupies {width} columns in a {columns}-column terminal "
                    f"({columns}x{rows}): {line!r}"
                )
    wide = "\n".join(render_at_size(binary, 120, 30))
    for title in ("TUI_TWO_CLIENT_SYNC_TODO", "TUI_TWO_CLIENT_SYNC_GOAL"):
        if title not in wide:
            raise AssertionError(
                f"wide right panel must render complete plan titles without clipping: {title!r}\n{wide}"
            )
    welcome = "\n".join(render_at_size(binary, 120, 30, "--render-welcome"))
    if "Активные задачи" not in welcome or "Task 00" not in welcome:
        raise AssertionError("welcome view must render active task tiles")
    picker = "\n".join(render_at_size(binary, 120, 30, "--render-session"))
    if "Выбор задачи · /session" not in picker or "Task 02" not in picker or "2026-10-21" not in picker:
        raise AssertionError("/session modal must show search results, task title, and date")
    print("TUI layout, welcome task tiles, and session picker fit tested terminal sizes")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
