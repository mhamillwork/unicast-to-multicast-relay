#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Host network setup for Azure VM running group-plane in cloud mode.
# Keeps 239.0.0.0/8 on lo and blocks outbound 239.0.0.0/8 on the cloud NIC.
set -euo pipefail

CLOUD_NIC="${1:-eth0}"

# 1. Enable multicast on loopback and route only 239.0.0.0/8 to lo.
#    Do not route 224.0.0.0/4 (leaves IGMP/mDNS intact).
ip link set lo multicast on
ip route replace 239.0.0.0/8 dev lo

# 2. Drop outbound 239.0.0.0/8 on the cloud NIC so mistakes fail locally.
nft add table inet group_plane
nft add chain inet group_plane output '{ type filter hook output priority 0; policy accept; }'
nft flush chain inet group_plane output
nft add rule inet group_plane output oifname "$CLOUD_NIC" ip daddr 239.0.0.0/8 counter drop

echo "OK: lo multicast enabled, 239.0.0.0/8 routed to lo, outbound 239 dropped on $CLOUD_NIC"
