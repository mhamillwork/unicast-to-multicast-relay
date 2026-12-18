#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Host network setup for Linux VM running group-plane in Layer-3 TUN mode.
# Relaxes rp_filter so injected remote multicast packets pass RPF checks and
# drops outbound non-link-local multicast (224.0.1.0 - 239.255.255.255) on the
# cloud NIC while keeping link-local control traffic (224.0.0.0/24) intact.
set -euo pipefail

CLOUD_NIC="${1:-$(ip -o route show default | awk '{print $5; exit}')}"

if [ ! -c /dev/net/tun ]; then
  modprobe tun || true
fi

# Relax strict rp_filter=1 -> loose mode (2) so packets arriving on gp0 with
# remote VM/pod source IPs (whose return route is CLOUD_NIC) are not dropped.
sysctl -w net.ipv4.conf.all.rp_filter=2 >/dev/null
sysctl -w net.ipv4.conf.default.rp_filter=2 >/dev/null

if [ -n "$CLOUD_NIC" ]; then
  nft add table inet group_plane
  nft add chain inet group_plane output '{ type filter hook output priority 0; policy accept; }'
  nft flush chain inet group_plane output
  # Allow 224.0.0.0/24 link-local control, block 224.0.1.0 - 239.255.255.255 on cloud NIC
  nft add rule inet group_plane output oifname "$CLOUD_NIC" ip daddr 224.0.0.0/24 accept
  nft add rule inet group_plane output oifname "$CLOUD_NIC" ip daddr 224.0.0.0/4 counter drop
fi

echo "OK: /dev/net/tun ready, rp_filter=2, outbound non-link-local multicast dropped on ${CLOUD_NIC:-none}"
