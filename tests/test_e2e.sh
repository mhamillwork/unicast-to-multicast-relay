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
stop_all

echo "=== [5/8] Same UDP port on distinct multicast IPs (239.10.0.1:15500 vs 239.10.0.2:15500) ==="
cat > "$TMPDIR/ref5.conf" <<EOF
role = reflector
cluster_id = 1001
bind_addr = 127.0.0.1
data_port = 17500
ctrl_port = 17501
hb_interval_ms = 200
hb_miss_limit = 3
EOF

cat > "$TMPDIR/node5_a.conf" <<EOF
role = node
cluster_id = 1001
gateway_id = 501
bind_addr = 127.0.0.2
data_port = 17510
ctrl_port = 17511
member_ctrl_port = 17512
reflector_active = 127.0.0.1:17500:17501
hb_interval_ms = 200
hb_miss_limit = 3
group = feed-a 15500 239.10.0.1
EOF

cat > "$TMPDIR/node5_b.conf" <<EOF
role = node
cluster_id = 1001
gateway_id = 502
bind_addr = 127.0.0.3
data_port = 17520
ctrl_port = 17521
member_ctrl_port = 17522
reflector_active = 127.0.0.1:17500:17501
hb_interval_ms = 200
hb_miss_limit = 3
group = feed-b 15500 239.10.0.2
EOF

cat > "$TMPDIR/cloud5.conf" <<EOF
role = cloud
cluster_id = 1001
gateway_id = 503
bind_addr = 127.0.0.4
data_port = 17530
ctrl_port = 17531
reflector_active = 127.0.0.1:17500:17501
hb_interval_ms = 200
hb_miss_limit = 3
group = feed-a 15500 239.10.0.1
group = feed-b 15500 239.10.0.2
EOF

start_bg "$GP" -c "$TMPDIR/ref5.conf" 2>"$TMPDIR/ref5.log"
start_bg "$GP" -c "$TMPDIR/node5_a.conf" 2>"$TMPDIR/node5_a.log"
start_bg "$GP" -c "$TMPDIR/node5_b.conf" 2>"$TMPDIR/node5_b.log"
start_bg "$GP" -c "$TMPDIR/cloud5.conf" 2>"$TMPDIR/cloud5.log"
sleep 0.4

"$GPCTL" mcast-recv 127.0.0.1 239.10.0.1 15500 1 2000 >"$TMPDIR/g1.out" &
P_G1=$!
"$GPCTL" mcast-recv 127.0.0.1 239.10.0.2 15500 1 2000 >"$TMPDIR/g2.out" &
P_G2=$!
sleep 0.2

"$GPCTL" pod-send 127.0.0.2 15500 "only-for-group-1"
"$GPCTL" pod-send 127.0.0.3 15500 "only-for-group-2"
wait "$P_G1"
wait "$P_G2"

[ "$(cat "$TMPDIR/g1.out")" = "only-for-group-1" ] || { echo "FAIL: group 1 crosstalk"; exit 1; }
[ "$(cat "$TMPDIR/g2.out")" = "only-for-group-2" ] || { echo "FAIL: group 2 crosstalk"; exit 1; }
echo "PASS [5/8]"
stop_all

echo "=== [6/8] Multi-cluster reflector (cluster_id = any) isolation ==="
cat > "$TMPDIR/ref6.conf" <<EOF
role = reflector
cluster_id = any
bind_addr = 127.0.0.1
data_port = 17600
ctrl_port = 17601
hb_interval_ms = 200
hb_miss_limit = 3
EOF

for spec in "c1a 1001 601 127.0.0.2 17610 17611 17612" \
            "c1b 1001 602 127.0.0.3 17620 17621 17622" \
            "c2a 2002 601 127.0.0.4 17630 17631 17632" \
            "c2b 2002 602 127.0.0.5 17640 17641 17642"; do
	read -r name cid gwid bip dp cp mp <<<"$spec"
	cat > "$TMPDIR/${name}.conf" <<EOF
role = node
cluster_id = ${cid}
gateway_id = ${gwid}
bind_addr = ${bip}
data_port = ${dp}
ctrl_port = ${cp}
member_ctrl_port = ${mp}
reflector_active = 127.0.0.1:17600:17601
hb_interval_ms = 200
hb_miss_limit = 3
group = feed-a 15600 239.10.0.10
EOF
done

start_bg "$GP" -c "$TMPDIR/ref6.conf" 2>"$TMPDIR/ref6.log"
start_bg "$GP" -c "$TMPDIR/c1a.conf" 2>"$TMPDIR/c1a.log"
start_bg "$GP" -c "$TMPDIR/c1b.conf" 2>"$TMPDIR/c1b.log"
start_bg "$GP" -c "$TMPDIR/c2a.conf" 2>"$TMPDIR/c2a.log"
start_bg "$GP" -c "$TMPDIR/c2b.conf" 2>"$TMPDIR/c2b.log"
sleep 0.4

