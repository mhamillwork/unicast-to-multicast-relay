#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Memory, CPU, scale, and flood checks in isolated Docker namespaces."""

from __future__ import annotations

import os
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "lib"))
from harness import (
    IMAGE,
    docker,
    docker_net_rm,
    docker_pid,
    docker_rm,
    ensure_suite_image,
    fail,
    main_guard,
    read_cpu_ticks,
    read_rss_kb,
    wait_until,
)


NET = "gp-perf-net"
GROUP = "239.40.0.1"
PORT = 5000
REF = "172.29.93.10"
RSS_IDLE_MAX_KB = int(os.environ.get("GP_RSS_IDLE_MAX_KB", "65536"))
SCALE_GROUPS = int(os.environ.get("GP_SCALE_GROUPS", "64"))
SCALE_GWS = int(os.environ.get("GP_SCALE_GWS", "16"))
FLOOD_SECS = float(os.environ.get("GP_FLOOD_SECS", "3"))


def logs(name: str) -> str:
    r = docker("logs", name, check=False)
    return (r.stdout or "") + (r.stderr or "")


def write(path: Path, text: str) -> None:
    path.write_text(text)


def start_cloud(name: str, ip: str, conf: Path) -> None:
    docker(
        "run", "-d", "--name", name, "--network", NET, "--ip", ip,
        "--cap-add=NET_ADMIN",
        "-v", f"{conf}:/cfg.conf:ro",
        "--entrypoint", "/bin/sh", IMAGE, "-c",
        "ip link set lo multicast on && ip route replace 239.0.0.0/8 dev lo && exec group-plane -c /cfg.conf",
    )


def start_ref(name: str, ip: str, conf: Path) -> None:
    docker(
        "run", "-d", "--name", name, "--network", NET, "--ip", ip,
        "-v", f"{conf}:/cfg.conf:ro",
        "--entrypoint", "/usr/local/bin/group-plane", IMAGE, "-c", "/cfg.conf",
    )


def stats_line(name: str, prefix: str) -> str:
    docker("kill", "-s", "USR1", name)
    time.sleep(0.25)
    text = logs(name)
    lines = [ln for ln in text.splitlines() if prefix in ln]
    if not lines:
        fail(f"{name} missing {prefix}")
    return lines[-1]


def all_names() -> list[str]:
    return ["gp-pf-ref", "gp-pf-gw", "gp-pf-a", "gp-pf-b"] + [
        f"gp-pf-g{i}" for i in range(SCALE_GWS)
    ]


def cleanup(*_names: str) -> None:
    docker_rm(*all_names())
    docker_net_rm(NET)


def reset_net() -> None:
    docker_net_rm(NET)
    created = docker("network", "create", "--subnet=172.29.93.0/24", NET, check=False)
    if created.returncode != 0:
        docker_net_rm(NET)
        docker("network", "create", "--subnet=172.29.93.0/24", NET)


def test_idle_rss(tmp: Path) -> None:
    cleanup("gp-pf-ref", "gp-pf-gw")
    reset_net()
    write(
        tmp / "ref.conf",
        """role = reflector
cluster_id = 1001
bind_addr = 0.0.0.0
data_port = 7000
ctrl_port = 7001
log_level = info
""",
    )
    write(
        tmp / "gw.conf",
        f"""role = cloud
cluster_id = 1001
gateway_id = 11
bind_addr = 0.0.0.0
data_port = 7000
ctrl_port = 7001
reflector_active = {REF}:7000:7001
group = feed-a {PORT} {GROUP}
log_level = info
""",
    )
    start_ref("gp-pf-ref", REF, tmp / "ref.conf")
    start_cloud("gp-pf-gw", "172.29.93.11", tmp / "gw.conf")
    time.sleep(0.6)
    ref_rss = read_rss_kb(docker_pid("gp-pf-ref"))
    gw_rss = read_rss_kb(docker_pid("gp-pf-gw"))
    print(f"idle RSS reflector={ref_rss} KiB gateway={gw_rss} KiB")
    if ref_rss > RSS_IDLE_MAX_KB:
        fail(f"reflector idle RSS {ref_rss} KiB exceeds {RSS_IDLE_MAX_KB}")
    if gw_rss > RSS_IDLE_MAX_KB:
        fail(f"gateway idle RSS {gw_rss} KiB exceeds {RSS_IDLE_MAX_KB}")
    print("PASS idle RSS")


