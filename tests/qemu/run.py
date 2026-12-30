#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Three-VM QEMU lab: tun gateways, systemd, nft leak guard, reboot."""

from __future__ import annotations

import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "lib"))
from harness import BIN_DIR, REPO_ROOT, fail, main_guard, need_cmd, wait_until


CACHE = Path(os.environ.get("QEMU_CACHE_DIR", Path.home() / ".cache" / "group-plane-qemu"))
BASE_IMG = Path(os.environ.get("QEMU_BASE_IMG", CACHE / "jammy-server-cloudimg-amd64.img"))
IMG_URL = "https://cloud-images.ubuntu.com/jammy/current/jammy-server-cloudimg-amd64.img"
SWITCH_PORT = 19090
SSH_PORTS = {0: 22010, 1: 22011, 2: 22012}
UNDER_IPS = {0: "10.50.1.10", 1: "10.50.1.20", 2: "10.50.1.21"}


def sh(cmd, **kw):
    return subprocess.run(cmd, check=True, text=True, **kw)


def ensure_image() -> None:
    CACHE.mkdir(parents=True, exist_ok=True)
    if BASE_IMG.exists():
        return
    print(f"=== downloading {IMG_URL} ===", flush=True)
    sh(["curl", "-fL", "-o", str(BASE_IMG), IMG_URL])


