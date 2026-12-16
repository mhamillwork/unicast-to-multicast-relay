========================================
Build and Operations
========================================

Status
======

How to build the C binaries, where each role runs, and how to operate
and verify them. Architecture and wire formats are in ``design.rst``.

Build
=====

Prerequisites
-------------

- Linux host (x86_64 or arm64; tested on Ubuntu 22.04 / kernel 6.8)
- ``gcc`` (or ``clang``) with GNU11 support
- GNU ``make``
- Standard Linux headers and glibc (``epoll``, ``recvmmsg``,
  ``sendmmsg``, ``timerfd``, ``signalfd``)
- No external libraries

Compile and test
----------------

::

   make all          # produces bin/group-plane and bin/gpctl
   make test         # runs tests/test_proto, tests/test_config, tests/test_e2e.sh
   make sanitize     # runs unit + E2E tests under AddressSanitizer + UBSan
   make clean        # removes build/ and bin/

Install onto a Linux VM
-----------------------

::

   sudo make install
   # installs /usr/local/bin/group-plane and /usr/local/bin/gpctl

Build the AKS container image
-----------------------------

::

   docker build -f deploy/k8s/Dockerfile -t group-plane:1.0.0 .

Binaries
========

``bin/group-plane``
   Main daemon. Runs one role per process as set in its config file:
   ``reflector``, ``node``, ``cloud``, or ``lan``.

   Flags:

   - ``-c <path>`` — configuration file (required)
   - ``-t`` — validate configuration and exit
   - ``-v`` — print version and exit

   Signals:

   - ``SIGINT`` / ``SIGTERM`` — log final counters and exit cleanly
   - ``SIGUSR1`` — log live packet, loop-drop, rejection, and failover
     counters to stderr/journald without interrupting forwarding

``bin/gpctl``
   Operator and test CLI for pod unicast (``node`` mode) and multicast
   sockets (``cloud`` / ``lan`` modes):

   ::

      gpctl pod-send   <gw_ip> <group_port> <payload>
      gpctl pod-recv   <gw_ip> <mem_ctrl_port> <group_port> <listen_port> [count] [timeout_ms]
      gpctl mcast-send <iface_ip> <group_ip> <port> <payload>
      gpctl mcast-recv <iface_ip> <group_ip> <port> [count] [timeout_ms]

Where and how each role runs
============================

Run **one mode per host**. Never mix clusters on one reflector.

1. Reflector (Active + Standby Azure VMs)
-----------------------------------------

**Where:** Two Linux VMs in the Azure VNet (same region as the AKS
cluster), dedicated to one cluster id.

**Network rules (NSG):**

- Allow inbound UDP ``7000`` (inter-gateway data) and ``7001``
  (heartbeat control) from this cluster's AKS nodes, Azure VMs, and
  off-site LAN gateway only.
- Deny all traffic from any other cluster.

**Install and start:**

::

   sudo mkdir -p /etc/group-plane
   sudo cp configs/reflector.conf.example /etc/group-plane/reflector.conf
   # edit cluster_id if needed (must match all gateways in this cluster)
   sudo cp deploy/systemd/group-plane.service /etc/systemd/system/group-plane@.service
   sudo systemctl daemon-reload
   sudo systemctl enable --now group-plane@reflector

Repeat on the standby VM with the same ``cluster_id`` and ports. No
VRRP, no shared VIP, no state replication between active and standby.

2. Node gateway (AKS DaemonSet)
-------------------------------

**Where:** Every AKS worker node, running as a ``hostNetwork: true``
DaemonSet. Cilium multicast stays **off**.

**How pods use it:**

- A sending pod sends raw UDP payloads directly to
  ``<NODE_IP>:<group_port>`` (e.g., ``5000``).
- A receiving pod sends a 12-byte ``GPM1`` ``JOIN`` datagram every
  1 second to ``<NODE_IP>:7002`` (``member_ctrl_port``) advertising its
  UDP receive port, and sends ``LEAVE`` on exit.
- Static pod targets may also be configured via ``static_member``.

**Deploy:**

Edit ``deploy/k8s/daemonset.yaml`` with your image, ``cluster_id``,
reflector IPs, and groups, then apply:

::

   kubectl create namespace group-plane
   kubectl apply -f deploy/k8s/daemonset.yaml

Each node derives a unique 32-bit ``gateway_id`` from ``status.hostIP``.

3. Cloud gateway (Azure VM, non-Kubernetes)
-------------------------------------------