def test_scale_groups(tmp: Path) -> None:
    cleanup("gp-pf-ref", "gp-pf-a", "gp-pf-b")
    reset_net()
    groups = "\n".join(
        f"group = g{i} {5000 + i} 239.41.{i // 256}.{i % 256}"
        for i in range(SCALE_GROUPS)
    )
    write(
        tmp / "ref.conf",
        """role = reflector
cluster_id = 1001
bind_addr = 0.0.0.0
data_port = 7000
ctrl_port = 7001
hb_interval_ms = 200
log_level = info
""",
    )
    for name, gw, ip in (("a", 21, "172.29.93.11"), ("b", 22, "172.29.93.12")):
        write(
            tmp / f"{name}.conf",
            f"""role = cloud
cluster_id = 1001
gateway_id = {gw}
bind_addr = 0.0.0.0
data_port = 7000
ctrl_port = 7001
reflector_active = {REF}:7000:7001
hb_interval_ms = 200
{groups}
log_level = info
""",
        )
    start_ref("gp-pf-ref", REF, tmp / "ref.conf")
    start_cloud("gp-pf-a", "172.29.93.11", tmp / "a.conf")
    start_cloud("gp-pf-b", "172.29.93.12", tmp / "b.conf")
    if not wait_until(8.0, lambda: logs("gp-pf-ref").count("gateway joined:") >= 2):
        fail(f"scaled gateways did not join:\n{logs('gp-pf-ref')}")
    t0 = time.perf_counter()
    rx = subprocess.Popen(
        [
            "docker", "exec", "gp-pf-b", "/usr/local/bin/gpctl",
            "mcast-recv", "127.0.0.1", "239.41.0.0", "5000", "1", "3000",
        ],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
    )
    time.sleep(0.3)
    tx = docker(
        "exec", "gp-pf-a", "/usr/local/bin/gpctl",
        "mcast-send", "127.0.0.1", "239.41.0.0", "5000", "SCALE-OK",
        check=False,
    )
    out, err = rx.communicate(timeout=4)
    dt_ms = (time.perf_counter() - t0) * 1000.0
    if rx.returncode != 0 or (out or "").strip() != "SCALE-OK":
        fail(f"scaled group delivery failed: {out!r} {err!r} tx={tx.stderr}")
    stats = stats_line("gp-pf-ref", "reflector stats:")
    tx_data = int(stats.split("tx_data=")[1].split()[0])
    if tx_data < 1:
        fail("scaled delivery never crossed the reflector")
    print(f"PASS {SCALE_GROUPS}-group delivery in {dt_ms:.1f} ms")


def test_scale_gateways(tmp: Path) -> None:
    cleanup()
    reset_net()
    write(
        tmp / "ref.conf",
        """role = reflector
cluster_id = 1001
bind_addr = 0.0.0.0
data_port = 7000
ctrl_port = 7001
hb_interval_ms = 200
log_level = info
""",
    )
    start_ref("gp-pf-ref", REF, tmp / "ref.conf")
    try:
        for i in range(SCALE_GWS):
            write(
                tmp / f"gw{i}.conf",
                f"""role = cloud
cluster_id = 1001
gateway_id = {1000 + i}
bind_addr = 0.0.0.0
data_port = 7000
ctrl_port = 7001
reflector_active = {REF}:7000:7001
hb_interval_ms = 200
group = feed-a {PORT} {GROUP}
log_level = error
""",
            )
            start_cloud(f"gp-pf-g{i}", f"172.29.93.{20 + i}", tmp / f"gw{i}.conf")

        def joined() -> bool:
            line = stats_line("gp-pf-ref", "reflector stats:")
            return f"active_gws={SCALE_GWS} " in line or line.endswith(f"active_gws={SCALE_GWS}")

        if not wait_until(12.0, joined, 0.5):
            fail(f"reflector did not reach active_gws={SCALE_GWS}:\n{logs('gp-pf-ref')[-1500:]}")
        rss = read_rss_kb(docker_pid("gp-pf-ref"))
        print(f"PASS {SCALE_GWS} gateways registered; reflector RSS={rss} KiB")
        if rss > RSS_IDLE_MAX_KB * 4:
            fail(f"reflector RSS {rss} KiB grew too far with {SCALE_GWS} gateways")
    finally:
        cleanup()


