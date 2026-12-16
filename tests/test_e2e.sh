#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# End-to-end integration tests for group-plane and gpctl on Linux.
set -euo pipefail

BIN_DIR="${BIN_DIR:-$(cd "$(dirname "$0")/.." && pwd)/bin}"
GP="$BIN_DIR/group-plane"
GPCTL="$BIN_DIR/gpctl"

TMPDIR="$(mktemp -d /tmp/gp-e2e.XXXXXX)"
PIDS=()

cleanup() {
	for p in "${PIDS[@]:-}"; do
		kill "$p" 2>/dev/null || true
	done
	wait 2>/dev/null || true
	rm -rf "$TMPDIR"
}
trap cleanup EXIT

start_bg() {
	"$@" &
	PIDS+=($!)
}

stop_all() {
	for p in "${PIDS[@]:-}"; do
		kill "$p" 2>/dev/null || true
	done
	wait 2>/dev/null || true
	PIDS=()
}

echo "=== [1/4] Node-to-node fan-out, local delivery, and dynamic leave ==="
cat > "$TMPDIR/ref1.conf" <<EOF
role = reflector
cluster_id = 1001
bind_addr = 127.0.0.1
data_port = 17000
ctrl_port = 17001
hb_interval_ms = 200
hb_miss_limit = 3
log_level = info
EOF

cat > "$TMPDIR/node1.conf" <<EOF
role = node
cluster_id = 1001
gateway_id = 101
bind_addr = 127.0.0.1
data_port = 17010
ctrl_port = 17011
member_ctrl_port = 17012
reflector_active = 127.0.0.1:17000:17001
hb_interval_ms = 200
hb_miss_limit = 3
group = feed-a 15001 239.1.1.10
EOF

cat > "$TMPDIR/node2.conf" <<EOF
role = node
cluster_id = 1001
gateway_id = 102
bind_addr = 127.0.0.1
data_port = 17020
ctrl_port = 17021
member_ctrl_port = 17022
reflector_active = 127.0.0.1:17000:17001
hb_interval_ms = 200
hb_miss_limit = 3
group = feed-a 15002 239.1.1.10
EOF

# Note: logical group port MUST match across gateways (15000).
# On a single test host, node1 and node2 bind distinct IPs on lo (127.0.0.2 & 127.0.0.3).
sed -i 's/bind_addr = 127.0.0.1/bind_addr = 127.0.0.2/' "$TMPDIR/node1.conf"
sed -i 's/15001/15000/' "$TMPDIR/node1.conf"
sed -i 's/bind_addr = 127.0.0.1/bind_addr = 127.0.0.3/' "$TMPDIR/node2.conf"
sed -i 's/15002/15000/' "$TMPDIR/node2.conf"

start_bg "$GP" -c "$TMPDIR/ref1.conf" 2>"$TMPDIR/ref1.log"
start_bg "$GP" -c "$TMPDIR/node1.conf" 2>"$TMPDIR/node1.log"
start_bg "$GP" -c "$TMPDIR/node2.conf" 2>"$TMPDIR/node2.log"
sleep 0.4

# Local pod on node1 + remote pod on node2 join group 15000
"$GPCTL" pod-recv 127.0.0.2 17012 15000 16011 1 3000 >"$TMPDIR/pod1b.out" &
P_1B=$!
"$GPCTL" pod-recv 127.0.0.3 17022 15000 16021 1 3000 >"$TMPDIR/pod2a.out" &
P_2A=$!
sleep 0.4

"$GPCTL" pod-send 127.0.0.2 15000 "payload-alpha-123"
wait "$P_1B"
wait "$P_2A"

[ "$(cat "$TMPDIR/pod1b.out")" = "payload-alpha-123" ] || { echo "FAIL: pod1b mismatch"; exit 1; }
[ "$(cat "$TMPDIR/pod2a.out")" = "payload-alpha-123" ] || { echo "FAIL: pod2a mismatch"; exit 1; }

# Verify pod2a sent LEAVE on exit and node2 no longer receives after leave
sleep 0.3
kill -USR1 "${PIDS[0]}" 2>/dev/null || true
sleep 0.1
"$GPCTL" pod-send 127.0.0.2 15000 "after-leave-msg"
sleep 0.2
kill -USR1 "${PIDS[2]}" 2>/dev/null || true
sleep 0.1
grep -q "igw_rx=1 " "$TMPDIR/node2.log" || {
	echo "FAIL: node2 received data after its pod left"
	cat "$TMPDIR/node2.log"
	exit 1
}
echo "PASS [1/4]"
stop_all

echo "=== [2/4] Cloud mode (lo 239.x) + loop suppression + bidirectional ==="
cat > "$TMPDIR/ref2.conf" <<EOF
role = reflector
cluster_id = 1001
bind_addr = 127.0.0.1
data_port = 17100
ctrl_port = 17101
hb_interval_ms = 200
hb_miss_limit = 3
EOF

