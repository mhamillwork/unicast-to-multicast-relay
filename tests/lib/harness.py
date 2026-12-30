# SPDX-License-Identifier: MIT
"""Shared helpers for the group-plane test suite."""

from __future__ import annotations

import os
import re
import shutil
import signal
import struct
import subprocess
import sys
import time
from datetime import datetime
from pathlib import Path
from typing import Callable, Iterable, Optional


REPO_ROOT = Path(__file__).resolve().parents[2]
BIN_DIR = Path(os.environ.get("BIN_DIR", REPO_ROOT / "bin"))
IMAGE = os.environ.get("IMAGE", "group-plane:suite")


class Fail(Exception):
    pass


def fail(msg: str) -> None:
    raise Fail(msg)


def need_cmd(name: str) -> None:
    if shutil.which(name) is None:
        fail(f"missing command: {name}")


def wait_until(timeout: float, pred: Callable[[], bool], interval: float = 0.1) -> bool:
    deadline = time.time() + timeout
    while time.time() < deadline:
        if pred():
            return True
        time.sleep(interval)
    return pred()


def run(cmd: Iterable[str], check: bool = True, **kwargs) -> subprocess.CompletedProcess:
    return subprocess.run(
        list(cmd),
        check=check,
        text=True,
        stdout=kwargs.pop("stdout", subprocess.PIPE),
        stderr=kwargs.pop("stderr", subprocess.PIPE),
        **kwargs,
    )


def docker(*args: str, check: bool = True) -> subprocess.CompletedProcess:
    return run(["docker", *args], check=check)


def parse_kv(line: str) -> dict[str, str]:
    out: dict[str, str] = {}
    for m in re.finditer(r"([A-Za-z0-9_]+)=([^\s]+)", line):
        out[m.group(1)] = m.group(2)
    return out


def last_stats(log_text: str, prefix: str) -> dict[str, str]:
    lines = [ln for ln in log_text.splitlines() if prefix in ln]
    if not lines:
        fail(f"no stats line containing {prefix!r}")
    return parse_kv(lines[-1])


def read_rss_kb(pid: int) -> int:
    status = Path(f"/proc/{pid}/status").read_text()
    for line in status.splitlines():
        if line.startswith("VmRSS:"):
            return int(line.split()[1])
    fail(f"VmRSS missing for pid {pid}")
    return 0


def read_cpu_ticks(pid: int) -> int:
    stat = Path(f"/proc/{pid}/stat").read_text()
    # comm may contain spaces; split after the closing paren.
    rest = stat[stat.rfind(")") + 2 :].split()
    utime = int(rest[11])
    stime = int(rest[12])
    return utime + stime


def ensure_binaries() -> None:
    needed = ["group-plane", "gpctl", "mcast-dummy-driver"]
    missing = [n for n in needed if not (BIN_DIR / n).exists()]
    if missing:
        fail(f"missing binaries in {BIN_DIR}: {', '.join(missing)}")


def _newest_mtime(paths: Iterable[Path]) -> float:
    newest = 0.0
    for path in paths:
        if path.is_file():
            newest = max(newest, path.stat().st_mtime)
            continue
        if path.is_dir():
            for child in path.rglob("*"):
                if child.is_file():
                    newest = max(newest, child.stat().st_mtime)
    return newest


def _image_created_ts(image: str) -> float:
    created = docker("image", "inspect", "-f", "{{.Created}}", image, check=False)
    text = (created.stdout or "").strip()
    if not text:
        return 0.0
    # Docker emits nanoseconds; datetime.fromisoformat accepts microseconds.
    text = re.sub(r"\.(\d{6})\d+", r".\1", text)
    if text.endswith("Z"):
        text = text[:-1] + "+00:00"
    try:
        return datetime.fromisoformat(text).timestamp()
    except ValueError:
        return 0.0


def ensure_suite_image() -> None:
    need_cmd("docker")
    inspect = docker("image", "inspect", IMAGE, check=False)
    dockerfile = REPO_ROOT / "tests" / "docker" / "Dockerfile.suite"
    newest = _newest_mtime(
        [
            REPO_ROOT / "src",
            REPO_ROOT / "include",
            REPO_ROOT / "Makefile",
            dockerfile,
            REPO_ROOT / "tests" / "tun_probe.c",
            REPO_ROOT / "tests" / "mcast_dummy_driver.c",
        ]
    )
    rebuild = inspect.returncode != 0 or os.environ.get("FORCE_BUILD") == "1"
    if inspect.returncode == 0 and os.environ.get("SKIP_BUILD") == "1":
        rebuild = False
    elif inspect.returncode == 0 and not rebuild:
        rebuild = newest > _image_created_ts(IMAGE)
        if not rebuild:
            probe = docker(
                "run",
                "--rm",
                "--entrypoint",
                "/bin/sh",
                IMAGE,
                "-c",
                "test -x /usr/local/bin/tun-probe && "
                "(test -x /usr/sbin/tcpdump || test -x /usr/bin/tcpdump) && "
                "command -v python3 >/dev/null",
                check=False,
            )
            rebuild = probe.returncode != 0
    if rebuild:
        print(f"=== building {IMAGE} ===", flush=True)
        build = subprocess.run(
            ["docker", "build", "-f", str(dockerfile), "-t", IMAGE, str(REPO_ROOT)],
            text=True,
        )
        if build.returncode != 0:
            fail("suite image build failed")


