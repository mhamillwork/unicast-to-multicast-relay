#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Docker role matrix: tun, cloud, lan, and bridge on one VXLAN reflector.

Every ordered pair exchanges a tagged payload. The underlay capture must
show unicast UDP on 7000/7001 and zero non-link-local multicast.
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
    Fail,
    docker,
    docker_net_rm,
    docker_rm,
    ensure_suite_image,
    fail,
    main_guard,
    parse_pcap_udp,
    vxlan_inner_group,
    vxlan_vni,
    wait_until,
)


UNDER = "gp-suite-under"
LAN = "gp-suite-lan"
REF_IP = "172.29.90.10"
TUN_IP = "172.29.90.11"
CLOUD_IP = "172.29.90.12"
BRIDGE_IP = "172.29.90.13"
LAN_UNDER_IP = "172.29.90.14"
TUN2_IP = "172.29.90.15"
LAN_LAN_IP = "172.29.91.10"
APP_IP = "172.29.91.11"
GROUP = "239.10.0.1"
PORT = 5000
NAMES = (
    "gp-mx-ref",
    "gp-mx-tun",
    "gp-mx-tun2",
    "gp-mx-cloud",
    "gp-mx-bridge",
    "gp-mx-lan",
    "gp-mx-app",
)


def cleanup() -> None:
    docker_rm(*NAMES)
    docker_net_rm(UNDER)
    docker_net_rm(LAN)


def write(path: Path, text: str) -> None:
    path.write_text(text)


def dexec(name: str, *args: str, check: bool = True) -> subprocess.CompletedProcess:
    return docker("exec", name, *args, check=check)


def start_capture() -> None:
    docker(
        "exec",
        "-d",
        "gp-mx-ref",
        "/bin/sh",
        "-c",
        "tcpdump -ni eth0 -U -w /tmp/underlay.pcap",
        check=False,
    )
    time.sleep(0.4)


def capture_pcap(tmp: Path) -> Path:
    docker("exec", "gp-mx-ref", "killall", "tcpdump", check=False)
    time.sleep(0.3)
    pcap = tmp / "underlay.pcap"
    docker("cp", "gp-mx-ref:/tmp/underlay.pcap", str(pcap))
    if not pcap.exists() or pcap.stat().st_size < 24:
        fail("underlay pcap was not captured")
    return pcap


def assert_underlay(pcap: Path) -> None:
    frames = parse_pcap_udp(pcap)
    data = 0
    ctrl = 0
    leaks = []
    tags = 0
    for src, dst, sport, dport, payload in frames:
        if dst.startswith(("239.", "228.", "232.")):
            leaks.append(f"{src}->{dst} udp {sport}->{dport}")
            continue
        if dport == 7000 or sport == 7000:
            vni = vxlan_vni(payload)
            group = vxlan_inner_group(payload)
            if vni != 1001:
                fail(f"UDP 7000 frame is not VXLAN VNI 1001: {src}->{dst} vni={vni}")
            if not group or not group.startswith("239."):
                fail(f"VXLAN inner destination is not multicast: {group}")
            data += 1
            if b"tun-TO-" in payload or b"cloud-TO-" in payload or b"lan-TO-" in payload or b"bridge-TO-" in payload:
                tags += 1
        elif dport == 7001 or sport == 7001:
            if payload[:4] != b"GPC2":
                fail(f"UDP 7001 frame is not GPC2 membership: {src}->{dst}")
            ctrl += 1
    if data < 1:
        fail("underlay capture saw no VXLAN data on UDP 7000")
    if ctrl < 1:
        fail("underlay capture saw no GPC2 membership on UDP 7001")
    if tags < 1:
        fail("underlay VXLAN payloads did not contain a matrix tag")
    if leaks:
        fail("non-link-local multicast leaked onto the underlay:\n" + "\n".join(leaks[:10]))
    print(f"PASS underlay capture ({data} VXLAN VNI 1001, {ctrl} GPC2, 0 mcast leaks)")


def reflector_drop_frame() -> int:
    docker("exec", "gp-mx-ref", "/bin/sh", "-c", "kill -USR1 1", check=False)
    time.sleep(0.3)
    logs = docker("logs", "gp-mx-ref", check=False)
    stats = (logs.stdout or "") + (logs.stderr or "")
    value = None
    for line in stats.splitlines():
        if "drop_frame=" in line:
            value = int(line.split("drop_frame=")[1].split()[0])
    if value is None:
        fail("reflector stats missing drop_frame")
    return value