cat > "$TMPDIR/node_c.conf" <<EOF
role = node
cluster_id = 1001
gateway_id = 201
bind_addr = 127.0.0.2
data_port = 17110
ctrl_port = 17111
member_ctrl_port = 17112
reflector_active = 127.0.0.1:17100:17101
hb_interval_ms = 200
hb_miss_limit = 3
group = feed-a 15100 239.1.1.20
EOF

cat > "$TMPDIR/cloud_c.conf" <<EOF
role = cloud
cluster_id = 1001
gateway_id = 202
bind_addr = 127.0.0.3
data_port = 17120
ctrl_port = 17121
reflector_active = 127.0.0.1:17100:17101
hb_interval_ms = 200
hb_miss_limit = 3
group = feed-a 15100 239.1.1.20
EOF

start_bg "$GP" -c "$TMPDIR/ref2.conf" 2>"$TMPDIR/ref2.log"
start_bg "$GP" -c "$TMPDIR/node_c.conf" 2>"$TMPDIR/node_c.log"
start_bg "$GP" -c "$TMPDIR/cloud_c.conf" 2>"$TMPDIR/cloud_c.log"
sleep 0.4

# App on lo listens on 239.1.1.20:15100 for up to 2 packets in 800ms
# (should receive EXACTLY 1, proving zero self-loop!)
"$GPCTL" mcast-recv 127.0.0.1 239.1.1.20 15100 2 800 >"$TMPDIR/lo_app.out" &
P_LO=$!
sleep 0.2

"$GPCTL" pod-send 127.0.0.2 15100 "pod-to-cloud-exact"
wait "$P_LO" || true

LINE_COUNT="$(wc -l < "$TMPDIR/lo_app.out")"
[ "$LINE_COUNT" -eq 1 ] || {
	echo "FAIL: expected 1 packet on lo (no loop), got $LINE_COUNT"
	cat "$TMPDIR/lo_app.out"
	cat "$TMPDIR/cloud_c.log"
	exit 1
}
[ "$(cat "$TMPDIR/lo_app.out")" = "pod-to-cloud-exact" ] || {
	echo "FAIL: payload mismatch on lo"
	exit 1
}

# Verify cloud gateway recorded loop_drop >= 1 (dropped its own lo inject)
kill -USR1 "${PIDS[2]}" 2>/dev/null || true
sleep 0.1
grep -q "loop_drop=1 " "$TMPDIR/cloud_c.log" || {
	echo "FAIL: expected loop_drop=1 on cloud gateway"
	cat "$TMPDIR/cloud_c.log"
	exit 1
}

# Reverse direction: app sends 239.1.1.20 on lo -> pod receives unicast
"$GPCTL" pod-recv 127.0.0.2 17112 15100 16111 1 3000 >"$TMPDIR/pod_rev.out" &
P_REV=$!
sleep 0.4

"$GPCTL" mcast-send 127.0.0.1 239.1.1.20 15100 "cloud-to-pod-exact"
wait "$P_REV"
[ "$(cat "$TMPDIR/pod_rev.out")" = "cloud-to-pod-exact" ] || {
	echo "FAIL: reverse cloud->pod mismatch"
	exit 1
}
echo "PASS [2/4]"
stop_all

echo "=== [3/4] Cluster A vs Cluster B isolation (wrong cluster_id rejected) ==="
cat > "$TMPDIR/ref_a.conf" <<EOF
role = reflector
cluster_id = 1001
bind_addr = 127.0.0.1
data_port = 17200
ctrl_port = 17201
hb_interval_ms = 200
hb_miss_limit = 3
EOF

cat > "$TMPDIR/gw_a.conf" <<EOF
role = node
cluster_id = 1001
gateway_id = 301
bind_addr = 127.0.0.2
data_port = 17210
ctrl_port = 17211
member_ctrl_port = 17212
reflector_active = 127.0.0.1:17200:17201
hb_interval_ms = 200
hb_miss_limit = 3
group = feed-a 15200 239.1.1.30
EOF

# Misconfigured gateway from Cluster B (cluster_id=2002) pointing at Cluster A reflector
cat > "$TMPDIR/gw_b_rogue.conf" <<EOF
role = node
cluster_id = 2002
gateway_id = 302
bind_addr = 127.0.0.3
data_port = 17220
ctrl_port = 17221
member_ctrl_port = 17222
reflector_active = 127.0.0.1:17200:17201
hb_interval_ms = 200
hb_miss_limit = 3
group = feed-a 15200 239.1.1.30
EOF

