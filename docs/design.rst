========================================
Design
========================================

Status
======

The plan to meet ``requirements.rst`` on the networks in
``platforms.rst``. Every path below uses Linux sockets and unicast
UDP on cloud and tunnel underlays. No paid multicast product.

Decision
========

Wire multicast stays on L2 segments that forward it. Everywhere else
the underlay packet is unicast UDP.

One **group plane per cluster**. Three roles, one program:

- **Gateway** — runs in **cloud** mode beside every multicast worker
  (as a sidecar in each multicast AKS pod, and as a service on every
  Azure Linux or Windows VM). Also runs in **lan** mode on a single
  host attached to an off-site multicast LAN.
- **Reflector** — one active process per cluster, plus a standby.
  Gateways send it one copy. It sends one unicast copy to each other
  gateway that has members of that group, excluding the sender.
- **Member** — an unmodified multicast process in a pod, on a VM, or
  an appliance on a LAN.

Cilium carries plain unicast UDP between a pod's sidecar and the
cluster reflector. It is not in the multicast path.

Why this shape
--------------

Every cloud worker — AKS pod, Azure Linux VM, or Azure Windows VM —
runs the exact same **cloud** mode against its own local loopback
interface. Applications stay unmodified. There is no Kubernetes
DaemonSet, no ``hostNetwork``, no custom eBPF hooks on pod veths, and
no Cilium multicast dependency. A LAN gateway still transmits once
onto its off-site VLAN. The reflector's fan-out scales with the number
of other interested gateways (pods, VMs, and LAN gateways).

Transit Gateway multicast is not used. It cannot reach off-site
networks, it does not cover Azure, and a normal pod interface is not
a multicast member. Running it beside this plane would be a second
design, not a fix.

Components
==========

Gateway modes
-------------

One binary. The mode is set on the worker. A worker runs one mode.

**tun** *(primary for cloud VMs and Kubernetes pods)*
   Layer-3 raw-IPv4 virtual multicast interface (``gp0`` via
   ``/dev/net/tun`` on Linux or dynamically loaded ``wintun.dll`` on
   Windows). Presents a non-loopback ``IFF_MULTICAST`` interface with
   MTU equal to ``max_payload`` (default ``1350``), routes all
   non-link-local multicast (``224.0.1.0``–``239.255.255.255``) to
   ``gp0`` while keeping ``224.0.0.0/24`` on the default NIC, and runs
   a portable IGMPv2/v3 querier/snooper for zero-config discovery
   (including ``0.0.0.0`` listeners and send-only apps). Never binds
   application UDP ports, preserves true remote ``src_ip:src_port``,
   and lets the OS IP stack fragment/reassemble jumbo UDP datagrams up
   to 64 KiB cleanly inside ``GPD3`` frames.

**cloud** *(L4 loopback fallback)*
   Fallback mode for restricted Kubernetes pods or VMs that cannot
   mount ``/dev/net/tun`` or deploy ``wintun.dll``. The cloud NIC is
   never the multicast interface. On Linux, processes join and send
   ``239.x.x.x`` on ``lo`` (with optional ``/proc/net/{igmp,udp}``
   auto-discovery); on Windows VMs, processes use the Microsoft
   KM-TEST Loopback Adapter (``mcast_addr``) with static ``group =``
   lines. The gateway reads local multicast and unicasts ``GPD2``
   framed datagrams to the reflector.

**lan**
   Only the Linux (or Windows) host on an off-site appliance LAN. Data
   interface is that LAN NIC. The gateway joins ``239.x.x.x`` there and
   transmits one multicast datagram per payload from a separate TX
   socket with ``IP_MULTICAST_LOOP=0`` (and source-port filtering on
   RX as a second check) so it never re-forwards its own writes. The
   path to Azure is unicast. One lan gateway per LAN. A second one
   loops the group.

**node** *(optional)*
   Optional unicast aggregator for applications that speak unicast UDP
   and ``GPM1`` ``JOIN``/``LEAVE`` directly instead of ``239.x.x.x``.
   Not required when pods use the **cloud** sidecar.

AKS pods and Azure VMs run **cloud**. The off-site host runs **lan**.
Do not run two modes on one host or pod.

Reflector
---------

A VM or a pinned pod, two instances per cluster. Gateways are
configured with both addresses. They send data and heartbeats to the
active one. The reflector replies to every valid heartbeat with an
ACK. If three consecutive heartbeat intervals pass without an ACK,
the gateway switches to the standby and immediately sends a heartbeat
with its current group list so the standby populates in one RTT.

Azure and AWS have no L2, so VRRP is not the failover mechanism.
Failover time is three heartbeat intervals. Default interval is 1
second, so failover is about 3 seconds, plus one unicast RTT.

