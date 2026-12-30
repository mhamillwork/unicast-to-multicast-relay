#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Isolated cloud gateways: payload, isolation, reload, reflector failover.

Each gateway runs in its own Docker network namespace so a receiver cannot
mistake a local loopback echo for a reflector delivery.
"""

from __future__ import annotations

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
    docker_rm,
    ensure_suite_image,
    fail,
    main_guard,
    wait_until,
)


NET = "gp-cloud-net"
GROUP = "239.1.1.10"
PORT = 5000
REF = "172.29.92.10"
A = "172.29.92.11"
B = "172.29.92.12"
C = "172.29.92.13"
STB = "172.29.92.14"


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


def recv(container: str, timeout_ms: int = 4000, count: int = 1) -> subprocess.Popen:
    return subprocess.Popen(
        [
            "docker", "exec", container, "/usr/local/bin/gpctl",
            "mcast-recv", "127.0.0.1", GROUP, str(PORT), str(count), str(timeout_ms),
        ],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
    )


def send(container: str, payload: str) -> None:
    r = docker(
        "exec", container, "/usr/local/bin/gpctl",
        "mcast-send", "127.0.0.1", GROUP, str(PORT), payload, check=False,
    )
    if r.returncode != 0:
        fail(f"{container} send failed: {r.stderr}")


def expect(proc: subprocess.Popen, payload: str, label: str) -> None:
    out, err = proc.communicate(timeout=6)
    if proc.returncode != 0 or (out or "").strip() != payload:
        fail(f"{label}: expected {payload!r}, got rc={proc.returncode} out={out!r} err={err!r}")


def cloud_conf(gw: int, reflector: str, cluster: int = 1001, standby: str = "") -> str:
    extra = f"reflector_standby = {standby}\n" if standby else ""
    return f"""role = cloud
cluster_id = {cluster}
gateway_id = {gw}
bind_addr = 0.0.0.0
data_port = 7000
ctrl_port = 7001
reflector_active = {reflector}
{extra}hb_interval_ms = 200
hb_miss_limit = 3
group = feed-a {PORT} {GROUP}
log_level = info
"""


def cleanup(*names: str) -> None:
    docker_rm(*names)
    docker_net_rm(NET)


def test_pair(tmp: Path) -> None:
    cleanup("gp-cl-ref", "gp-cl-a", "gp-cl-b")
    docker_net_rm(NET)
    docker("network", "create", "--subnet=172.29.92.0/24", NET)
    write(tmp / "ref.conf", f"""role = reflector
cluster_id = 1001
bind_addr = 0.0.0.0
data_port = 7000
ctrl_port = 7001
hb_interval_ms = 200
log_level = info
""")
    write(tmp / "a.conf", cloud_conf(101, f"{REF}:7000:7001"))
    write(tmp / "b.conf", cloud_conf(102, f"{REF}:7000:7001"))
    docker(
        "run", "-d", "--name", "gp-cl-ref", "--network", NET, "--ip", REF,
        "-v", f"{tmp}/ref.conf:/cfg.conf:ro",
        "--entrypoint", "/usr/local/bin/group-plane", IMAGE, "-c", "/cfg.conf",
    )
    start_cloud("gp-cl-a", A, tmp / "a.conf")
    start_cloud("gp-cl-b", B, tmp / "b.conf")
    if not wait_until(6.0, lambda: logs("gp-cl-ref").count("gateway joined:") >= 2):
        fail(f"gateways did not join:\n{logs('gp-cl-ref')}")

    rx = recv("gp-cl-b")
    time.sleep(0.4)
    send("gp-cl-a", "CLOUD-A-TO-B")
    expect(rx, "CLOUD-A-TO-B", "A->B")

    rx = recv("gp-cl-a")
    time.sleep(0.4)
    send("gp-cl-b", "CLOUD-B-TO-A")
    expect(rx, "CLOUD-B-TO-A", "B->A")
    print("PASS cloud pair payload")


def test_wrong_cluster(tmp: Path) -> None:
    write(tmp / "bad.conf", cloud_conf(202, f"{REF}:7000:7001", cluster=2002))
    start_cloud("gp-cl-bad", C, tmp / "bad.conf")
    time.sleep(0.8)
    if "gateway joined: cluster=2002" in logs("gp-cl-ref"):
        fail("reflector accepted a gateway from another cluster")
    rx = recv("gp-cl-b", 1500)
    time.sleep(0.3)
    send("gp-cl-bad", "WRONG-CLUSTER")
    out, err = rx.communicate(timeout=3)
    if rx.returncode == 0 and "WRONG-CLUSTER" in ((out or "") + (err or "")):
        fail("wrong-cluster payload crossed the reflector")
    print("PASS wrong cluster rejected")
    docker_rm("gp-cl-bad")


def test_reload(tmp: Path) -> None:
    write(
        tmp / "a.conf",
        cloud_conf(101, f"{REF}:7000:7001") + "group = feed-b 5001 239.1.1.11\nlog_level = debug\n",
    )
    docker("kill", "-s", "HUP", "gp-cl-a")
    time.sleep(0.4)
    docker("kill", "-s", "USR1", "gp-cl-a")
    docker("kill", "-s", "USR1", "gp-cl-ref")
    time.sleep(0.3)
    if "SIGHUP reloaded gateway config" not in logs("gp-cl-a"):
        fail("gateway did not reload on SIGHUP")
    if "gateway stats:" not in logs("gp-cl-a"):
        fail("gateway SIGUSR1 stats missing")
    if "reflector stats:" not in logs("gp-cl-ref"):
        fail("reflector SIGUSR1 stats missing")
    print("PASS reload and stats")


def test_failover(tmp: Path) -> None:
    cleanup("gp-cl-ref", "gp-cl-a", "gp-cl-b", "gp-cl-stb")
    docker_net_rm(NET)
    docker("network", "create", "--subnet=172.29.92.0/24", NET)
    write(tmp / "act.conf", f"""role = reflector
