#!/usr/bin/env python3
"""Guard the borderless Catppuccin Mocha visual contract."""
from __future__ import annotations
import pathlib
import sys
import re

def main() -> int:
    if len(sys.argv) != 2:
        print("usage: test_tui_visual_contract.py PROJECT_ROOT", file=sys.stderr)
        return 2
    root = pathlib.Path(sys.argv[1])
    tui = (root / "src/asgend_tui.c").read_text(encoding="utf-8")
    cli = (root / "clients/asgend_cli.c").read_text(encoding="utf-8")
    # The palette lives in libtui (single source); the view draws only by role.
    palette = (root / "libtui/src/cell.c").read_text(encoding="utf-8")
    for name, rgb in (("mauve", 0xcba6f7), ("red", 0xf38ba8), ("green", 0xa6e3a1), ("text", 0xcdd6f4),
                      ("base", 0x1e1e2e), ("surface0", 0x313244), ("surface1", 0x45475a), ("surface2", 0x585b70)):
        pattern = r'\{"' + name + r'",\s*0x' + f"{rgb:06x}" + r"\}"
        assert re.search(pattern, palette, re.I), f"missing Catppuccin Mocha color {name} #{rgb:06x}"
    for role in ("ROLE(MAUVE)", "ROLE(BASE)", "ROLE(MANTLE)", "ROLE(CRUST)", "ROLE(SURFACE0)", "ROLE(TEXT)"):
        assert role in tui, f"view does not draw with Catppuccin role {role}"
    assert not re.search(r"\\033\[|\\x1b\[", tui), "view must not emit raw escape sequences (libtui renders)"
    assert "tui_file_icon" in tui, "file extension icon mapping is missing"
    assert "usable_width >= 100" in tui, "right pane responsive threshold is missing"
    assert "usable_width >= 68" in tui, "left pane responsive threshold is missing"
    outlines = "╭╮╰╯│─┌┐└┘"
    assert not any(char in tui for char in outlines), "TUI source contains box-drawing outlines"
    assert not any(char in cli for char in outlines), "CLI source contains box-drawing outlines"
    assert "Thinking %s\\n" in cli and "байт потока" not in cli
    print("Catppuccin palette, file icons, responsive panels, and borderless contract verified")
    return 0

if __name__ == "__main__":
    raise SystemExit(main())