def docker_pid(name: str) -> int:
    r = docker("inspect", "-f", "{{.State.Pid}}", name)
    pid = int((r.stdout or "0").strip() or "0")
    if pid <= 0:
        fail(f"container {name} has no host pid")
    return pid


def parse_pcap_udp(path: Path) -> list[tuple[str, str, int, int, bytes]]:
    """Return (src_ip, dst_ip, sport, dport, payload) for IPv4 UDP frames."""
    data = path.read_bytes()
    if len(data) < 24:
        fail(f"pcap too small: {path}")
    magic = data[:4]
    if magic == b"\xd4\xc3\xb2\xa1":
        endian = "<"
    elif magic == b"\xa1\xb2\xc3\xd4":
        endian = ">"
    else:
        fail(f"unsupported pcap magic in {path}")
    off = 24
    out: list[tuple[str, str, int, int, bytes]] = []
    while off + 16 <= len(data):
        _ts_sec, _ts_usec, incl_len, _orig_len = struct.unpack(endian + "IIII", data[off : off + 16])
        off += 16
        frame = data[off : off + incl_len]
        off += incl_len
        if len(frame) < 34:
            continue
        if struct.unpack("!H", frame[12:14])[0] != 0x0800:
            continue
        ip = frame[14:]
        if len(ip) < 20 or (ip[0] >> 4) != 4:
            continue
        ihl = (ip[0] & 0x0F) * 4
        if ip[9] != 17 or len(ip) < ihl + 8:
            continue
        src = ".".join(str(b) for b in ip[12:16])
        dst = ".".join(str(b) for b in ip[16:20])
        udp = ip[ihl:]
        sport, dport, ulen, _csum = struct.unpack("!HHHH", udp[:8])
        payload = udp[8:ulen] if ulen >= 8 else udp[8:]
        out.append((src, dst, sport, dport, payload))
    return out


def vxlan_vni(payload: bytes) -> Optional[int]:
    if len(payload) < 8 or payload[0] != 0x08:
        return None
    return (payload[4] << 16) | (payload[5] << 8) | payload[6]


def vxlan_inner_group(payload: bytes) -> Optional[str]:
    # VXLAN 8 + Ethernet 14 + IPv4 dest at offset 16.
    if len(payload) < 8 + 14 + 20:
        return None
    ip = payload[22:]
    if (ip[0] >> 4) != 4:
        return None
    return ".".join(str(b) for b in ip[16:20])


def docker_rm(*names: str) -> None:
    docker("rm", "-f", *names, check=False)


def docker_net_rm(name: str) -> None:
    docker("network", "rm", name, check=False)
    wait_until(
        5.0,
        lambda: docker("network", "inspect", name, check=False).returncode != 0,
        0.2,
    )


class Proc:
    def __init__(self, args: list[str], log_path: Path, env: Optional[dict] = None):
        self.log_path = log_path
        self.log_f = open(log_path, "w")
        self.p = subprocess.Popen(
            args,
            stdout=self.log_f,
            stderr=subprocess.STDOUT,
            env=env,
        )

    @property
    def pid(self) -> int:
        return self.p.pid

    def alive(self) -> bool:
        return self.p.poll() is None

    def signal(self, sig: int) -> None:
        if self.alive():
            os.kill(self.pid, sig)

    def stop(self) -> None:
        if self.alive():
            self.p.send_signal(signal.SIGTERM)
            try:
                self.p.wait(timeout=2)
            except subprocess.TimeoutExpired:
                self.p.kill()
                self.p.wait(timeout=2)
        self.log_f.close()

    def log(self) -> str:
        self.log_f.flush()
        return self.log_path.read_text(errors="replace")


def main_guard(fn: Callable[[], None]) -> None:
    try:
        fn()
    except Fail as e:
        print(f"FAIL: {e}", file=sys.stderr)
        sys.exit(1)
    except subprocess.CalledProcessError as e:
        err = e.stderr or e.stdout or str(e)
        print(f"FAIL: command {e.cmd} exited {e.returncode}: {err}", file=sys.stderr)
        sys.exit(1)
