#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Rootless userspace L2 virtual switch for QEMU '-netdev socket,connect=...'.

QEMU TCP socket netdev frames each Ethernet packet as:
    [4-byte big-endian uint32 length][raw Ethernet frame bytes]

This switch binds only to 127.0.0.1, requires zero privileges or host multicast
config, performs MAC learning for unicast frames, floods broadcast/unknown
frames to all other connected VMs, and counts any non-link-local IPv4 multicast
frames (224.0.1.0 - 239.255.255.255) that ever cross the virtual wire.
"""

import argparse
import selectors
import signal
import socket
import struct
import sys


MAX_FRAME = 65536


class Peer:
    def __init__(self, conn: socket.socket):
        self.conn = conn
        self.rxbuf = bytearray()
        self.txbuf = bytearray()


def is_non_link_local_ipv4_mcast(frame: bytes) -> bool:
    if len(frame) < 34:
        return False
    ethertype = struct.unpack_from("!H", frame, 12)[0]
    if ethertype != 0x0800:
        return False
    if (frame[14] >> 4) != 4:
        return False
    dst_ip = struct.unpack_from("!I", frame, 30)[0]
    # 224.0.1.0 (0xE0000100) .. 239.255.255.255 (0xEFFFFFFF)
    return 0xE0000100 <= dst_ip <= 0xEFFFFFFF


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, required=True)
    ap.add_argument("--stats-file", default="")
    args = ap.parse_args()

    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind((args.host, args.port))
    srv.listen(16)
    srv.setblocking(False)

    sel = selectors.DefaultSelector()
    sel.register(srv, selectors.EVENT_READ, data=None)

    peers: dict[socket.socket, Peer] = {}
    mac_table: dict[bytes, Peer] = {}
    frames_total = 0
    mcast_leaks = 0
    running = True

    def write_stats() -> None:
        if not args.stats_file:
            return
        try:
            with open(args.stats_file, "w", encoding="utf-8") as fh:
                fh.write(f"frames_total={frames_total} mcast_leaks={mcast_leaks}\n")
        except OSError:
            pass

    def on_sig(_signum: int, _frame: object) -> None:
        nonlocal running
        running = False

    def on_usr1(_signum: int, _frame: object) -> None:
        write_stats()

    signal.signal(signal.SIGINT, on_sig)
    signal.signal(signal.SIGTERM, on_sig)
    signal.signal(signal.SIGUSR1, on_usr1)

    def drop_peer(peer: Peer) -> None:
        try:
            sel.unregister(peer.conn)
        except Exception:
            pass
        peers.pop(peer.conn, None)
        dead_macs = [m for m, p in mac_table.items() if p is peer]
        for m in dead_macs:
            mac_table.pop(m, None)
        try:
            peer.conn.close()
        except OSError:
            pass

    def queue_send(dst_peer: Peer, payload: bytes) -> None:
        if len(dst_peer.txbuf) > 4 * 1024 * 1024:
            return
        dst_peer.txbuf.extend(payload)
        sel.modify(
            dst_peer.conn,
            selectors.EVENT_READ | selectors.EVENT_WRITE,
            data=dst_peer,
        )

    write_stats()

    while running:
        try:
            events = sel.select(timeout=0.5)
        except InterruptedError:
            continue

        for key, mask in events:
            if key.data is None:
                try:
                    conn, _ = srv.accept()
                except OSError:
                    continue
                conn.setblocking(False)
                try:
                    conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                except OSError:
                    pass
                p = Peer(conn)
                peers[conn] = p
                sel.register(conn, selectors.EVENT_READ, data=p)
                continue

            peer: Peer = key.data
            if peer.conn not in peers:
                continue

            if mask & selectors.EVENT_READ:
                try:
                    chunk = peer.conn.recv(65536)
                except BlockingIOError:
                    chunk = b""
                except OSError:
                    drop_peer(peer)
                    continue
                if not chunk:
                    drop_peer(peer)
                    continue

                peer.rxbuf.extend(chunk)
                while len(peer.rxbuf) >= 4:
                    flen = struct.unpack_from("!I", peer.rxbuf, 0)[0]
                    if flen == 0 or flen > MAX_FRAME:
                        drop_peer(peer)
                        break
                    if len(peer.rxbuf) < 4 + flen:
                        break
                    wire = bytes(peer.rxbuf[: 4 + flen])
                    del peer.rxbuf[: 4 + flen]

                    frame = wire[4:]
                    frames_total += 1
                    if is_non_link_local_ipv4_mcast(frame):
                        mcast_leaks += 1

                    if len(frame) >= 12:
                        dst_mac = frame[0:6]
                        src_mac = frame[6:12]
                        if (src_mac[0] & 1) == 0:
                            mac_table[src_mac] = peer
                        target = None
                        if (dst_mac[0] & 1) == 0:
                            target = mac_table.get(dst_mac)
                        if target is not None and target is not peer:
                            queue_send(target, wire)
                        else:
                            for other in list(peers.values()):
                                if other is not peer:
                                    queue_send(other, wire)

            if peer.conn in peers and (mask & selectors.EVENT_WRITE):
                try:
                    sent = peer.conn.send(peer.txbuf)
                except BlockingIOError:
                    sent = 0
                except OSError:
                    drop_peer(peer)
                    continue
                if sent > 0:
                    del peer.txbuf[:sent]
                if not peer.txbuf:
                    sel.modify(peer.conn, selectors.EVENT_READ, data=peer)

        write_stats()

    write_stats()
    for p in list(peers.values()):
        drop_peer(p)
    srv.close()
    sel.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