def recv_cloud(container: str, payload_wait: str) -> subprocess.Popen:
    return subprocess.Popen(
        [
            "docker",
            "exec",
            container,
            "/usr/local/bin/gpctl",
            "mcast-recv",
            "127.0.0.1",
            GROUP,
            str(PORT),
            "1",
            "4000",
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )


def send_cloud(container: str, payload: str) -> None:
    r = docker(
        "exec",
        container,
        "/usr/local/bin/gpctl",
        "mcast-send",
        "127.0.0.1",
        GROUP,
        str(PORT),
        payload,
        check=False,
    )
    if r.returncode != 0:
        fail(f"{container} cloud send failed: {r.stderr}")


def recv_tun(payload_wait: str = "") -> subprocess.Popen:
    return subprocess.Popen(
        [
            "docker",
            "exec",
            "gp-mx-tun",
            "/usr/local/bin/tun-probe",
            "recv",
            GROUP,
            str(PORT),
            "any",
            "0",
            "4000",
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )


def send_tun(tag: str) -> None:
    r = docker(
        "exec",
        "gp-mx-tun",
        "/usr/local/bin/tun-probe",
        "send",
        GROUP,
        str(PORT),
        str(max(12, len(tag))),
        tag,
        check=False,
    )
    if r.returncode != 0:
        fail(f"tun send failed: {r.stderr}")


def recv_lan() -> subprocess.Popen:
    return subprocess.Popen(
        [
            "docker",
            "exec",
            "gp-mx-app",
            "/usr/local/bin/gpctl",
            "mcast-recv",
            APP_IP,
            GROUP,
            str(PORT),
            "1",
            "4000",
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )


def send_lan(payload: str) -> None:
    r = docker(
        "exec",
        "gp-mx-app",
        "/usr/local/bin/gpctl",
        "mcast-send",
        APP_IP,
        GROUP,
        str(PORT),
        payload,
        check=False,
    )
    if r.returncode != 0:
        fail(f"lan appliance send failed: {r.stderr}")


def recv_bridge() -> subprocess.Popen:
    return subprocess.Popen(
        [
            "docker",
            "exec",
            "gp-mx-bridge",
            "/usr/local/bin/gpctl",
            "mcast-recv",
            "127.0.0.1",
            GROUP,
            str(PORT),
            "1",
            "4000",
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )


def send_bridge(payload: str) -> None:
    send_cloud("gp-mx-bridge", payload)


def expect_payload(proc: subprocess.Popen, needle: str, label: str) -> None:
    out, err = proc.communicate(timeout=6)
    text = (out or "") + (err or "")
    if proc.returncode != 0 or needle not in text:
        fail(f"{label} did not receive {needle!r}: rc={proc.returncode} out={text!r}")


def pair_once(sender: str, receiver: str, tag: str) -> None:
    if receiver == "tun":
        rx = recv_tun()
    elif receiver == "cloud":
        rx = recv_cloud("gp-mx-cloud", tag)
    elif receiver == "lan":
        rx = recv_lan()
    elif receiver == "bridge":
        rx = recv_bridge()
    else:
        fail(f"unknown receiver {receiver}")
        return
    time.sleep(0.6)
    for _ in range(3):
        if sender == "tun":
            send_tun(tag)
        elif sender == "cloud":
            send_cloud("gp-mx-cloud", tag)
        elif sender == "lan":
            send_lan(tag)
        elif sender == "bridge":
            send_bridge(tag)
        else:
            fail(f"unknown sender {sender}")
        time.sleep(0.15)
    expect_payload(rx, tag, f"{sender}->{receiver}")


def pair(sender: str, receiver: str) -> None:
    tag = f"{sender}-TO-{receiver}"
    last = None
    for attempt in range(3):
        try:
            pair_once(sender, receiver, tag)
            print(f"PASS {sender} -> {receiver}")
            return
        except Fail as e:
            last = e
            time.sleep(0.5)
    lan_logs = docker("logs", "gp-mx-lan", check=False)
    fail(f"{last}; lan logs:\n{(lan_logs.stdout or '') + (lan_logs.stderr or '')}")


def disable_lan_snooping() -> None:
    info = docker("network", "inspect", LAN, "-f", "{{.Id}}")
    br = "br-" + info.stdout.strip()[:12]
    docker(
        "run",
        "--rm",
        "--privileged",
        "-v",
        "/sys:/sys",
        "--entrypoint",
        "/bin/sh",
        IMAGE,
        "-c",
        f"echo 0 > /sys/class/net/{br}/bridge/multicast_snooping",
    )


def run() -> None:
    ensure_suite_image()
    cleanup()
    tmp = Path(tempfile.mkdtemp(prefix="gp-matrix-"))
    try:
        docker("network", "create", "--subnet=172.29.90.0/24", UNDER)
        docker("network", "create", "--subnet=172.29.91.0/24", LAN)
        disable_lan_snooping()

        write(
            tmp / "reflector.conf",
            """role = reflector
cluster_id = 1001
bind_addr = 0.0.0.0
data_port = 7000
ctrl_port = 7001
max_payload = 1350
hb_interval_ms = 200
hb_miss_limit = 3
log_level = info
""",
        )
        write(
            tmp / "tun.conf",
            f"""role = tun
cluster_id = 1001
gateway_id = 101
bind_addr = 0.0.0.0
data_port = 7000
ctrl_port = 7001
reflector_active = {REF_IP}:7000:7001
tun_iface = gp0
tun_addr = auto
igmp_query_ms = 2000
max_payload = 1350
hb_interval_ms = 200
log_level = info
""",
        )
        write(
            tmp / "tun2.conf",
            f"""role = tun
cluster_id = 1001
gateway_id = 102
bind_addr = 0.0.0.0
data_port = 7000
ctrl_port = 7001
reflector_active = {REF_IP}:7000:7001
tun_iface = gp0
tun_addr = auto
igmp_query_ms = 2000
max_payload = 1350
hb_interval_ms = 200
log_level = info
""",
        )
        write(
            tmp / "cloud.conf",
            f"""role = cloud
cluster_id = 1001
gateway_id = 201
bind_addr = 0.0.0.0
data_port = 7000
ctrl_port = 7001
reflector_active = {REF_IP}:7000:7001
max_payload = 1350
hb_interval_ms = 200
group = feed-a {PORT} {GROUP}
log_level = info
""",
        )
        write(
            tmp / "bridge.conf",
            f"""role = bridge
cluster_id = 1001
gateway_id = 301
bind_addr = 0.0.0.0
data_port = 7000
ctrl_port = 7001
membership_port = 7003
health_port = 7004
reflector_active = {REF_IP}:7000:7001
mcast_iface = lo
max_payload = 1350
hb_interval_ms = 200
group = feed-a {PORT} {GROUP}
log_level = info
""",
        )
        write(
            tmp / "lan.conf",
            f"""role = lan
cluster_id = 1001
gateway_id = 401
bind_addr = 0.0.0.0
data_port = 7000
ctrl_port = 7001
reflector_active = {REF_IP}:7000:7001
lan_iface = eth1
max_payload = 1350
hb_interval_ms = 200
group = feed-a {PORT} {GROUP}
log_level = info
""",
        )

        docker(
            "run", "-d", "--name", "gp-mx-ref", "--network", UNDER, "--ip", REF_IP,
            "--cap-add=NET_RAW",
            "-v", f"{tmp}/reflector.conf:/cfg.conf:ro",
            "--entrypoint", "/usr/local/bin/group-plane", IMAGE, "-c", "/cfg.conf",
        )
        docker(
            "run", "-d", "--name", "gp-mx-tun", "--network", UNDER, "--ip", TUN_IP,
            "--cap-add=NET_ADMIN", "--device", "/dev/net/tun",
            "-v", f"{tmp}/tun.conf:/cfg.conf:ro",
            "--entrypoint", "/usr/local/bin/group-plane", IMAGE, "-c", "/cfg.conf",
        )
        docker(
            "run", "-d", "--name", "gp-mx-cloud", "--network", UNDER, "--ip", CLOUD_IP,
            "--cap-add=NET_ADMIN",
            "-v", f"{tmp}/cloud.conf:/cfg.conf:ro",
            "--entrypoint", "/bin/sh", IMAGE, "-c",
            "ip link set lo multicast on && ip route replace 239.0.0.0/8 dev lo && exec group-plane -c /cfg.conf",
        )
        docker(
            "run", "-d", "--name", "gp-mx-bridge", "--network", UNDER, "--ip", BRIDGE_IP,
            "--cap-add=NET_ADMIN", "--cap-add=NET_RAW",
            "-v", f"{tmp}/bridge.conf:/cfg.conf:ro",
            "--entrypoint", "/bin/sh", IMAGE, "-c",
            "ip link set lo multicast on && ip route replace 239.0.0.0/8 dev lo && exec group-plane -c /cfg.conf",
        )
        docker(
            "create", "--name", "gp-mx-lan", "--network", UNDER, "--ip", LAN_UNDER_IP,
            "--cap-add=NET_ADMIN",
            "-v", f"{tmp}/lan.conf:/cfg.conf:ro",
            "--entrypoint", "/bin/sh", IMAGE, "-c",
	"i=0; while [ $i -lt 25 ]; do ip link show eth1 >/dev/null 2>&1 && break; i=$((i+1)); sleep 0.2; done; ip link set eth1 multicast on; ip route replace 239.0.0.0/8 dev eth1; exec group-plane -c /cfg.conf",
        )
        docker("network", "connect", "--ip", LAN_LAN_IP, LAN, "gp-mx-lan")
        docker("start", "gp-mx-lan")
        time.sleep(1.0)
        docker(
            "run", "-d", "--name", "gp-mx-app", "--network", LAN, "--ip", APP_IP,
            "--cap-add=NET_ADMIN",
            "--entrypoint", "/bin/sh", IMAGE, "-c",
            "ip link set eth0 multicast on; ip route replace 239.0.0.0/8 dev eth0; sleep 3600",
        )

        def joined_all() -> bool:
            text = docker("logs", "gp-mx-ref", check=False)
            blob = (text.stdout or "") + (text.stderr or "")
            return blob.count("gateway joined:") >= 5

        docker(
            "run", "-d", "--name", "gp-mx-tun2", "--network", UNDER, "--ip", TUN2_IP,
            "--cap-add=NET_ADMIN", "--device", "/dev/net/tun",
            "-v", f"{tmp}/tun2.conf:/cfg.conf:ro",
            "--entrypoint", "/usr/local/bin/group-plane", IMAGE, "-c", "/cfg.conf",
        )

        if not wait_until(10.0, joined_all, 0.3):
            logs = docker("logs", "gp-mx-ref", check=False)
            fail(f"reflector did not see all five gateways:\n{logs.stdout}\n{logs.stderr}")

        iface = dexec("gp-mx-tun", "/usr/local/bin/tun-probe", "check-iface", "gp0", check=False)
        if iface.returncode != 0 or "multicast=1" not in (iface.stdout or ""):
            fail(f"gp0 flags bad: {iface.stdout} {iface.stderr}")

        start_capture()

        roles = ("tun", "cloud", "lan", "bridge")
        for src in roles:
            for dst in roles:
                if src == dst:
                    continue
                pair(src, dst)

        # L3 properties on the default tun path.
        rx = subprocess.Popen(
            [
                "docker", "exec", "gp-mx-tun", "/usr/local/bin/tun-probe",
                "recv", GROUP, str(PORT), "any", "0", "4000", "ACK-FROM-TUN",
            ],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        time.sleep(0.5)
        tx = docker(
            "exec", "gp-mx-cloud", "/usr/local/bin/gpctl",
            "mcast-send", "127.0.0.1", GROUP, str(PORT), "SRC-CHECK",
            check=False,
        )
        out, err = rx.communicate(timeout=6)
        text = (out or "") + (err or "")
        if "head=SRC-CHECK" not in text:
            fail(f"tun did not preserve cloud payload: {text}")
        print("PASS tun received cloud payload with gp0 delivery")

        jumbo_rx = subprocess.Popen(
            [
                "docker", "exec", "gp-mx-tun2", "/usr/local/bin/tun-probe",
                "recv", "239.10.0.9", "6100", "any", "0", "5000",
            ],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        time.sleep(0.8)
        jumbo_tx = docker(
            "exec", "gp-mx-tun", "/usr/local/bin/tun-probe",
            "send", "239.10.0.9", "6100", "8192", "JUMBO-8K",
            check=False,
        )
        jout, jerr = jumbo_rx.communicate(timeout=6)
        jtext = (jout or "") + (jerr or "")
        if "len=8192" not in jtext or "JUMBO-8K" not in jtext:
            fail(f"8KiB gp0 datagram did not cross the reflector: tx={jumbo_tx.stdout} rx={jtext}")
        print("PASS tun-to-tun 8KiB reassembly")

        pcap = capture_pcap(tmp)
        assert_underlay(pcap)

        before = reflector_drop_frame()
        docker(
            "run", "--rm", "--network", UNDER, "--entrypoint", "python3",
            IMAGE, "-c",
            "import socket; s=socket.socket(socket.AF_INET,socket.SOCK_DGRAM); "
            f"s.sendto(b'XXXX'*8, ('{REF_IP}', 7000))",
        )
        time.sleep(0.3)
        after = reflector_drop_frame()
        if after <= before:
            fail(f"malformed VXLAN did not increment drop_frame ({before} -> {after})")
        print("PASS malformed datagram incremented drop_frame")
        print("ALL ROLE MATRIX TESTS PASSED")
    finally:
        cleanup()
        for p in tmp.glob("*"):
            p.unlink()
        tmp.rmdir()


if __name__ == "__main__":
    main_guard(run)