"$GPCTL" pod-recv 127.0.0.3 17622 15600 16621 2 900 >"$TMPDIR/c1b.out" &
P_C1B=$!
"$GPCTL" pod-recv 127.0.0.5 17642 15600 16641 2 900 >"$TMPDIR/c2b.out" &
P_C2B=$!
sleep 0.3

"$GPCTL" pod-send 127.0.0.2 15600 "secret-cluster-1001"
"$GPCTL" pod-send 127.0.0.4 15600 "secret-cluster-2002"
wait "$P_C1B" || true
wait "$P_C2B" || true

[ "$(cat "$TMPDIR/c1b.out")" = "secret-cluster-1001" ] || { echo "FAIL: cluster 1001 isolation broken"; cat "$TMPDIR/c1b.out"; exit 1; }
[ "$(cat "$TMPDIR/c2b.out")" = "secret-cluster-2002" ] || { echo "FAIL: cluster 2002 isolation broken"; cat "$TMPDIR/c2b.out"; exit 1; }
echo "PASS [6/8]"
stop_all

echo "=== [7/8] gateway_id = auto + DNS hostname + Linux /proc auto_discover (0 static groups) ==="
cat > "$TMPDIR/ref7.conf" <<EOF
role = reflector
cluster_id = 1001
bind_addr = 127.0.0.1
data_port = 17700
ctrl_port = 17701
hb_interval_ms = 200
hb_miss_limit = 3
EOF

cat > "$TMPDIR/node7.conf" <<EOF
role = node
cluster_id = 1001
gateway_id = 701
bind_addr = 127.0.0.2
data_port = 17710
ctrl_port = 17711
member_ctrl_port = 17712
reflector_active = localhost:17700:17701
hb_interval_ms = 200
hb_miss_limit = 3
group = dynamic-feed 15700 239.20.0.5
EOF

cat > "$TMPDIR/cloud7.conf" <<EOF
role = cloud
cluster_id = 1001
gateway_id = auto
bind_addr = 127.0.0.3
data_port = 0
ctrl_port = 17721
reflector_active = localhost:17700:17701
hb_interval_ms = 200
hb_miss_limit = 3
auto_discover = true
EOF

start_bg "$GP" -c "$TMPDIR/ref7.conf" 2>"$TMPDIR/ref7.log"
start_bg "$GP" -c "$TMPDIR/node7.conf" 2>"$TMPDIR/node7.log"
start_bg "$GP" -c "$TMPDIR/cloud7.conf" 2>"$TMPDIR/cloud7.log"
sleep 0.4

# Start a local multicast receiver on 239.20.0.5:15700 — cloud7 has NO group lines!
"$GPCTL" mcast-recv 127.0.0.1 239.20.0.5 15700 1 3000 >"$TMPDIR/auto.out" &
P_AUTO=$!
sleep 0.6

"$GPCTL" pod-send 127.0.0.2 15700 "auto-discovered-ok"
wait "$P_AUTO"

[ "$(cat "$TMPDIR/auto.out")" = "auto-discovered-ok" ] || {
	echo "FAIL: auto_discover did not relay packet"
	cat "$TMPDIR/cloud7.log"
	cat "$TMPDIR/ref7.log"
	exit 1
}

# Wait 2 heartbeat intervals after receiver exits and confirm dynamic group was pruned
sleep 0.6
grep -q "auto-discovered local multicast group 239.20.0.5:15700" "$TMPDIR/cloud7.log" || {
	echo "FAIL: cloud7 did not log auto-discovery"
	cat "$TMPDIR/cloud7.log"
	exit 1
}
grep -q "pruned inactive auto-discovered group 239.20.0.5:15700" "$TMPDIR/cloud7.log" || {
	echo "FAIL: cloud7 did not prune inactive auto-discovered group"
	cat "$TMPDIR/cloud7.log"
	exit 1
}
echo "PASS [7/8]"
stop_all

echo "=== [8/8] SIGHUP live config reload (reflector + gateway add group live) ==="
cat > "$TMPDIR/ref8.conf" <<EOF
role = reflector
cluster_id = 1001
bind_addr = 127.0.0.1
data_port = 17800
ctrl_port = 17801
hb_interval_ms = 200
hb_miss_limit = 3
log_level = info
EOF

cat > "$TMPDIR/node8.conf" <<EOF
role = node
cluster_id = 1001
gateway_id = 801
bind_addr = 127.0.0.2
data_port = 17810
ctrl_port = 17811
member_ctrl_port = 17812
reflector_active = 127.0.0.1:17800:17801
hb_interval_ms = 200
hb_miss_limit = 3
group = initial 15800 239.30.0.1
group = added 15801 239.30.0.2
EOF

cat > "$TMPDIR/cloud8.conf" <<EOF
role = cloud
cluster_id = 1001
gateway_id = 802
bind_addr = 127.0.0.3
data_port = 17820
ctrl_port = 17821
reflector_active = 127.0.0.1:17800:17801
hb_interval_ms = 200
hb_miss_limit = 3
group = initial 15800 239.30.0.1
EOF

