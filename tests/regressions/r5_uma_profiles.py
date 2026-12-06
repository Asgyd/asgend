#!/usr/bin/env python3
"""Regression §16.2.5: memory on shared-memory (UMA) machines was counted wrongly.

Each machine is described as a directory tree (/proc/meminfo, /sys/class/drm,
/sys/class/kfd, /sys/fs/cgroup, /etc/nv_tegra_release, /dev/dri) and the
daemon reads it through ASGEND_HOST_ROOT. The `models` operation must report
the right GPU kind, monitor source and budgets (spec §7.2): a firmware
carve-out of an APU is part of one system pool and is counted once; only a
discrete card is a second pool. Budget arithmetic itself is covered by
memplan_unit; this test covers detection end to end.
"""
from __future__ import annotations

import os
import tempfile
from pathlib import Path

from common import free_port, mock_registry, ok, rpc, start_server, stop_server

MIB = 1024 * 1024
TOTAL_MB, AVAILABLE_MB = 32768, 24576


def reserve(total_mb: int) -> int:
    value = min(max(total_mb // 8, 768), 4096)
    return min(value, total_mb // 3)


def write(root: Path, path: str, text: str = "") -> None:
    target = root / path.lstrip("/")
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_text(text)


def amd_card(root: Path, card: str, total_mb: int, used_mb: int, sclk=True, pcie=False) -> None:
    base = f"/sys/class/drm/{card}/device"
    write(root, f"{base}/mem_info_vram_total", f"{total_mb * MIB}\n")
    write(root, f"{base}/mem_info_vram_used", f"{used_mb * MIB}\n")
    if sclk:
        write(root, f"{base}/pp_dpm_sclk", "0: 400Mhz\n1: 2200Mhz *\n")
    if pcie:
        write(root, f"{base}/pp_dpm_pcie", "0: 2.5GT/s, x1\n1: 16.0GT/s, x16 *\n")
    (root / f"sys/class/drm/{card}-DP-1").mkdir(parents=True, exist_ok=True)  # connectors are ignored


def kfd_node(root: Path, node: int, cpu_cores: int, simds: int) -> None:
    write(root, f"/sys/class/kfd/kfd/topology/nodes/{node}/properties",
          f"cpu_cores_count {cpu_cores}\nsimd_count {simds}\nmem_banks_count 1\n")


def machine(root: Path, total_mb=TOTAL_MB, available_mb=AVAILABLE_MB) -> None:
    write(root, "/proc/meminfo", f"MemTotal: {total_mb * 1024} kB\nMemFree: {available_mb * 512} kB\n"
                                 f"MemAvailable: {available_mb * 1024} kB\nBuffers: 0 kB\nCached: 0 kB\n")


def uma(carve_total: int, carve_used: int) -> dict:
    return dict(mode="shared_system_ram", planner="uma",
                now=AVAILABLE_MB + carve_total - carve_used - reserve(TOTAL_MB),
                empty=TOTAL_MB + carve_total - reserve(TOTAL_MB), vram_now=0, vram_empty=0)


def discrete(vram_total: int, vram_used: int) -> dict:
    return dict(mode="dedicated_vram", planner="discrete", now=AVAILABLE_MB - reserve(TOTAL_MB),
                empty=TOTAL_MB - reserve(TOTAL_MB), vram_now=vram_total - vram_used, vram_empty=vram_total)


def shared_without_carveout(source: str) -> dict:
    return dict(mode="shared_system_ram", planner="uma", now=AVAILABLE_MB - reserve(TOTAL_MB),
                empty=TOTAL_MB - reserve(TOTAL_MB), vram_now=0, vram_empty=0, source=source)


def build_profiles():
    """(name, builder(root), expected)."""
    profiles = []

    def add(name, expected, *steps):
        def build(root: Path):
            machine(root)
            for step in steps:
                step(root)
        profiles.append((name, build, expected))

    add("APU, 512 MiB carve-out", dict(uma(512, 64), source="drm-uma"),
        lambda r: amd_card(r, "card0", 512, 64))
    add("APU, 4 GiB carve-out (power states, no PCIe link)", dict(uma(4096, 512), source="drm-uma"),
        lambda r: amd_card(r, "card0", 4096, 512))
    add("APU, 8 GiB carve-out reported by KFD", dict(uma(8192, 1024), source="drm-uma"),
        lambda r: amd_card(r, "card0", 8192, 1024, pcie=True), lambda r: kfd_node(r, 0, 16, 32))
    add("discrete 24 GiB card", dict(discrete(24576, 1024), source="drm-sysfs"),
        lambda r: amd_card(r, "card0", 24576, 1024, pcie=True), lambda r: kfd_node(r, 0, 16, 0),
        lambda r: kfd_node(r, 1, 0, 96))
    add("discrete 2 GiB card (small, but has a PCIe link)", dict(discrete(2048, 128), source="drm-sysfs"),
        lambda r: amd_card(r, "card0", 2048, 128, pcie=True))
    add("APU + discrete 16 GiB: the discrete card is the GPU pool", dict(discrete(16384, 0), source="drm-sysfs"),
        lambda r: amd_card(r, "card0", 512, 100), lambda r: amd_card(r, "card1", 16384, 0, pcie=True),
        lambda r: kfd_node(r, 0, 8, 16), lambda r: kfd_node(r, 1, 0, 64))
    add("Intel iGPU (DRM device without VRAM counters)", shared_without_carveout("drm-shared-system-ram"),
        lambda r: (r / "sys/class/drm/card0/device").mkdir(parents=True), lambda r: (r / "dev/dri").mkdir(parents=True))
    add("NVIDIA Jetson / Tegra", dict(shared_without_carveout("tegra-uma")),
        lambda r: write(r, "/etc/nv_tegra_release", "# R36 (release), REVISION: 3.0\n"))
    profiles.append(("no GPU, cgroup v2 limit 8 GiB", lambda r: (machine(r), write(r, "/sys/fs/cgroup/memory.max", f"{8192 * MIB}\n"),
                                                               write(r, "/sys/fs/cgroup/memory.current", f"{2048 * MIB}\n")),
                     dict(mode="unavailable", planner="none", now=6144 - reserve(8192), empty=8192 - reserve(8192),
                          vram_now=0, vram_empty=0, source="unavailable", cgroup=8192)))
    profiles.append(("APU 4 GiB inside a cgroup limit of 16 GiB",
                     lambda r: (machine(r), amd_card(r, "card0", 4096, 0), write(r, "/sys/fs/cgroup/memory.max", f"{16384 * MIB}\n"),
                                write(r, "/sys/fs/cgroup/memory.current", f"{4096 * MIB}\n")),
                     dict(mode="shared_system_ram", planner="uma", now=12288 + 4096 - reserve(16384),
                          empty=16384 + 4096 - reserve(16384), vram_now=0, vram_empty=0, source="drm-uma", cgroup=16384)))
    return profiles


def main() -> int:
    saved = os.environ.get("ASGEND_HOST_ROOT")
    failures = []
    try:
        for name, build, expected in build_profiles():
            with tempfile.TemporaryDirectory(prefix="asgend-r5-") as tmp_name:
                tmp = Path(tmp_name)
                host = tmp / "host"
                build(host)
                (tmp / "project").mkdir()
                os.environ["ASGEND_HOST_ROOT"] = str(host)
                proc = start_server(free_port(), tmp / "r5.sqlite3", model_registry=mock_registry(),
                                    project_root=tmp / "project")
                try:
                    res = rpc(proc.test_port, {"op": "models"})["resources"]
                finally:
                    stop_server(proc)
            planner = res["planner"]
            got = dict(mode=res["gpu_memory_mode"], planner=planner["gpu_mode"], source=res["vram_monitor"],
                       now=planner["budget_ram_now_mb"], empty=planner["budget_ram_empty_mb"],
                       vram_now=planner["budget_vram_now_mb"], vram_empty=planner["budget_vram_empty_mb"])
            want = {k: expected[k] for k in got}
            if "cgroup" in expected:
                got["cgroup"] = res["cgroup_limit_mb"] if res["cgroup_limited"] else None
                want["cgroup"] = expected["cgroup"]
            if got != want:
                failures.append((name, {k: (got[k], want[k]) for k in got if got[k] != want[k]}))
                print(f"[regression] {name}: FAIL {failures[-1][1]}", flush=True)
            else:
                ok(f"{name}: {got['source']}, {got['planner']}, RAM budget {got['now']}/{got['empty']} MB, "
                   f"VRAM {got['vram_now']}/{got['vram_empty']} MB")
    finally:
        if saved is None:
            os.environ.pop("ASGEND_HOST_ROOT", None)
        else:
            os.environ["ASGEND_HOST_ROOT"] = saved
    assert not failures, failures
    print("regression 5 (UMA memory profiles) passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
