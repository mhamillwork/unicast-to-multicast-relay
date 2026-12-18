#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Multi-namespace Layer-3 TUN E2E verification suite.
# Spins up 3 isolated Linux network namespaces (1 reflector + 2 TUN peers)
# using Docker with --cap-add=NET_ADMIN --device /dev/net/tun (no --privileged)
# and proves every former L4 failure mode passes in L3 role = tun mode:
#   - FM-11: gp0 has IFF_MULTICAST, MTU=1350, and !IFF_LOOPBACK
#   - FM-01: 0.0.0.0:<port> wildcard listener + IP_ADD_MEMBERSHIP (zero static groups)
#   - FM-02: send-only app transmits without joining IGMP
#   - FM-12: app omitting SO_REUSEADDR starts cleanly with zero EADDRINUSE
#   - FM-13: receiver sees REAL remote peer IP:port and sends a unicast reply back
#   - FM-05: two multicast IPs sharing one UDP port (239.10.0.1:5500 & 239.10.0.2:5500)
#   - FM-10: non-239 multicast range (228.6.7.8:6000)
#   - FM-14: jumbo 8192B UDP datagram fragmented over gp0 (MTU 1350) & reassembled intact
#   - SIGHUP live reload without recreating gp0
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

NET_NAME="gp-tun-e2e-net"
IMAGE="group-plane:tun-e2e"
REF_C="gp-tun-ref"
PEER_A="gp-tun-peer-a"
PEER_B="gp-tun-peer-b"
REF_IP="172.29.77.10"
PEER_A_IP="172.29.77.11"
PEER_B_IP="172.29.77.12"
TMPDIR="$(mktemp -d)"

cleanup() {
    docker rm -f "$PEER_A" "$PEER_B" "$REF_C" >/dev/null 2>&1 || true
    docker network rm "$NET_NAME" >/dev/null 2>&1 || true
    rm -rf "$TMPDIR"
}
trap cleanup EXIT

fail() {
    echo "FAIL: $*" >&2
    for c in "$REF_C" "$PEER_A" "$PEER_B"; do
        echo "=== docker logs $c ===" >&2
        docker logs "$c" 2>&1 | tail -n 30 >&2 || true
    done
    exit 1
}

echo "=== [0/7] Building test image with group-plane + tun-probe ==="
cat >"$TMPDIR/Dockerfile.tun-e2e" <<'EOF'
FROM registry.access.redhat.com/ubi9/ubi-minimal AS build
RUN microdnf install -y gcc make glibc-devel && microdnf clean all
WORKDIR /src
COPY Makefile ./
COPY include ./include
COPY src ./src
COPY tests/mcast_dummy_driver.c ./tests/mcast_dummy_driver.c
COPY tests/tun_probe.c ./tests/tun_probe.c
RUN make all && gcc -std=gnu11 -O2 -Wall -Wextra -Werror -o /src/bin/tun-probe tests/tun_probe.c

FROM registry.access.redhat.com/ubi9/ubi-minimal
RUN microdnf install -y iproute procps-ng && microdnf clean all
COPY --from=build /src/bin/group-plane /usr/local/bin/group-plane
COPY --from=build /src/bin/gpctl /usr/local/bin/gpctl
COPY --from=build /src/bin/mcast-dummy-driver /usr/local/bin/mcast-dummy-driver
COPY --from=build /src/bin/tun-probe /usr/local/bin/tun-probe
EOF

docker build -f "$TMPDIR/Dockerfile.tun-e2e" -t "$IMAGE" "$REPO_ROOT" >/dev/null

docker rm -f "$PEER_A" "$PEER_B" "$REF_C" >/dev/null 2>&1 || true
docker network rm "$NET_NAME" >/dev/null 2>&1 || true
docker network create --subnet=172.29.77.0/24 "$NET_NAME" >/dev/null

cat >"$TMPDIR/reflector.conf" <<EOF
role = reflector
cluster_id = any
bind_addr = 0.0.0.0
data_port = 7000
ctrl_port = 7001
max_payload = 1350
hb_interval_ms = 500
hb_miss_limit = 3
log_level = debug
EOF