start_bg "$GP" -c "$TMPDIR/ref_a.conf" 2>"$TMPDIR/ref_a.log"
start_bg "$GP" -c "$TMPDIR/gw_a.conf" 2>"$TMPDIR/gw_a.log"
start_bg "$GP" -c "$TMPDIR/gw_b_rogue.conf" 2>"$TMPDIR/gw_b.log"
sleep 0.4

"$GPCTL" pod-recv 127.0.0.3 17222 15200 16221 1 800 >"$TMPDIR/rogue.out" &
P_ROGUE=$!
sleep 0.2

"$GPCTL" pod-send 127.0.0.2 15200 "cluster-a-secret"
wait "$P_ROGUE" || true

[ ! -s "$TMPDIR/rogue.out" ] || {
	echo "FAIL: cluster B rogue gateway received cluster A traffic!"
	cat "$TMPDIR/rogue.out"
	exit 1
}

kill -USR1 "${PIDS[0]}" 2>/dev/null || true
sleep 0.1
grep -q "rejecting heartbeat" "$TMPDIR/ref_a.log" || {
	echo "FAIL: reflector A did not log rejected cluster B heartbeat"
	cat "$TMPDIR/ref_a.log"
	exit 1
}
echo "PASS [3/4]"
stop_all

echo "=== [4/4] Active -> Standby reflector failover (3 missed heartbeats) ==="
cat > "$TMPDIR/ref_act.conf" <<EOF
role = reflector
cluster_id = 1001
bind_addr = 127.0.0.1
data_port = 17300
ctrl_port = 17301
hb_interval_ms = 200
hb_miss_limit = 3
EOF

cat > "$TMPDIR/ref_stb.conf" <<EOF
role = reflector
cluster_id = 1001
bind_addr = 127.0.0.1
data_port = 17310
ctrl_port = 17311
hb_interval_ms = 200
hb_miss_limit = 3
EOF

cat > "$TMPDIR/fo_gw1.conf" <<EOF
role = node
cluster_id = 1001
gateway_id = 401
bind_addr = 127.0.0.2
data_port = 17320
ctrl_port = 17321
member_ctrl_port = 17322
reflector_active = 127.0.0.1:17300:17301
reflector_standby = 127.0.0.1:17310:17311
hb_interval_ms = 200
hb_miss_limit = 3
group = feed-a 15300 239.1.1.40
EOF

cat > "$TMPDIR/fo_gw2.conf" <<EOF
role = node
cluster_id = 1001
gateway_id = 402
bind_addr = 127.0.0.3
data_port = 17330
ctrl_port = 17331
member_ctrl_port = 17332
reflector_active = 127.0.0.1:17300:17301
reflector_standby = 127.0.0.1:17310:17311
hb_interval_ms = 200
hb_miss_limit = 3
group = feed-a 15300 239.1.1.40
EOF

"$GP" -c "$TMPDIR/ref_act.conf" 2>"$TMPDIR/ref_act.log" &
ACT_PID=$!
PIDS+=("$ACT_PID")
start_bg "$GP" -c "$TMPDIR/ref_stb.conf" 2>"$TMPDIR/ref_stb.log"
start_bg "$GP" -c "$TMPDIR/fo_gw1.conf" 2>"$TMPDIR/fo_gw1.log"
start_bg "$GP" -c "$TMPDIR/fo_gw2.conf" 2>"$TMPDIR/fo_gw2.log"
sleep 0.4

"$GPCTL" pod-recv 127.0.0.3 17332 15300 16331 2 4000 >"$TMPDIR/fo.out" &
P_FO=$!
sleep 0.3

# Packet 1 via Active reflector
"$GPCTL" pod-send 127.0.0.2 15300 "before-failover"
sleep 0.2

# Kill Active reflector -> gateways miss 3 x 200ms heartbeats (~600-800ms) and switch to Standby
kill "$ACT_PID"
wait "$ACT_PID" 2>/dev/null || true
sleep 1.1

# Packet 2 via Standby reflector
"$GPCTL" pod-send 127.0.0.2 15300 "after-failover"
wait "$P_FO"

EXPECT=$'before-failover\nafter-failover'
GOT="$(cat "$TMPDIR/fo.out")"
[ "$GOT" = "$EXPECT" ] || {
	echo "FAIL: failover output mismatch"
	echo "Expected: $EXPECT"
	echo "Got: $GOT"
	cat "$TMPDIR/fo_gw1.log"
	cat "$TMPDIR/fo_gw2.log"
	cat "$TMPDIR/ref_stb.log"
	exit 1
}

grep -q "failing over to reflector\[1\]" "$TMPDIR/fo_gw1.log" || {
	echo "FAIL: gw1 did not log failover"
	exit 1
}
echo "PASS [4/4]"
echo "ALL E2E TESTS PASSED"