start_bg "$GP" -c "$TMPDIR/ref8.conf" 2>"$TMPDIR/ref8.log"
REF8_PID="${PIDS[0]}"
start_bg "$GP" -c "$TMPDIR/node8.conf" 2>"$TMPDIR/node8.log"
start_bg "$GP" -c "$TMPDIR/cloud8.conf" 2>"$TMPDIR/cloud8.log"
CLOUD8_PID="${PIDS[2]}"
sleep 0.4

# Live-edit both configs and send SIGHUP (no restart!)
sed -i 's/log_level = info/log_level = debug/' "$TMPDIR/ref8.conf"
echo "group = added 15801 239.30.0.2" >> "$TMPDIR/cloud8.conf"
kill -HUP "$REF8_PID"
kill -HUP "$CLOUD8_PID"
sleep 0.4

"$GPCTL" mcast-recv 127.0.0.1 239.30.0.2 15801 1 2000 >"$TMPDIR/hup.out" &
P_HUP=$!
sleep 0.2

"$GPCTL" pod-send 127.0.0.2 15801 "live-reloaded-group-works"
wait "$P_HUP"

[ "$(cat "$TMPDIR/hup.out")" = "live-reloaded-group-works" ] || {
	echo "FAIL: SIGHUP newly added group did not receive packet"
	cat "$TMPDIR/cloud8.log"
	cat "$TMPDIR/ref8.log"
	exit 1
}
grep -q "SIGHUP reloaded reflector config:.*log_level=debug" "$TMPDIR/ref8.log" || {
	echo "FAIL: reflector did not log SIGHUP reload"
	cat "$TMPDIR/ref8.log"
	exit 1
}
grep -q "SIGHUP reloaded gateway config:.*groups=2 " "$TMPDIR/cloud8.log" || {
	echo "FAIL: gateway did not log SIGHUP reload"
	cat "$TMPDIR/cloud8.log"
	exit 1
}
echo "PASS [8/9]"
stop_all

echo "=== [9/9] advertise_active_only = true (no flood to idle VM/pod) ==="
cat > "$TMPDIR/ref9.conf" <<EOF
role = reflector
cluster_id = 1001
bind_addr = 127.0.0.1
data_port = 17900
ctrl_port = 17901
hb_interval_ms = 200
hb_miss_limit = 3
EOF

cat > "$TMPDIR/node9.conf" <<EOF
role = node
cluster_id = 1001
gateway_id = 901
bind_addr = 127.0.0.2
data_port = 17910
ctrl_port = 17911
member_ctrl_port = 17912
reflector_active = 127.0.0.1:17900:17901
hb_interval_ms = 200
hb_miss_limit = 3
group = shared-feed 15900 239.40.0.1
EOF

cat > "$TMPDIR/cloud9.conf" <<EOF
role = cloud
cluster_id = 1001
gateway_id = 902
bind_addr = 127.0.0.3
data_port = 17920
ctrl_port = 17921
reflector_active = 127.0.0.1:17900:17901
hb_interval_ms = 200
hb_miss_limit = 3
advertise_active_only = true
group = shared-feed 15900 239.40.0.1
EOF

start_bg "$GP" -c "$TMPDIR/ref9.conf" 2>"$TMPDIR/ref9.log"
start_bg "$GP" -c "$TMPDIR/node9.conf" 2>"$TMPDIR/node9.log"
start_bg "$GP" -c "$TMPDIR/cloud9.conf" 2>"$TMPDIR/cloud9.log"
CLOUD9_PID="${PIDS[2]}"
sleep 0.5

# No local listener on cloud9 yet -> reflector must NOT send fan-out to cloud9
"$GPCTL" pod-send 127.0.0.2 15900 "should-not-flood-idle-gw"
sleep 0.3
kill -USR1 "$CLOUD9_PID" 2>/dev/null || true
sleep 0.1
grep -q "igw_rx=0 " "$TMPDIR/cloud9.log" || {
	echo "FAIL: idle cloud9 gateway received flooded traffic!"
	cat "$TMPDIR/cloud9.log"
	exit 1
}

# Now start a local listener on cloud9 -> next heartbeat activates subscription
"$GPCTL" mcast-recv 127.0.0.1 239.40.0.1 15900 1 3000 >"$TMPDIR/active9.out" &
P_ACT9=$!
sleep 0.5

"$GPCTL" pod-send 127.0.0.2 15900 "now-active-listener"
wait "$P_ACT9"
[ "$(cat "$TMPDIR/active9.out")" = "now-active-listener" ] || {
	echo "FAIL: cloud9 did not receive after listener started"
	cat "$TMPDIR/cloud9.log"
	exit 1
}
echo "PASS [9/9]"
echo "ALL E2E TESTS PASSED"
