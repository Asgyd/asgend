#!/usr/bin/env python3
"""Regression §16.2.1: the WebUI did not work.

End to end: the daemon starts with the WebUI enabled, the page and its assets
load, a browser (Playwright) logs in with the UI token, creates a task from
the quick form and sees the model's answer in the task chat, without
JavaScript errors. The task is also checked through the core API.
"""
from __future__ import annotations

import tempfile
import time
import urllib.request
from pathlib import Path

from common import UI_TOKEN, free_port, mock_registry, ok, rpc, run_webui, start_server, stop_server


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="asgend-r1-") as tmp_name:
        tmp = Path(tmp_name)
        (tmp / "project").mkdir()
        started = time.monotonic()
        proc = start_server(free_port(), tmp / "r1.sqlite3", model_registry=mock_registry(), ui_enabled=True,
                            project_root=tmp / "project")
        try:
            base = f"http://127.0.0.1:{proc.ui_port}"
            with urllib.request.urlopen(base + "/", timeout=5) as response:
                html = response.read().decode()
            assert response.status == 200 and 'id="tokenDialog"' in html and "app.js" in html, html[:400]
            for asset in ("/assets/app.js", "/assets/style.css"):
                with urllib.request.urlopen(base + asset, timeout=5) as response:
                    assert response.status == 200 and len(response.read()) > 1000, asset
            ok(f"daemon + WebUI up in {time.monotonic() - started:.2f} s")

            report = run_webui(proc.ui_port, "dialog", "Скажи привет. MOCK_CLASS=low", tmp / "r1.png")
            assert report["status"] == "Завершена", report
            assert "Mock agent result" in report["chat"], report["chat"][-1500:]
            assert not report["errors"], report["errors"]
            ok(f"browser dialog: connected in {report['connected_ms']} ms, answered in {report['total_ms']} ms")

            tasks = rpc(proc.test_port, {"op": "list_tasks", "limit": 10}).get("tasks", [])
            mine = [t for t in tasks if "Скажи привет" in (t.get("task") or t.get("title") or "")]
            assert mine and mine[0]["status"] == "completed", tasks
            ok("task created by the WebUI is completed in the core")
        finally:
            stop_server(proc)
    print("regression 1 (WebUI end to end) passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