The reflector stores, per group: the set of gateway endpoints
(source IP learned from ``recvfrom`` plus the gateway's advertised
data port and gateway id) that asked to receive it, and the time of
the last heartbeat. No payload cache. No member-payload rewrite. A
framed datagram in is forwarded once per interested gateway,
excluding the sending gateway id.

Local delivery (cloud mode)
---------------------------

On each Azure VM that has member processes using multicast sockets:

1. ``ip link set lo multicast on``.
2. ``ip route replace 239.0.0.0/8 dev lo``. Do not route
   ``224.0.0.0/4``. That steals link-local traffic (IGMP, mDNS).
3. nftables drops outbound ``239.0.0.0/8`` on the cloud NIC. An
   application that sets ``IP_MULTICAST_IF`` to that NIC still gets
   no wire delivery. The drop makes the failure local.
4. The gateway binds an RX socket with ``SO_REUSEADDR`` on the group
   port and joins the configured groups on ``lo``. Because ``lo``
   delivers its own transmits back to every local socket joined to
   that group (even with ``IP_MULTICAST_LOOP=0``), the gateway uses a
   separate TX socket bound to ``127.0.0.1:0`` (an ephemeral port it
   holds exclusively) and sets ``IP_MULTICAST_IF`` to ``127.0.0.1``.
5. When the RX socket reads a datagram whose source is
   ``127.0.0.1:<tx_port>``, it drops it as its own inject. Every
   other local datagram is framed and unicast to the reflector.
6. Datagrams arriving from the reflector have the inter-gateway
   header stripped and are written from the TX socket to ``lo`` as
   raw UDP multicast. Local members receive them.

The unicast packet toward the reflector uses the gateway's own source
address. Do not spoof the original sender. Cloud anti-spoof and
``rp_filter`` drop spoofed sources. Members that need the original
sender read it from the payload, not from the IP header. The member
UDP payload itself is not rewritten.

On Azure Windows VMs, the same flow runs on the Microsoft KM-TEST
Loopback Adapter (``mcast_addr``, e.g. ``198.18.0.1``) with a
persistent ``239.0.0.0/8`` route and a Windows Firewall outbound block
for ``239.0.0.0/8`` on the Azure NIC.

AKS pods use the exact same **cloud** flow inside each pod's own
network namespace: an ``initContainer`` (with ``NET_ADMIN``) enables
multicast on pod ``lo`` and routes ``239.0.0.0/8 dev lo``, and the
``group-plane`` sidecar bridges pod ``lo`` directly to the cluster
reflector via Cilium unicast. No DaemonSet and no ``hostNetwork``.

Off-site appliance
------------------

The appliance is unchanged. It sends and receives wire multicast on
its switch VLAN.

A small Linux host on that same VLAN runs **lan** mode. It is a
gateway for one cluster only. It joins the groups the appliance uses.
IGMP snooping on that switch must see the join. If the switch has no
querier, enable the querier on this host's bridge or on the switch.

Control and wire protocol
-------------------------

Inter-gateway traffic uses two fixed UDP ports on the reflector (default
``7000`` for data, ``7001`` for control). All fields are network byte
order (big-endian).

**Inter-gateway L4 data frame — ``GPD2`` (20-byte header + raw UDP payload):**

::

   magic       (4 bytes): 0x47504432 ("GPD2")
   cluster_id  (4 bytes): configured cluster identifier
   sender_id   (4 bytes): unique nonzero gateway identifier
   group_ip    (4 bytes): IPv4 multicast destination (network byte order)
   group_port  (2 bytes): logical UDP port (1..65535)
   payload_len (2 bytes): length of raw UDP payload following header

**Inter-gateway L3 raw-IPv4 data frame — ``GPD3`` (20-byte header + raw IPv4 packet):**

::

   magic       (4 bytes): 0x47504433 ("GPD3")
   cluster_id  (4 bytes): configured cluster identifier
   sender_id   (4 bytes): unique nonzero gateway identifier
   dst_mcast   (4 bytes): IPv4 multicast destination (network byte order)
   flags/rsvd  (2 bytes): 0
   raw_ip_len  (2 bytes): length of raw IPv4 packet following header

The receiving gateway strips the 20-byte header before delivering the
raw UDP payload (``GPD2``) or raw IPv4 packet into ``gp0`` (``GPD3``).
Default ``max_payload`` is 1350 bytes so the total UDP packet stays
under 1400 bytes and avoids fragmentation on ExpressRoute and VPN
gateways (configurable up to 65000 bytes). In ``role = tun``, setting
``gp0`` MTU to ``max_payload`` causes the sending kernel IP stack to
fragment oversize UDP datagrams (up to 64 KiB) into ``<= 1350``-byte
IPv4 packets that travel unfragmented in ``GPD3`` and reassemble
transparently in the receiving kernel.