cat >"$TMPDIR/tun.conf" <<EOF
role = tun
cluster_id = 1001
gateway_id = auto
bind_addr = 0.0.0.0
data_port = 7000
ctrl_port = 7001
reflector_active = ${REF_IP}:7000:7001
tun_iface = gp0
tun_addr = auto
igmp_query_ms = 3000
max_payload = 1350
hb_interval_ms = 500
hb_miss_limit = 3
log_level = debug
EOF

docker run -d --name "$REF_C" --network "$NET_NAME" --ip "$REF_IP" \
    -v "$TMPDIR/reflector.conf:/etc/group-plane/reflector.conf:ro" \
    "$IMAGE" /usr/local/bin/group-plane -c /etc/group-plane/reflector.conf >/dev/null

for pair in "${PEER_A}:${PEER_A_IP}" "${PEER_B}:${PEER_B_IP}"; do
    cname="${pair%%:*}"
    cip="${pair##*:}"
    cp "$TMPDIR/tun.conf" "$TMPDIR/${cname}.conf"
    docker run -d --name "$cname" --network "$NET_NAME" --ip "$cip" \
        --cap-add=NET_ADMIN --device /dev/net/tun \
        -v "$TMPDIR/${cname}.conf:/etc/group-plane/tun.conf" \
        "$IMAGE" /usr/local/bin/group-plane -c /etc/group-plane/tun.conf >/dev/null
done

sleep 1.2

echo "=== [1/7] Verify gp0 interface flags (FM-11: MTU=1350, IFF_MULTICAST, !IFF_LOOPBACK) ==="
OUT_A="$(docker exec "$PEER_A" /usr/local/bin/tun-probe check-iface gp0)"
OUT_B="$(docker exec "$PEER_B" /usr/local/bin/tun-probe check-iface gp0)"
echo "  Peer A: $OUT_A"
echo "  Peer B: $OUT_B"
echo "$OUT_A" | grep -q "mtu=1350 up=1 loopback=0 multicast=1" || fail "bad gp0 flags on Peer A: $OUT_A"
echo "$OUT_B" | grep -q "mtu=1350 up=1 loopback=0 multicast=1" || fail "bad gp0 flags on Peer B: $OUT_B"
echo "PASS [1/7]"

echo "=== [2/7] 0.0.0.0 bind (FM-01) + send-only (FM-02) + no SO_REUSEADDR (FM-12) + real src_ip & unicast reply (FM-13) ==="
docker exec "$PEER_B" /usr/local/bin/tun-probe recv 239.10.0.1 5000 any 0 5000 "UNICAST-ACK-FROM-B" >"$TMPDIR/rx2.log" 2>&1 &
PID_RX2=$!
sleep 0.6
TX2="$(docker exec "$PEER_A" /usr/local/bin/tun-probe send 239.10.0.1 5000 64 "HELLO-L3-MCAST" 4000)"
wait "$PID_RX2" || fail "Peer B recv failed: $(cat "$TMPDIR/rx2.log")"
RX2="$(cat "$TMPDIR/rx2.log")"
echo "  Peer A: $TX2"
echo "  Peer B: $RX2"
echo "$RX2" | grep -q "RX src=${PEER_A_IP}:" || fail "Peer B did not see real remote Peer A IP (${PEER_A_IP}): $RX2"
echo "$RX2" | grep -q "head=HELLO-L3-MCAST" || fail "payload mismatch: $RX2"
echo "$TX2" | grep -q "REPLY_RX src=${PEER_B_IP}:5000 payload=UNICAST-ACK-FROM-B" || fail "unicast reply back to sender failed: $TX2"
echo "PASS [2/7]"

echo "=== [3/7] Same UDP port 5500 across two distinct multicast IPs (FM-05) ==="
docker exec "$PEER_B" /usr/local/bin/tun-probe recv 239.10.0.1 5500 mcast 1 5000 >"$TMPDIR/rx3a.log" 2>&1 &
PID_RX3A=$!
docker exec "$PEER_B" /usr/local/bin/tun-probe recv 239.10.0.2 5500 mcast 1 5000 >"$TMPDIR/rx3b.log" 2>&1 &
PID_RX3B=$!
sleep 0.6
docker exec "$PEER_A" /usr/local/bin/tun-probe send 239.10.0.1 5500 32 "GROUP-ONE-ONLY" >/dev/null
docker exec "$PEER_A" /usr/local/bin/tun-probe send 239.10.0.2 5500 32 "GROUP-TWO-ONLY" >/dev/null
wait "$PID_RX3A" || fail "rx3a failed: $(cat "$TMPDIR/rx3a.log")"
wait "$PID_RX3B" || fail "rx3b failed: $(cat "$TMPDIR/rx3b.log")"
grep -q "head=GROUP-ONE-ONLY" "$TMPDIR/rx3a.log" || fail "crosstalk/miss on 239.10.0.1: $(cat "$TMPDIR/rx3a.log")"
grep -q "head=GROUP-TWO-ONLY" "$TMPDIR/rx3b.log" || fail "crosstalk/miss on 239.10.0.2: $(cat "$TMPDIR/rx3b.log")"
echo "PASS [3/7]"

