#!/usr/bin/env python3
"""Phase 2: LRU eviction in the running daemon on a simulated 7000 MB UMA machine.

Two managed models whose estimates cannot both fit are started one after the
other: the planner must stop the idle, least recently used one, keep a pinned
(start_at_boot) model, and charge each loaded model once in a single pool.
"""
from __future__ import annotations

import importlib.util
import json
import os
import signal
import sys
import tempfile
from pathlib import Path

BINARY = Path(sys.argv[1]).resolve()
PROJECT = Path(sys.argv[2]).resolve()

script = PROJECT / "tests" / "integration.py"
saved_argv = sys.argv[:]
sys.argv = [str(script), str(BINARY), str(PROJECT)]
spec = importlib.util.spec_from_file_location("asgend_memory_integration", script)
integration = importlib.util.module_from_spec(spec)
spec.loader.exec_module(integration)
sys.argv = saved_argv
rpc, free_port = integration.rpc, integration.free_port


def managed(model_id: str, tier: str, ram_mb: int, work: Path, log: Path, **extra) -> dict:
    port = free_port()
    model = {"id": model_id, "name": model_id, "enabled": True, "auto_start": True, "start_at_boot": False,
             "executable": sys.executable, "model_path": "", "working_directory": str(work), "tier": tier,
             "args": [str(PROJECT / "tests" / "managed_model_server.py"), "--port", str(port), "--tag", model_id,
                      "--requests", str(log)],
             "port": port, "base_url": f"http://127.0.0.1:{port}/v1", "health_url": f"http://127.0.0.1:{port}/health",
             "model_name": model_id, "ram_estimate_mb": ram_mb, "vram_estimate_mb": 0,
             "startup_timeout_seconds": 8, "shutdown_timeout_seconds": 2, "request_timeout_seconds": 5,
             "temperature": 0.1, "api_key": ""}
    model.update(extra)
    return model


def running(port: int) -> dict:
    status = rpc(port, {"op": "health"})["model_status"]
    return {row["id"]: row for row in status["models"] + status["decision_models"]}


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="asgend-memory-") as tmp:
        work = Path(tmp)
        log = work / "requests.jsonl"
        # Each model: 3000 MB weights + 384 MB runtime + KV (~3.5 GB). Two never fit in 7000 MB.
        registry = {
            "defaults": {"model_id": "model-a", "analysis_model_id": "model-b", "decision_model_id": "router"},
            "models": [managed("model-a", "high", 3000, work, log), managed("model-b", "high", 3000, work, log)],
            "decision_models": [managed("router", "decision", 200, work, log, auto_start=False, start_at_boot=True)],
        }
        proc = integration.start_server(free_port(), work / "tasks.sqlite3", model_registry=registry,
                                        memory={"reserve_mb": 0, "gpu_mode": "uma",
                                                "simulate": {"ram_mb": 7000, "vram_mb": 0}})
        try:
            port = proc.test_port
            planner = rpc(port, {"op": "models"})["resources"]["planner"]
            assert planner["simulated"] is True and planner["gpu_mode"] == "uma", planner
            assert planner["budget_vram_now_mb"] == 0, planner          # one pool: nothing counted twice
            rows = running(port)
            assert rows["router"]["running"] and not rows["model-a"]["running"], rows
            router_ram = rows["router"]["loaded_ram_mb"]
            assert 0 < router_ram < 2000, rows["router"]

            assert rpc(port, {"op": "model_start", "model_id": "model-a"})["ok"]
            rows = running(port)
            assert rows["model-a"]["running"] and rows["model-a"]["loaded_ram_mb"] > 3000, rows["model-a"]
            budget = rpc(port, {"op": "models"})["resources"]["planner"]["budget_ram_now_mb"]
            assert budget == 7000 - router_ram - rows["model-a"]["loaded_ram_mb"], (budget, rows)

            reply = rpc(port, {"op": "model_start", "model_id": "model-b"}, timeout=15)
            assert reply["ok"], reply
            rows = running(port)
            assert rows["model-b"]["running"], rows["model-b"]
            assert not rows["model-a"]["running"] and rows["model-a"]["loaded_ram_mb"] == 0, rows["model-a"]
            assert rows["router"]["running"], "pinned start_at_boot model must not be evicted"
            assert rows["model-b"]["last_used_tick"] > rows["router"]["last_used_tick"], rows

            # Back to A: B is now the least recently used idle model.
            assert rpc(port, {"op": "model_start", "model_id": "model-a"}, timeout=15)["ok"]
            rows = running(port)
            assert rows["model-a"]["running"] and not rows["model-b"]["running"] and rows["router"]["running"], rows

            # SIGHUP hot-reloads [memory]: a larger simulated machine raises the budget without restart.
            config_path = work / "config.json"
            config = json.loads(config_path.read_text(encoding="utf-8"))
            config["memory"]["simulate"]["ram_mb"] = 20000
            config_path.write_text(json.dumps(config), encoding="utf-8")
            before = rpc(port, {"op": "models"})["resources"]["planner"]["budget_ram_empty_mb"]
            os.kill(proc.pid, signal.SIGHUP)
            integration.wait_for(lambda: rpc(port, {"op": "models"})["resources"]["planner"]["budget_ram_empty_mb"] == 20000 or None,
                                 timeout=5)
            assert before == 7000 and proc.poll() is None
        finally:
            integration.stop_server(proc)
    print("memory eviction e2e passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
