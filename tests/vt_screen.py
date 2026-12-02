"""Minimal VT screen emulator shared by the TUI terminal tests.

libtui repaints only dirty spans (cursor addressing + text), so tests replay
the PTY byte stream on an emulated screen instead of parsing row markers."""
from __future__ import annotations

import unicodedata


def char_width(char: str) -> int:
    if unicodedata.combining(char):
        return 0
    return 2 if unicodedata.east_asian_width(char) in ("W", "F") else 1


def display_width(line: str) -> int:
    return sum(char_width(char) for char in line)


class Screen:
    """Minimal VT emulator: enough of ECMA-48/xterm for the libtui term backend
    (cursor addressing, erase, SGR ignored, private modes, OSC/APC/DCS skipped,
    wide characters, alternate screen). Writes past the screen are recorded."""

    def __init__(self, columns: int, rows: int) -> None:
        self.columns, self.rows = columns, rows
        self.alt = False
        self.primary = self._blank()
        self.alternate = self._blank()
        self.last_alt: list[list[str]] | None = None
        self.x = self.y = 0
        self.saved = (0, 0)
        self.overflow: list[str] = []

    def _blank(self) -> list[list[str]]:
        return [[" "] * self.columns for _ in range(self.rows)]

    @property
    def grid(self) -> list[list[str]]:
        return self.alternate if self.alt else self.primary

    def put(self, char: str) -> None:
        width = char_width(char)
        if width == 0:
            return
        if self.y >= self.rows or self.x + width > self.columns:
            self.overflow.append(f"{char!r} at {self.x},{self.y}")
            self.x += width
            return
        self.grid[self.y][self.x] = char
        if width == 2:
            self.grid[self.y][self.x + 1] = ""
        self.x += width

    def erase(self, row: int, start: int, end: int) -> None:
        if 0 <= row < self.rows:
            for col in range(max(0, start), min(self.columns, end)):
                self.grid[row][col] = " "

    def csi(self, params: str, final: str) -> None:
        private = params.startswith(("?", ">", "<", "="))
        body = params.lstrip("?><=")
        if any(c in body for c in "$ "):
            return
        args = [int(a) if a.isdigit() else 0 for a in body.split(";")] if body else []
        arg = lambda i, d=1: args[i] if len(args) > i and args[i] else d
        if private:
            if final in "hl" and any(a in (47, 1047, 1049) for a in args):
                if final == "h" and not self.alt:
                    self.alt = True
                    self.alternate = self._blank()
                elif final == "l" and self.alt:
                    self.last_alt = [row[:] for row in self.alternate]
                    self.alt = False
            return
        if final in "Hf":
            self.y, self.x = arg(0) - 1, arg(1) - 1
        elif final == "A":
            self.y = max(0, self.y - arg(0))
        elif final == "B":
            self.y += arg(0)
        elif final == "C":
            self.x += arg(0)
        elif final == "D":
            self.x = max(0, self.x - arg(0))
        elif final == "G":
            self.x = arg(0) - 1
        elif final == "d":
            self.y = arg(0) - 1
        elif final == "J":
            mode = arg(0, 0)
            if mode == 2 or mode == 3:
                for row in range(self.rows):
                    self.erase(row, 0, self.columns)
            elif mode == 0:
                self.erase(self.y, self.x, self.columns)
                for row in range(self.y + 1, self.rows):
                    self.erase(row, 0, self.columns)
            elif mode == 1:
                for row in range(0, self.y):
                    self.erase(row, 0, self.columns)
                self.erase(self.y, 0, self.x + 1)
        elif final == "K":
            mode = arg(0, 0)
            if mode == 0:
                self.erase(self.y, self.x, self.columns)
            elif mode == 1:
                self.erase(self.y, 0, self.x + 1)
            else:
                self.erase(self.y, 0, self.columns)
        elif final == "X":
            self.erase(self.y, self.x, self.x + arg(0))
        elif final == "b" and self.x > 0:
            previous = self.grid[self.y][self.x - 1] if self.y < self.rows and self.x - 1 < self.columns else " "
            for _ in range(arg(0)):
                self.put(previous or " ")

    def feed(self, data: bytes) -> None:
        text = data.decode("utf-8", "replace")
        i, n = 0, len(text)
        while i < n:
            c = text[i]
            if c == "\x1b" and i + 1 < n:
                kind = text[i + 1]
                if kind == "[":
                    j = i + 2
                    while j < n and not ("@" <= text[j] <= "~"):
                        j += 1
                    if j >= n:
                        break
                    self.csi(text[i + 2 : j], text[j])
                    i = j + 1
                    continue
                if kind in "]_P^X":
                    j = i + 2
                    while j < n and text[j] != "\x07" and not (text[j] == "\x1b" and j + 1 < n and text[j + 1] == "\\"):
                        j += 1
                    i = j + (1 if j < n and text[j] == "\x07" else 2)
                    continue
                if kind == "7":
                    self.saved = (self.x, self.y)
                elif kind == "8":
                    self.x, self.y = self.saved
                elif kind in "()#%":
                    i += 3
                    continue
                i += 2
                continue
            if c == "\r":
                self.x = 0
            elif c == "\n":
                self.y += 1
            elif c == "\b":
                self.x = max(0, self.x - 1)
            elif c == "\t":
                self.x = min(self.columns - 1, (self.x // 8 + 1) * 8)
            elif c >= " " and c != "\x7f":
                self.put(c)
            i += 1

    def lines(self) -> list[str]:
        grid = self.alternate if self.alt else (self.last_alt or self.primary)
        return ["".join(row).rstrip() for row in grid]


def screen_text(data: bytes, columns: int, rows: int) -> str:
    screen = Screen(columns, rows)
    screen.feed(data)
    return "\n".join(screen.lines())
