#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# End-to-end verification for Test 2 (Proxmox VE bring-up + systemd + multicast).
#
# Usage:
#   # Auto-discover IPs from terraform outputs in deploy/terraform/proxmox:
#   bash tests/proxmox/verify-proxmox.sh
#
#   # Or specify IPs explicitly:
#   bash tests/proxmox/verify-proxmox.sh \
#       --reflector 192.168.1.210 \
#       --vm0 192.168.1.220 \
#       --vm1 192.168.1.221 \
#       --user gpadmin --prefix gp-pve --group-ip 239.1.1.10
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
TF_DIR="${TF_DIR:-$REPO_ROOT/deploy/terraform/proxmox}"

REFLECTOR_IP=""
VM0_IP=""
VM1_IP=""
SSH_USER="${SSH_USER:-gpadmin}"
SSH_KEY="${SSH_KEY:-}"
PREFIX="${PREFIX:-gp-pve}"
GROUP_IP="${GROUP_IP:-239.1.1.10}"
SKIP_REBOOT="${SKIP_REBOOT:-0}"

while [ $# -gt 0 ]; do
    case "$1" in
        --reflector) REFLECTOR_IP="$2"; shift 2 ;;
        --vm0)       VM0_IP="$2"; shift 2 ;;
        --vm1)       VM1_IP="$2"; shift 2 ;;
        --user)      SSH_USER="$2"; shift 2 ;;
        --ssh-key)   SSH_KEY="$2"; shift 2 ;;
        --prefix)    PREFIX="$2"; shift 2 ;;
        --group-ip)  GROUP_IP="$2"; shift 2 ;;
        --skip-reboot) SKIP_REBOOT=1; shift ;;
        *) echo "Unknown arg: $1" >&2; exit 2 ;;
    esac
done

