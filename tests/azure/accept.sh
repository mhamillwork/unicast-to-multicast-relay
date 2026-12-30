#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Azure acceptance from docs/requirements.rst. Requires a live lab.
set -euo pipefail

fail() { echo "FAIL: $*" >&2; exit 1; }

: "${AZURE_VM0:?set AZURE_VM0 to the first Linux VM SSH target}"
: "${AZURE_VM1:?set AZURE_VM1 to the second Linux VM SSH target}"
SSH_USER="${SSH_USER:-gpadmin}"

rsh() { ssh -o StrictHostKeyChecking=no "${SSH_USER}@$1" "$2"; }

echo "=== Azure acceptance: gp0 VMs, unicast-only NICs ==="
rsh "$AZURE_VM0" "journalctl -u mcast-dummy-driver -n 40 --no-pager" | grep -q 'RX .*payload="dummy node=' \
	|| fail "$AZURE_VM0 did not receive a peer payload"
rsh "$AZURE_VM1" "journalctl -u mcast-dummy-driver -n 40 --no-pager" | grep -q 'RX .*payload="dummy node=' \
	|| fail "$AZURE_VM1 did not receive a peer payload"

for vm in "$AZURE_VM0" "$AZURE_VM1"; do
	leak="$(rsh "$vm" "sudo timeout 3 tcpdump -n -i eth0 net 239.0.0.0/8 -c 1 || true")"
	if echo "$leak" | grep -q "239\\."; then
		fail "$vm leaked multicast on eth0: $leak"
	fi
	echo "PASS $vm NIC capture showed no 239 traffic"
done

echo "ALL AZURE ACCEPTANCE CHECKS PASSED"