**Gateway-to-reflector heartbeat — ``GPC2`` (24-byte header + 6-byte group entries):**

::

   magic       (4 bytes): 0x47504332 ("GPC2")
   cluster_id  (4 bytes): configured cluster identifier
   gw_id       (4 bytes): unique nonzero gateway identifier (CSPRNG when 'auto')
   seq         (4 bytes): monotonically increasing sequence number
   data_port   (2 bytes): gateway UDP port that receives reflector data
   group_count (2 bytes): number of (ip[4], port[2]) entries in this chunk (<= 200)
   type        (1 byte):  1 = HEARTBEAT, 2 = HEARTBEAT_ACK
   chunk_idx   (1 byte):  0-based chunk index
   chunk_total (1 byte):  total chunks for this seq (1..8)
   flags       (1 byte):  bit 0 (0x01) = DATA_EP (HB_ACK carries reflector data IP:port)

Each group entry is 6 bytes (``group_ip`` + ``group_port``, with
``group_port = 0`` for L3 ``tun`` subscriptions). Large group lists
(up to 512 groups) split across multiple ``<= 1224``-byte datagrams
and are applied atomically by the reflector once all chunks for a
``(cluster_id, gw_id, seq)`` arrive. ``HEARTBEAT_ACK`` includes the
reflector's actual data IP and port (``DATA_EP``) so gateways reaching
a reflector through a Kubernetes ``ClusterIP`` Service or L4 VIP still
authenticate reflector-originated ``GPD2``/``GPD3`` fan-out packets.

The reflector drops a gateway's groups after three missed intervals
(3 seconds). Leave is immediate when a gateway sends a heartbeat whose
group list omits that group.

**Pod-to-node-gateway membership control (node mode, default port 7002):**

::

   magic       (4 bytes): 0x47504d31 ("GPM1")
   type        (1 byte):  1 = JOIN/REFRESH, 2 = LEAVE, 3 = ACK
   reserved    (1 byte):  0
   group_port  (2 bytes): logical group port (1..65535)
   member_port (2 bytes): pod UDP port that receives unicast data
   pad         (2 bytes): 0

A pod sends ``JOIN`` once per second to the node gateway's member
control port; the node gateway takes the pod IP from ``recvfrom``.
Static local members may also be listed in config. A dynamic pod times
out after three missed intervals (3 seconds) and is removed
immediately on ``LEAVE``. When a group's local member count crosses
zero in either direction, the node gateway immediately sends an updated
heartbeat to the reflector.

Cluster id is the isolation key. A gateway is configured with one id
and one reflector pair. Gateways reject data packets from any source
not matching their configured reflector pair or cluster id. There is
no cross-cluster message.

Data path
=========

Pod on cluster A sends
----------------------

1. Unmodified app container sends ``239.x.x.x`` on pod ``lo``.
2. The pod's **tun** (or **cloud** fallback) sidecar reads local
   multicast, frames it (``GPD3`` or ``GPD2``), and sends one unicast
   copy over Cilium to the active reflector.