**Where:** Any Azure Linux VM running applications that bind/send
``239.x.x.x`` multicast sockets.

**Host setup (required before starting daemon):**

::

   sudo deploy/systemd/azure-vm-mcast-setup.sh eth0

That script runs:

1. ``ip link set lo multicast on``
2. ``ip route replace 239.0.0.0/8 dev lo``
3. ``nft`` rule dropping outbound ``239.0.0.0/8`` on ``eth0``

**Install and start:**

::

   sudo mkdir -p /etc/group-plane
   sudo cp configs/cloud-gw.conf.example /etc/group-plane/cloud.conf
   # set unique gateway_id, cluster_id, reflector IPs, and groups
   sudo cp deploy/systemd/group-plane.service /etc/systemd/system/group-plane@.service
   sudo systemctl daemon-reload
   sudo systemctl enable --now group-plane@cloud

**Verify:** ``sudo tcpdump -n -i eth0 net 239.0.0.0/8`` must show zero
packets while local apps exchange traffic on ``lo``.

4. LAN gateway (Off-site Linux host on appliance VLAN)
------------------------------------------------------

**Where:** Exactly **one** Linux host attached to the off-site
appliance's L2 VLAN and able to reach the Azure reflectors by unicast
over VPN Gateway or ExpressRoute. Running two ``lan`` gateways on the
same VLAN loops the group.

**Host setup (multi-homed LAN + tunnel host):**

::

   # Replace eth1 with your appliance-facing LAN NIC:
   sudo sysctl -w net.ipv4.conf.eth1.rp_filter=2
   sudo sysctl -w net.ipv4.conf.all.rp_filter=2

If the VLAN switch runs IGMP snooping without a querier, enable an
IGMP querier on the switch (or on the host bridge if bridged).

**Install and start:**

::

   sudo mkdir -p /etc/group-plane
   sudo cp configs/lan-gw.conf.example /etc/group-plane/lan.conf
   # set lan_iface, unique gateway_id, cluster_id, reflector IPs, and groups
   sudo cp deploy/systemd/group-plane.service /etc/systemd/system/group-plane@.service
   sudo systemctl daemon-reload
   sudo systemctl enable --now group-plane@lan

The appliance requires no agent and no change.

Configuration reference
=======================

All configuration files use ``key = value`` syntax (``#`` comments):

- ``role`` — ``reflector`` | ``node`` | ``cloud`` | ``lan`` (required)
- ``cluster_id`` — nonzero 32-bit integer isolation key (required)
- ``gateway_id`` — unique nonzero 32-bit integer per gateway (required
  for ``node``, ``cloud``, ``lan``)
- ``bind_addr`` — IPv4 bind address (default ``0.0.0.0``)
- ``data_port`` — UDP port for inter-gateway ``GPD1`` frames (default ``7000``)
- ``ctrl_port`` — UDP port for ``GPC1`` heartbeats (default ``7001``)
- ``member_ctrl_port`` — UDP port for ``GPM1`` pod join/leave in ``node``
  mode (default ``7002``)
- ``reflector_active`` — ``<ip>`` or ``<ip>:<data_port>:<ctrl_port>``
- ``reflector_standby`` — ``<ip>`` or ``<ip>:<data_port>:<ctrl_port>``
- ``lan_iface`` — appliance LAN interface name (required for ``lan``,
  forbidden for ``cloud``)
- ``lan_ttl`` — multicast IP TTL on ``lan_iface`` (default ``1``)
- ``max_payload`` — max raw member UDP payload in bytes (default ``1350``
  for ExpressRoute non-fragmentation; max ``65000``)
- ``hb_interval_ms`` — heartbeat interval in ms (default ``1000``)
- ``hb_miss_limit`` — missed intervals before timeout/failover (default ``3``)
- ``log_level`` — ``error`` | ``warn`` | ``info`` | ``debug``
- ``group`` — ``<name> <udp_port> <239_addr>`` (repeatable, up to 64)
- ``static_member`` — ``<group_port> <ip>:<port>`` (``node`` mode only)

Verification
============

Validate every shipped example config:

::

   ./bin/group-plane -t -c configs/reflector.conf.example
   ./bin/group-plane -t -c configs/node-gw.conf.example
   ./bin/group-plane -t -c configs/cloud-gw.conf.example
   ./bin/group-plane -t -c configs/lan-gw.conf.example

Dump live counters on any running instance:

::

   sudo kill -USR1 $(pidof group-plane)
   journalctl -u group-plane@reflector -n 20