def make_seed(tmp: Path, idx: int, pubkey: str) -> Path:
    seed = tmp / f"seed-{idx}"
    seed.mkdir()
    (seed / "meta-data").write_text(f"instance-id: gp-qemu-{idx}\nlocal-hostname: gp-qemu-{idx}\n")
    (seed / "user-data").write_text(
        f"""#cloud-config
users:
  - name: gpadmin
    sudo: ALL=(ALL) NOPASSWD:ALL
    shell: /bin/bash
    ssh_authorized_keys:
      - {pubkey}
ssh_pwauth: false
package_update: false
"""
    )
    (seed / "network-config").write_text(
        f"""version: 2
ethernets:
  id0:
    match:
      name: "e*"
    dhcp4: true
  id1:
    match:
      name: "en*"
    dhcp4: true
"""
    )
    iso = tmp / f"seed-{idx}.iso"
    sh(["genisoimage", "-output", str(iso), "-volid", "cidata", "-joliet", "-rock",
        str(seed / "user-data"), str(seed / "meta-data"), str(seed / "network-config")],
       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return iso


def ssh(port: int, cmd: str, check: bool = True) -> subprocess.CompletedProcess:
    return subprocess.run(
        [
            "ssh", "-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null",
            "-o", "ConnectTimeout=5", "-i", str(Path(os.environ["GP_QEMU_KEY"])),
            "-p", str(port), "gpadmin@127.0.0.1", cmd,
        ],
        text=True, capture_output=True, check=check,
    )


def scp(port: int, src: Path, dst: str) -> None:
    sh([
        "scp", "-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null",
        "-i", os.environ["GP_QEMU_KEY"], "-P", str(port), str(src), f"gpadmin@127.0.0.1:{dst}",
    ], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def run() -> None:
    for tool in ("qemu-system-x86_64", "qemu-img", "genisoimage", "ssh", "scp", "ssh-keygen", "curl"):
        need_cmd(tool)
    if not os.access("/dev/kvm", os.R_OK | os.W_OK) and os.environ.get("QEMU_ALLOW_TCG") != "1":
        fail("/dev/kvm is not accessible")
    for name in ("group-plane", "gpctl", "mcast-dummy-driver"):
        if not (BIN_DIR / name).exists():
            fail(f"missing {BIN_DIR / name}; run make all")
    probe = BIN_DIR / "tun-probe"
    if not probe.exists():
        sh(["gcc", "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
            "-o", str(probe), str(REPO_ROOT / "tests/tun_probe.c")])

    ensure_image()
    tmp = Path(tempfile.mkdtemp(prefix="gp-qemu-"))
    procs: list[subprocess.Popen] = []
    switch = None
    try:
        key = tmp / "id_ed25519"
        sh(["ssh-keygen", "-t", "ed25519", "-N", "", "-f", str(key)], stdout=subprocess.DEVNULL)
        os.environ["GP_QEMU_KEY"] = str(key)
        pubkey = (tmp / "id_ed25519.pub").read_text().strip()

        stats = tmp / "switch.stats"
        switch = subprocess.Popen(
            [sys.executable, str(REPO_ROOT / "tests/qemu/vnet_switch.py"),
             "--port", str(SWITCH_PORT), "--stats-file", str(stats)],
        )
        time.sleep(0.3)

        accel = ["-accel", "kvm", "-cpu", "host"] if os.access("/dev/kvm", os.R_OK | os.W_OK) else ["-accel", "tcg", "-cpu", "qemu64"]
        for idx in range(3):
            disk = tmp / f"vm{idx}.qcow2"
            sh(["qemu-img", "create", "-f", "qcow2", "-F", "qcow2", "-b", str(BASE_IMG), str(disk), "8G"],
               stdout=subprocess.DEVNULL)
            iso = make_seed(tmp, idx, pubkey)
            log = open(tmp / f"vm{idx}.log", "w")
            p = subprocess.Popen(
                [
                    "qemu-system-x86_64", *accel, "-m", "512", "-smp", "1",
                    "-drive", f"file={disk},if=virtio",
                    "-drive", f"file={iso},if=virtio,format=raw",
                    "-netdev", f"user,id=ssh,hostfwd=tcp:127.0.0.1:{SSH_PORTS[idx]}-:22",
                    "-device", "virtio-net-pci,netdev=ssh",
                    "-netdev", f"socket,id=vnet,connect=127.0.0.1:{SWITCH_PORT}",
                    "-device", "virtio-net-pci,netdev=vnet",
                    "-display", "none", "-serial", "none",
                ],
                stdout=log, stderr=subprocess.STDOUT,
            )
            procs.append(p)

        for idx in range(3):
            if not wait_until(180, lambda i=idx: ssh(SSH_PORTS[i], "cloud-init status --wait || true", check=False).returncode == 0, 2.0):
                fail(f"VM{idx} SSH/cloud-init did not become ready")
            print(f"VM{idx} is up")

        # Discover underlay NIC names, assign static addresses, and persist them
        # so a reboot brings the reflector path back without a DHCP server.
        for idx in range(3):
            ssh(SSH_PORTS[idx],
                "IF=$(ip -o link | awk -F': ' '$2!=\"lo\" {print $2}' | sed -n '2p'); "
                f"sudo ip addr add {UNDER_IPS[idx]}/24 dev $IF; sudo ip link set $IF up; "
                "sudo mkdir -p /etc/netplan; "
                "printf 'network:\\n  version: 2\\n  ethernets:\\n    %s:\\n      dhcp4: false\\n      addresses: [%s/24]\\n' "
                f"\"$IF\" '{UNDER_IPS[idx]}' | sudo tee /etc/netplan/60-gp-underlay.yaml >/dev/null; "
                "sudo netplan apply || true")

        setup = REPO_ROOT / "deploy/systemd/azure-vm-tun-setup.sh"
        unit = REPO_ROOT / "deploy/systemd/group-plane.service"
        for idx in range(3):
            port = SSH_PORTS[idx]
            scp(port, BIN_DIR / "group-plane", "/tmp/group-plane")
            scp(port, BIN_DIR / "gpctl", "/tmp/gpctl")
            scp(port, BIN_DIR / "mcast-dummy-driver", "/tmp/mcast-dummy-driver")
            scp(port, probe, "/tmp/tun-probe")
            scp(port, setup, "/tmp/tun-setup.sh")
            scp(port, unit, "/tmp/group-plane.service")
            ssh(port, "sudo install -m 0755 /tmp/group-plane /tmp/gpctl /tmp/mcast-dummy-driver /tmp/tun-probe /usr/local/bin/")
            ssh(port, "sudo mkdir -p /etc/group-plane /var/lib/group-plane")

        ssh(SSH_PORTS[0], "sudo tee /etc/group-plane/reflector.conf >/dev/null <<'EOF'\n"
            "role = reflector\ncluster_id = 1001\nbind_addr = 0.0.0.0\n"
            "data_port = 7000\nctrl_port = 7001\nhb_interval_ms = 200\nlog_level = info\nEOF")
        for idx in (1, 2):
            ssh(SSH_PORTS[idx],
                "IF=$(ip -o route show | awk '/10.50.1.0/ {print $3; exit}'); "
                "sudo install -m 0755 /tmp/tun-setup.sh /usr/local/sbin/gp-tun-setup.sh; "
                "printf '[Unit]\\nDescription=group-plane tun host setup\\nAfter=network-online.target\\n"
                "[Service]\\nType=oneshot\\nExecStart=/usr/local/sbin/gp-tun-setup.sh %%s\\nRemainAfterExit=yes\\n"
                "[Install]\\nWantedBy=multi-user.target\\n' \"$IF\" | "
                "sudo tee /etc/systemd/system/gp-tun-setup.service >/dev/null; "
                "sudo systemctl daemon-reload; sudo systemctl enable --now gp-tun-setup.service; "
                "sudo tee /etc/group-plane/tun.conf >/dev/null <<'EOF'\n"
                "role = tun\ncluster_id = 1001\ngateway_id = auto\n"
                "gateway_id_file = /var/lib/group-plane/gateway_id\n"
                "bind_addr = 0.0.0.0\ndata_port = 7000\nctrl_port = 7001\n"
                f"reflector_active = {UNDER_IPS[0]}:7000:7001\n"
                "tun_iface = gp0\ntun_addr = auto\nigmp_query_ms = 2000\n"
                "hb_interval_ms = 200\nlog_level = info\nEOF")
            ssh(SSH_PORTS[idx],
                "sudo cp /tmp/group-plane.service /etc/systemd/system/group-plane@.service; "
                "sudo systemctl daemon-reload; sudo systemctl enable --now group-plane@tun")
        ssh(SSH_PORTS[0],
            "sudo cp /tmp/group-plane.service /etc/systemd/system/group-plane@.service; "
            "sudo systemctl daemon-reload; sudo systemctl enable --now group-plane@reflector")

        time.sleep(2)
        for idx in (1, 2):
            st = ssh(SSH_PORTS[idx], "systemctl is-active group-plane@tun", check=False)
            if st.stdout.strip() != "active":
                fail(f"VM{idx} tun service not active: {st.stdout} {st.stderr}")
            flags = ssh(SSH_PORTS[idx], "/usr/local/bin/tun-probe check-iface gp0", check=False)
            if flags.returncode != 0:
                fail(f"VM{idx} gp0 flags: {flags.stdout} {flags.stderr}")

        ssh(SSH_PORTS[2], "/usr/local/bin/tun-probe recv 239.20.0.1 6100 any 0 8000 >/tmp/rx.out 2>&1 &")
        time.sleep(0.8)
        tx = ssh(SSH_PORTS[1], "/usr/local/bin/tun-probe send 239.20.0.1 6100 32 QEMU-TUN-OK", check=False)
        time.sleep(1.0)
        rx = ssh(SSH_PORTS[2], "cat /tmp/rx.out", check=False)
        if "head=QEMU-TUN-OK" not in (rx.stdout or ""):
            fail(f"QEMU tun payload failed: tx={tx.stdout}{tx.stderr} rx={rx.stdout}{rx.stderr}")
        if "src=10.50.1.20:" not in (rx.stdout or ""):
            fail(f"QEMU tun did not preserve remote source IP: {rx.stdout}")
        print("PASS QEMU tun payload and source IP")

        os.kill(switch.pid, signal.SIGUSR1)
        time.sleep(0.2)
        stxt = stats.read_text() if stats.exists() else ""
        if "mcast_leaks=0" not in stxt:
            fail(f"multicast leaked onto the virtual underlay: {stxt}")
        print("PASS QEMU underlay has zero multicast leaks")

        ssh(SSH_PORTS[1], "sudo systemctl reboot", check=False)
        time.sleep(3)
        if not wait_until(180, lambda: ssh(SSH_PORTS[1], "true", check=False).returncode == 0, 2.0):
            fail("VM1 SSH did not return after reboot")
        if not wait_until(180, lambda: ssh(SSH_PORTS[1], "systemctl is-active group-plane@tun", check=False).stdout.strip() == "active", 2.0):
            st = ssh(SSH_PORTS[1], "systemctl status group-plane@tun --no-pager; journalctl -u group-plane@tun -n 40 --no-pager", check=False)
            fail(f"tun service did not return after reboot:\n{st.stdout}\n{st.stderr}")
        ssh(SSH_PORTS[2], "/usr/local/bin/tun-probe recv 239.20.0.2 6101 any 0 8000 >/tmp/rx2.out 2>&1 &")
        time.sleep(0.8)
        ssh(SSH_PORTS[1], "/usr/local/bin/tun-probe send 239.20.0.2 6101 24 AFTER-REBOOT", check=False)
        time.sleep(1.0)
        rx2 = ssh(SSH_PORTS[2], "cat /tmp/rx2.out", check=False)
        if "head=AFTER-REBOOT" not in (rx2.stdout or ""):
            fail(f"traffic did not resume after reboot: {rx2.stdout}{rx2.stderr}")
        print("PASS QEMU reboot persistence")
        print("ALL QEMU TESTS PASSED")
    finally:
        for p in procs:
            p.terminate()
        if switch:
            switch.terminate()
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    main_guard(run)