if [ -z "$REFLECTOR_IP" ] || [ -z "$VM0_IP" ] || [ -z "$VM1_IP" ]; then
    if [ -d "$TF_DIR" ] && command -v terraform >/dev/null 2>&1; then
        OUT_JSON="$(terraform -chdir="$TF_DIR" output -json 2>/dev/null || true)"
        if [ -n "$OUT_JSON" ]; then
            read -r TF_REF TF_VM0 TF_VM1 < <(python3 -c '
import json, sys
d = json.loads(sys.argv[1])
refs = d.get("reflector_ips", {}).get("value") or []
vms = d.get("linux_dummy_ips", {}).get("value") or []
print(refs[0] if len(refs) > 0 else "",
      vms[0] if len(vms) > 0 else "",
      vms[1] if len(vms) > 1 else "")
' "$OUT_JSON")
            REFLECTOR_IP="${REFLECTOR_IP:-$TF_REF}"
            VM0_IP="${VM0_IP:-$TF_VM0}"
            VM1_IP="${VM1_IP:-$TF_VM1}"
        fi
    fi
fi

if [ -z "$REFLECTOR_IP" ] || [ -z "$VM0_IP" ] || [ -z "$VM1_IP" ]; then
    echo "Usage: $0 --reflector <ip> --vm0 <ip> --vm1 <ip> [--user gpadmin] [--ssh-key path]" >&2
    exit 2
fi

NODE0="${PREFIX}-linux-0"
NODE1="${PREFIX}-linux-1"

SSH_OPTS=(
    -o BatchMode=yes
    -o StrictHostKeyChecking=no
    -o UserKnownHostsFile=/dev/null
    -o ConnectTimeout=5
    -o LogLevel=ERROR
)
if [ -n "$SSH_KEY" ]; then
    SSH_OPTS+=(-i "$SSH_KEY")
fi

rsh() {
    local host="$1"; shift
    ssh "${SSH_OPTS[@]}" "${SSH_USER}@${host}" "$@"
}

fail() {
    echo "FAIL: $*" >&2
    exit 1
}

wait_ssh() {
    local host="$1"
    local max_wait="${2:-180}"
    local start
    start="$(date +%s)"
    while true; do
        if rsh "$host" "true" 2>/dev/null; then
            return 0
        fi
        if [ $(( $(date +%s) - start )) -ge "$max_wait" ]; then
            fail "Timed out waiting for SSH on $host"
        fi
        sleep 3
    done
}

echo "Targets: reflector=$REFLECTOR_IP vm0=$VM0_IP ($NODE0) vm1=$VM1_IP ($NODE1) user=$SSH_USER"

echo "=== [1/7] Wait for SSH and cloud-init completion on all 3 VMs ==="
for h in "$REFLECTOR_IP" "$VM0_IP" "$VM1_IP"; do
    echo "  Waiting for SSH on $h..."
    wait_ssh "$h" 240
    echo "  Waiting for cloud-init on $h..."
    rsh "$h" "sudo cloud-init status --wait >/dev/null || sudo cloud-init status | grep -Eq 'status: done|status: degraded'" \
        || fail "cloud-init failed on $h"
done

echo "=== [2/7] Verify systemd units are enabled and active ==="
check_unit() {
    local host="$1" unit="$2"
    rsh "$host" "systemctl is-enabled --quiet '$unit'" || fail "$host: $unit is not enabled"
    rsh "$host" "systemctl is-active --quiet '$unit'" || fail "$host: $unit is not active"
    echo "  OK $host: $unit (enabled + active)"
}

check_unit "$REFLECTOR_IP" "group-plane@reflector.service"
rsh "$REFLECTOR_IP" "/usr/local/bin/group-plane -t -c /etc/group-plane/reflector.conf" \
    || fail "reflector config check failed"

for vm in "$VM0_IP" "$VM1_IP"; do
    check_unit "$vm" "group-plane-net.service"
    check_unit "$vm" "group-plane@cloud.service"
    check_unit "$vm" "mcast-dummy-driver.service"
    rsh "$vm" "/usr/local/bin/group-plane -t -c /etc/group-plane/cloud.conf" \
        || fail "$vm: cloud config check failed"
done

echo "=== [3/7] Verify loopback 239 route and nftables unicast-only guard ==="
check_net() {
    local vm="$1"
    local rt nft_out
    rt="$(rsh "$vm" "ip route get ${GROUP_IP}")"
    echo "$rt" | grep -q " dev lo " || fail "$vm: ${GROUP_IP} not routed to lo ($rt)"
    nft_out="$(rsh "$vm" "sudo nft list table inet group_plane")"
    echo "$nft_out" | grep -q "239.0.0.0/8" || fail "$vm: nft table missing 239.0.0.0/8 drop rule"
    echo "$nft_out" | grep -q "drop" || fail "$vm: nft table missing drop verdict"
    echo "  OK $vm: ${GROUP_IP} -> lo, nftables outbound 239 drop active"
}
check_net "$VM0_IP"
check_net "$VM1_IP"

echo "=== [4/7] Verify bidirectional multicast and loop suppression ==="
sleep 6

count_rx() {
    local vm="$1" from_node="$2"
    rsh "$vm" "journalctl -u mcast-dummy-driver --no-pager | grep -c 'RX .*payload=\"dummy node=${from_node} ' || true"
}

RX_0_FROM_1="$(count_rx "$VM0_IP" "$NODE1")"
RX_0_SELF="$(count_rx "$VM0_IP" "$NODE0")"
RX_1_FROM_0="$(count_rx "$VM1_IP" "$NODE0")"
RX_1_SELF="$(count_rx "$VM1_IP" "$NODE1")"

echo "  VM0 ($NODE0) RX from $NODE1: $RX_0_FROM_1 (self-echo: $RX_0_SELF)"
echo "  VM1 ($NODE1) RX from $NODE0: $RX_1_FROM_0 (self-echo: $RX_1_SELF)"

[ "$RX_0_FROM_1" -ge 3 ] || fail "VM0 received too few packets from VM1 ($RX_0_FROM_1)"
[ "$RX_1_FROM_0" -ge 3 ] || fail "VM1 received too few packets from VM0 ($RX_1_FROM_0)"
[ "$RX_0_SELF" -eq 0 ] || fail "VM0 saw self-echo loop ($RX_0_SELF)"
[ "$RX_1_SELF" -eq 0 ] || fail "VM1 saw self-echo loop ($RX_1_SELF)"

echo "=== [5/7] Verify SIGUSR1 stats on reflector and both gateways ==="
rsh "$REFLECTOR_IP" "sudo pkill -USR1 -x group-plane"
rsh "$VM0_IP" "sudo pkill -USR1 -x group-plane"
rsh "$VM1_IP" "sudo pkill -USR1 -x group-plane"
sleep 1

REF_STAT="$(rsh "$REFLECTOR_IP" "journalctl -u group-plane@reflector --no-pager | grep 'reflector stats:' | tail -n 1")"
GW0_STAT="$(rsh "$VM0_IP" "journalctl -u group-plane@cloud --no-pager | grep 'gateway stats:' | tail -n 1")"
GW1_STAT="$(rsh "$VM1_IP" "journalctl -u group-plane@cloud --no-pager | grep 'gateway stats:' | tail -n 1")"

echo "  Reflector: $REF_STAT"
echo "  VM0 GW   : $GW0_STAT"
echo "  VM1 GW   : $GW1_STAT"

echo "$REF_STAT" | grep -q 'active_gws=2 ' || fail "reflector did not report active_gws=2"
echo "$REF_STAT" | grep -q 'drop_cluster=0 drop_frame=0 drop_oversize=0 drop_tx=0' || fail "reflector reported non-zero drops"
for line in "$GW0_STAT" "$GW1_STAT"; do
    echo "$line" | grep -q 'role=cloud ' || fail "gateway not in cloud role: $line"
    echo "$line" | grep -q 'bad_src=0 bad_cluster=0 oversize=0 tx_err=0' || fail "gateway reported errors: $line"
    for field in local_rx local_tx igw_rx igw_tx; do
        val="$(echo "$line" | sed -n "s/.*${field}=\([0-9]*\).*/\1/p")"
        [ "${val:-0}" -gt 0 ] || fail "gateway $field not > 0 in: $line"
    done
done

echo "=== [6/7] Verify systemd service restart recovery on VM0 ==="
BEFORE_RESTART="$(count_rx "$VM0_IP" "$NODE1")"
rsh "$VM0_IP" "sudo systemctl restart group-plane@cloud.service"
sleep 5
check_unit "$VM0_IP" "group-plane@cloud.service"
AFTER_RESTART="$(count_rx "$VM0_IP" "$NODE1")"
echo "  VM0 RX from VM1 across service restart: ${BEFORE_RESTART} -> ${AFTER_RESTART}"
[ "$AFTER_RESTART" -gt "$BEFORE_RESTART" ] || fail "VM0 did not resume RX after group-plane@cloud restart"

if [ "$SKIP_REBOOT" = "1" ]; then
    echo "=== [7/7] Skipping VM reboot test (SKIP_REBOOT=1) ==="
else
    echo "=== [7/7] Verify full VM reboot persistence on VM1 ==="
    OLD_BOOT_ID="$(rsh "$VM1_IP" "cat /proc/sys/kernel/random/boot_id")"
    BEFORE_REBOOT_VM0="$(count_rx "$VM0_IP" "$NODE1")"
    rsh "$VM1_IP" "sudo nohup reboot >/dev/null 2>&1 &" || true
    sleep 5

    # Wait until VM1 comes back with a new boot_id
    start="$(date +%s)"
    while true; do
        NEW_BOOT_ID="$(rsh "$VM1_IP" "cat /proc/sys/kernel/random/boot_id" 2>/dev/null || true)"
        if [ -n "$NEW_BOOT_ID" ] && [ "$NEW_BOOT_ID" != "$OLD_BOOT_ID" ]; then
            echo "  VM1 rebooted cleanly (boot_id ${OLD_BOOT_ID:0:8} -> ${NEW_BOOT_ID:0:8})"
            break
        fi
        if [ $(( $(date +%s) - start )) -ge 240 ]; then
            fail "Timed out waiting for VM1 to finish rebooting"
        fi
        sleep 4
    done

    check_unit "$VM1_IP" "group-plane-net.service"
    check_unit "$VM1_IP" "group-plane@cloud.service"
    check_unit "$VM1_IP" "mcast-dummy-driver.service"
    check_net "$VM1_IP"

    sleep 6
    AFTER_REBOOT_VM0="$(count_rx "$VM0_IP" "$NODE1")"
    AFTER_REBOOT_VM1="$(rsh "$VM1_IP" "journalctl -b -u mcast-dummy-driver --no-pager | grep -c 'RX .*payload=\"dummy node=${NODE0} ' || true")"
    echo "  Post-reboot RX: VM0 from VM1 (${BEFORE_REBOOT_VM0} -> ${AFTER_REBOOT_VM0}), VM1 current-boot RX from VM0: ${AFTER_REBOOT_VM1}"
    [ "$AFTER_REBOOT_VM0" -gt "$BEFORE_REBOOT_VM0" ] || fail "VM0 did not receive fresh packets after VM1 reboot"
    [ "$AFTER_REBOOT_VM1" -ge 2 ] || fail "VM1 did not receive packets from VM0 after reboot ($AFTER_REBOOT_VM1)"
fi

echo "PASS: Test 2 (Proxmox VE bring-up + systemd + multicast E2E) succeeded!"