3. The reflector sends one unicast copy to every other gateway that
   has members, and only to gateways of cluster A (excluding the
   sending pod's gateway id).
4. Receiving **cloud** gateways (other AKS pod sidecars, Azure Linux
   VMs on ``lo``, Azure Windows VMs on KM-TEST loopback) strip the
   header and write the raw payload as ``239.x.x.x`` locally.
5. The off-site **lan** gateway, if it has members, strips the header
   and writes the raw payload once as ``239.x.x.x`` on the appliance
   LAN.

Off-site appliance sends
------------------------

1. Appliance transmits ``239.x.x.x`` on its LAN.
2. The **lan** gateway on that LAN receives it (it has joined).
3. Steps 3–5 above. AKS pods and Azure VMs in cluster A receive the
   payload on their local loopback. Cluster B's reflector is a
   different process and does not get the packet.

Azure VM sends
--------------

1. The process transmits on ``lo`` (Linux) or KM-TEST loopback
   (Windows) only.
2. The **cloud** gateway on that VM reads it and unicasts to the
   reflector over the Azure NIC.
3. Same fan-out. Other AKS pods receive ``239`` on their pod ``lo``
   via their sidecar; other Azure VMs receive ``239`` on their own
   loopback; the off-site LAN receives ``239`` on its VLAN.

Return traffic is the same path in reverse. There is no second
protocol.

Group identity
--------------

A group is a UDP port in the data plane plus a ``239.x.x.x`` address
used only on **lan** interfaces and on ``lo`` in cloud mode. The map is
configuration:

::

   group: feed-a
   port: 5000
   lan_group: 239.1.1.10

Two AKS clusters may use the same logical port and ``239.1.1.10`` on
their Azure VMs' loopback or off-site LANs. They do not share a
reflector, so the address does not merge them.

Isolation
=========

- One reflector pair per cluster. Gateways reject packets from any
  other reflector address.
- The off-site Linux host is configured for one cluster. An appliance
  that must talk to two clusters gets two hosts, or two LANs, not
  one joined LAN.
- nftables on cloud hosts drops ``239.0.0.0/8`` out the cloud NIC.
- One lan gateway per off-site LAN. Two gateways on one LAN both forward
  and the group loops through the reflector.
- Same group number in cluster A and cluster B is allowed. Isolation
  is the reflector, not the number.

Kubernetes
==========

Sidecar pattern, no DaemonSet, no ``hostNetwork`` (see
``deploy/k8s/pod-sidecar.yaml``). Each multicast pod includes:

- An ``initContainer`` (``NET_ADMIN``) that runs
  ``ip link set lo multicast on`` and
  ``ip route replace 239.0.0.0/8 dev lo`` inside the pod namespace.
- A ``group-plane`` sidecar in **cloud** mode deriving its unique
  ``gateway_id`` from ``status.podIP`` and speaking unicast UDP (ports
  ``7000``/``7001``) over Cilium to the cluster reflector VM.

Cilium carries plain pod unicast only. No Cilium multicast setting and
no custom eBPF hooks on pod veths.

AKS pods and Azure VMs (Linux and Windows) all run mode **cloud**. The
off-site host runs mode **lan**. They meet at the Azure reflector.

The reflector is an Azure Linux VM in the same region as the AKS
cluster. It must be reachable by unicast from every gateway of that
cluster, including the off-site lan gateway. It must not be reachable
as a reflector by any other cluster.

Off-site LAN
============

This is the only place wire ``239`` is required. The appliance LAN is
not an Azure subnet.

- One Linux host on that LAN, mode **lan**.
- IGMP snooping on the switch must see its join. If the switch snoops
  and has no querier, turn a querier on or the switch drops the group.
- The gateway joins, so it receives an appliance that never joins.
- ``rp_filter`` on that host, if it has a second NIC for the VPN or
  ExpressRoute, is loose (2) or off (0) on the LAN NIC. Strict mode
  can drop the multicast datagram at the socket.
- The tunnel toward Azure carries unicast only.

Hardware that fits this host is in ``edge-device/hardware.rst``.

Failure modes
=============

- Reflector down: gateways fail over after three missed heartbeats.
  During that window, remote members stop. Pods on the same node, and
  processes on the same Azure VM, still get the local copy.
- Gateway down: only its local members disappear. Others continue.
- Heartbeat too slow for a very short-lived pod: it can miss traffic
  for up to one interval after join. Default one second. Do not set
  this to tens of seconds if join latency matters.
- Fan-out overload: the reflector drops packets it cannot send. That
  shows up as loss, not as silent mixing across clusters. Split
  groups across reflectors before this is steady state.
- Operator points two clusters at one reflector: isolation is broken.
  Do not do this.
- Operator points a gateway at the wrong reflector: it joins the
  wrong cluster. Config review and a cluster id check on the
  reflector (gateway presents the id it was issued) are mandatory.
  The reflector refuses a gateway whose id does not match.

Build order
===========

1. Two processes on one Azure VM. ``lo`` multicast and a
   ``239.0.0.0/8`` route to ``lo``. Sender and receiver on ``lo``.
   tcpdump on ``eth0`` shows no ``239``.
2. Second Azure VM in the same VNet. Unicast between the two cloud
   gateways. Both NICs show unicast only. The receiver still sees the
   group on ``lo``.
3. Add the reflector VM. Three gateways. One input produces one
   unicast to each other gateway, not one per process.
4. AKS pod sidecar, mode **cloud** (``deploy/k8s/pod-sidecar.yaml``).
   An unmodified pod app sends ``239`` on pod ``lo`` to its sidecar.
   The Azure VM receives it. Cilium multicast stays off.
5. Off-site LAN. Appliance unchanged. Lan gateway joins. The pod
   receives the payload via the reflector. A capture on ExpressRoute
   or the VPN shows unicast.
6. Second AKS cluster, same ``239`` address, its own reflector. No
   cross traffic.

What is not in this plan
========================

- A second copy of the payload on the cloud NIC as ``239.x.x.x``.
- Transit Gateway multicast, dedicated multicast ENIs, or Multus for
  the AWS underlay.
- Cilium ``multicast-enabled``.
- GRE, IP-in-IP, or VXLAN multicast underlay. Azure blocks GRE.
  Cloud VPCs will not flood VXLAN multicast.
- A full mesh of every pod.
- Shared state between cluster reflectors.