def test_flood_keeps_heartbeats(tmp: Path) -> None:
    cleanup("gp-pf-ref", "gp-pf-a", "gp-pf-b")
    reset_net()
    write(
        tmp / "ref.conf",
        """role = reflector
cluster_id = 1001
bind_addr = 0.0.0.0
data_port = 7000
ctrl_port = 7001
hb_interval_ms = 200
hb_miss_limit = 3
log_level = info
""",
    )
    for name, gw in (("a", 31), ("b", 32)):
        write(
            tmp / f"{name}.conf",
            f"""role = cloud
cluster_id = 1001
gateway_id = {gw}
bind_addr = 0.0.0.0
data_port = 7000
ctrl_port = 7001
reflector_active = {REF}:7000:7001
hb_interval_ms = 200
hb_miss_limit = 3
group = feed-a {PORT} {GROUP}
log_level = info
""",
        )
    start_ref("gp-pf-ref", REF, tmp / "ref.conf")
    start_cloud("gp-pf-a", "172.29.93.11", tmp / "a.conf")
    start_cloud("gp-pf-b", "172.29.93.12", tmp / "b.conf")
    if not wait_until(8.0, lambda: logs("gp-pf-ref").count("gateway joined:") >= 2):
        fail("flood pair did not join")
    before = stats_line("gp-pf-ref", "reflector stats:")
    flood = subprocess.Popen(
        [
            "docker", "exec", "gp-pf-a", "/usr/local/bin/mcast-dummy-driver",
            "-g", GROUP, "-p", str(PORT), "-i", "127.0.0.1",
            "-n", "flood", "-t", "1", "-l", "error",
        ],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
    )
    try:
        cpu0 = read_cpu_ticks(docker_pid("gp-pf-ref"))
        t0 = time.time()
        time.sleep(FLOOD_SECS)
        cpu1 = read_cpu_ticks(docker_pid("gp-pf-ref"))
        elapsed = max(time.time() - t0, 0.001)
        after = stats_line("gp-pf-ref", "reflector stats:")
        if "failing over" in logs("gp-pf-a") or "failing over" in logs("gp-pf-b"):
            fail("heartbeat failover occurred during flood")
        if after == before:
            fail("reflector did not answer SIGUSR1 during flood")
        ticks = cpu1 - cpu0
        print(f"PASS flood {FLOOD_SECS}s; reflector CPU ticks={ticks} ({ticks / elapsed:.1f}/s)")
        rss = read_rss_kb(docker_pid("gp-pf-ref"))
        print(f"reflector RSS after flood={rss} KiB")
        if rss > RSS_IDLE_MAX_KB * 4:
            fail(f"reflector RSS {rss} KiB after flood exceeds budget")
    finally:
        flood.terminate()
        try:
            flood.wait(timeout=2)
        except subprocess.TimeoutExpired:
            flood.kill()
        docker("exec", "gp-pf-a", "killall", "mcast-dummy-driver", check=False)


def run() -> None:
    ensure_suite_image()
    tmp = Path(tempfile.mkdtemp(prefix="gp-perf-"))
    try:
        test_idle_rss(tmp)
        test_scale_groups(tmp)
        test_scale_gateways(tmp)
        test_flood_keeps_heartbeats(tmp)
        print("ALL RESOURCE TESTS PASSED")
    finally:
        cleanup()
        for p in tmp.glob("*"):
            p.unlink()
        tmp.rmdir()


if __name__ == "__main__":
    main_guard(run)