echo "=== [4/7] Non-239 multicast range 228.6.7.8:6000 (FM-10) ==="
docker exec "$PEER_B" /usr/local/bin/tun-probe recv 228.6.7.8 6000 any 0 5000 >"$TMPDIR/rx4.log" 2>&1 &
PID_RX4=$!
sleep 0.6
docker exec "$PEER_A" /usr/local/bin/tun-probe send 228.6.7.8 6000 48 "NON-239-WORKS" >/dev/null
wait "$PID_RX4" || fail "rx4 failed: $(cat "$TMPDIR/rx4.log")"
grep -q "RX src=${PEER_A_IP}:.*head=NON-239-WORKS" "$TMPDIR/rx4.log" || fail "non-239 failed: $(cat "$TMPDIR/rx4.log")"
echo "PASS [4/7]"

echo "=== [5/7] Jumbo 8192-byte UDP datagram fragmented over gp0 MTU 1350 (FM-14) ==="
docker exec "$PEER_B" /usr/local/bin/tun-probe recv 239.10.0.9 6100 any 0 5000 >"$TMPDIR/rx5.log" 2>&1 &
PID_RX5=$!
sleep 0.6
TX5="$(docker exec "$PEER_A" /usr/local/bin/tun-probe send 239.10.0.9 6100 8192 "JUMBO-8K-TEST")"
wait "$PID_RX5" || fail "jumbo rx failed: $(cat "$TMPDIR/rx5.log")"
TX5_HASH="$(echo "$TX5" | sed -n 's/.*hash=\([0-9a-f]*\).*/\1/p')"
RX5="$(cat "$TMPDIR/rx5.log")"
echo "  TX: $TX5"
echo "  RX: $RX5"
echo "$RX5" | grep -q "len=8192 hash=${TX5_HASH}" || fail "jumbo hash/len mismatch (expected len=8192 hash=${TX5_HASH}): $RX5"
echo "PASS [5/7]"

echo "=== [6/7] Verify SIGUSR1 stats and SIGHUP live reload without recreating gp0 ==="
sed -i 's/log_level = debug/log_level = info/' "$TMPDIR/${PEER_A}.conf"
docker kill -s HUP "$PEER_A" >/dev/null
sleep 0.4
docker kill -s USR1 "$PEER_A" "$PEER_B" "$REF_C" >/dev/null
sleep 0.3
docker logs "$PEER_A" 2>&1 | grep -q "SIGHUP reloaded tun config" || fail "SIGHUP reload not logged on Peer A"
docker logs "$PEER_A" 2>&1 | grep -q "tun stats: iface=gp0" || fail "SIGUSR1 stats missing on Peer A"
echo "PASS [6/7]"

echo "=== [7/7] Post-SIGHUP bidirectional traffic still works ==="
docker exec "$PEER_A" /usr/local/bin/tun-probe recv 239.10.0.15 6200 any 0 5000 >"$TMPDIR/rx7.log" 2>&1 &
PID_RX7=$!
sleep 0.6
docker exec "$PEER_B" /usr/local/bin/tun-probe send 239.10.0.15 6200 40 "POST-RELOAD-OK" >/dev/null
wait "$PID_RX7" || fail "post-reload rx failed: $(cat "$TMPDIR/rx7.log")"
grep -q "RX src=${PEER_B_IP}:.*head=POST-RELOAD-OK" "$TMPDIR/rx7.log" || fail "post-reload mismatch: $(cat "$TMPDIR/rx7.log")"
echo "PASS [7/7]"

echo "ALL L3 TUN E2E TESTS PASSED"
