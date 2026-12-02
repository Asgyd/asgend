#!/usr/bin/env python3
"""Sandbox benchmark (spec §16.3): checkpoint and rollback on workspaces of
different sizes; metrics: checkpoint time (cold, unchanged, 10% changed),
rollback time, disk overhead. The smoke run uses small sizes and checks that
every rollback is identical; `--full` adds the sizes reported in
docs/SANDBOX.md and prints a Markdown table.

Usage: test_benchmark_sandbox.py <asgend-sandbox> <project root> [--full]
"""
from __future__ import annotations

import json
import subprocess
import sys
from pathlib import Path

TOOL = Path(sys.argv[1]).resolve()
FULL = "--full" in sys.argv[3:]
SIZES = [(100, 4096), (1000, 4096)] + ([(10000, 4096), (1000, 1048576)] if FULL else [])


def main() -> int:
    rows = []
    for files, size in SIZES:
        proc = subprocess.run([str(TOOL), "bench", "--files", str(files), "--size", str(size)],
                              capture_output=True, text=True, timeout=900)
        result = json.loads(proc.stdout)
        assert result["ok"] and result["rollback_identical"], result
        assert result["disk_overhead_ratio"] < 3.5, result   # 3 checkpoints of a workspace, deduplicated
        rows.append(result)
        print(f"[sandbox-bench] {files} x {size} B ({result['backend']}): checkpoint cold {result['checkpoint_cold_ms']:.1f} ms, "
              f"unchanged {result['checkpoint_unchanged_ms']:.1f} ms, 10% changed {result['checkpoint_10pct_changed_ms']:.1f} ms, "
              f"rollback {result['rollback_ms']:.1f} ms, disk {result['disk_overhead_ratio']:.2f}x", flush=True)
    if FULL:
        print("| files | size | backend | checkpoint cold | unchanged | 10% changed | rollback | state / workspace |")
        print("|---|---|---|---|---|---|---|---|")
        for r in rows:
            print(f"| {r['files']} | {r['file_size']} B | {r['backend']} | {r['checkpoint_cold_ms']:.1f} ms | "
                  f"{r['checkpoint_unchanged_ms']:.1f} ms | {r['checkpoint_10pct_changed_ms']:.1f} ms | "
                  f"{r['rollback_ms']:.1f} ms | {r['disk_overhead_ratio']:.2f} |")
    print("sandbox benchmark passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