cluster_id = 1001
bind_addr = 0.0.0.0
data_port = 7000
ctrl_port = 7001
hb_interval_ms = 200
hb_miss_limit = 3
log_level = info
""")
    write(tmp / "stb.conf", f"""role = reflector
cluster_id = 1001
bind_addr = 0.0.0.0
data_port = 7000
ctrl_port = 7001
hb_interval_ms = 200
hb_miss_limit = 3
log_level = info
""")
    write(tmp / "a.conf", cloud_conf(101, f"{REF}:7000:7001", standby=f"{STB}:7000:7001"))
    write(tmp / "b.conf", cloud_conf(102, f"{REF}:7000:7001", standby=f"{STB}:7000:7001"))
    docker(
        "run", "-d", "--name", "gp-cl-ref", "--network", NET, "--ip", REF,
        "-v", f"{tmp}/act.conf:/cfg.conf:ro",
        "--entrypoint", "/usr/local/bin/group-plane", IMAGE, "-c", "/cfg.conf",
    )
    docker(
        "run", "-d", "--name", "gp-cl-stb", "--network", NET, "--ip", STB,
        "-v", f"{tmp}/stb.conf:/cfg.conf:ro",
        "--entrypoint", "/usr/local/bin/group-plane", IMAGE, "-c", "/cfg.conf",
    )
    start_cloud("gp-cl-a", A, tmp / "a.conf")
    start_cloud("gp-cl-b", B, tmp / "b.conf")
    if not wait_until(6.0, lambda: logs("gp-cl-ref").count("gateway joined:") >= 2):
        fail("failover pair did not register with the active reflector")

    rx = recv("gp-cl-b", 4000)
    time.sleep(0.3)
    send("gp-cl-a", "BEFORE-FO")
    expect(rx, "BEFORE-FO", "before failover")
    docker("kill", "gp-cl-ref")
    if not wait_until(4.0, lambda: "failing over to reflector[1]" in logs("gp-cl-a")):
        fail(f"gateway did not fail over:\n{logs('gp-cl-a')}")
    rx = recv("gp-cl-b", 5000)
    time.sleep(0.5)
    send("gp-cl-a", "AFTER-FO")
    expect(rx, "AFTER-FO", "after failover")
    print("PASS reflector failover")


def run() -> None:
    ensure_suite_image()
    tmp = Path(tempfile.mkdtemp(prefix="gp-cloud-"))
    try:
        test_pair(tmp)
        test_wrong_cluster(tmp)
        test_reload(tmp)
        test_failover(tmp)
        print("ALL LOCAL CLOUD TESTS PASSED")
    finally:
        cleanup("gp-cl-ref", "gp-cl-a", "gp-cl-b", "gp-cl-bad", "gp-cl-stb")
        for p in tmp.glob("*"):
            p.unlink()
        tmp.rmdir()


if __name__ == "__main__":
    main_guard(run)
