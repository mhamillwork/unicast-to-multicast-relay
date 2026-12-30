========================================
Design
========================================

Status
======

How the system meets ``SHALL.md`` on the networks in
``platforms.rst``. Scope and acceptance tests are in
``requirements.rst``. Every path below uses Linux or Windows sockets
and unicast UDP on cloud and tunnel underlays. No paid multicast
product.

Decision
========

Wire multicast stays on L2 segments that forward it. Everywhere else
the underlay packet is unicast UDP.

One **group plane** per cluster identity. Roles:

- **Gateway** — runs beside every multicast workload that has no
  multicast network of its own: a sidecar in each multicast pod in
  sidecar mode, and a service on every Azure Linux or Windows VM.
  Also runs in **lan** mode on a single host attached to an off-site
  multicast LAN.
- **Reflector** — one active process per group plane, plus a standby.
  Gateways send it one copy. It sends one unicast copy to each other
  gateway that has members of that group, excluding the sender.
- **IGMP snooper** (``gp-igmp``) — Cilium mode only. One per node.
  Keeps Cilium's multicast tables correct.
- **Bridge** — Cilium mode only. One active pod that connects the
  Cilium pod network to the reflector.
- **Member** — an unmodified multicast process in a pod, on a VM, or
  an appliance on a LAN.

**Cilium mode** is the preferred Kubernetes deploy and the Helm
default (``clusterMode=cilium``). Cilium VXLAN carries in-cluster
multicast, ``gp-igmp`` keeps the Cilium maps correct, and one cluster
bridge reconciles the cluster with Azure VMs and the outside LAN
through the reflector. Application pods in Cilium mode do not run a
sidecar.

**Sidecar mode** (``clusterMode=sidecar``) is the fallback for
clusters whose CNI cannot carry multicast. Each multicast pod runs a
gateway sidecar, and the CNI carries plain unicast UDP between that
sidecar and the reflector. Managed AKS Cilium stays on sidecar mode.

The two modes are not mixed on one cluster. In either mode the
reflector may run in the cluster or on an Azure VM
(``reflector.enabled=false``).

Why this shape
--------------

Cilium mode keeps the same VM and LAN gateways. In-cluster pods speak
native ``239`` and Cilium copies that traffic. ``gp-igmp`` is the
only DaemonSet. The reflector fans out to the bridge, not to
individual pods.

In sidecar mode, every cloud worker — AKS pod, Azure Linux VM, or
Azure Windows VM — runs the same gateway against its own local
multicast interface. Applications stay unmodified. There is no
Kubernetes DaemonSet, no ``hostNetwork``, no custom eBPF hooks on pod
veths, and no Cilium multicast dependency. A LAN gateway still
transmits once onto its off-site VLAN. The reflector's fan-out scales
with the number of other interested gateways (pods, VMs, and LAN
gateways).

Transit Gateway multicast is not used. It cannot reach off-site
networks, it does not cover Azure, and a normal pod interface is not
a multicast member. Running it beside this plane would be a second
design, not a fix.

Components
==========

Gateway modes
-------------

One binary. The mode is set on the worker. A worker runs one mode.

**tun** *(default for cloud VMs and sidecar-mode pods)*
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
   to 64 KiB. Each fragment is wrapped in unicast VXLAN.

**cloud** *(L4 loopback fallback)*
   Fallback mode for restricted Kubernetes pods or VMs that cannot
   mount ``/dev/net/tun`` or deploy ``wintun.dll``. The cloud NIC is
   never the multicast interface. On Linux, processes join and send
   ``239.x.x.x`` on ``lo`` (with optional ``/proc/net/{igmp,udp}``
   auto-discovery); on Windows VMs, processes use the Microsoft
   KM-TEST Loopback Adapter (``mcast_addr``) with static ``group =``
   lines. The gateway reads local multicast, reconstructs the IPv4
   UDP packet, and unicasts it to the reflector inside VXLAN.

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
   Not required when pods use a sidecar.

**bridge**
   Cilium mode only. One Cilium pod that joins groups wanted outside
   the cluster and injects traffic from the reflector into the pod
   network.

Sidecar-mode pods and Azure VMs run **tun**, or **cloud** where a
virtual interface is not permitted. The off-site host runs **lan**.
Do not run two modes on one host or pod.

Reflector
---------

A VM or a Kubernetes pod, two instances per group plane. Gateways are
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

Local delivery (cloud fallback)
-------------------------------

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

Sidecar-mode pods using the fallback run the same **cloud** flow
inside each pod's own network namespace: an ``initContainer`` (with
``NET_ADMIN``) enables multicast on pod ``lo`` and routes
``239.0.0.0/8 dev lo``, and the ``group-plane`` sidecar bridges pod
``lo`` directly to the cluster reflector via CNI unicast. No
DaemonSet and no ``hostNetwork``.

Off-site appliance
------------------

The appliance is unchanged. It sends and receives wire multicast on
its switch VLAN.

A small Linux host on that same VLAN runs **lan** mode. It is a
gateway for one cluster only. It joins the groups the appliance uses.
IGMP snooping on that switch must see the join. If the switch has no
querier, enable the querier on this host's bridge or on the switch.

Cilium-mode cluster bridge
--------------------------

Cilium mode uses one active cluster bridge on the Cilium pod network,
plus an optional standby. The bridge is a normal Cilium pod. It is
not ``hostNetwork``.

Membership rules:

- The bridge joins group ``G`` on Cilium when at least one outside
  member wants ``G``.
- The bridge advertises ``G`` to the reflector when at least one
  in-cluster pod wants ``G``.
- A group that only has pod members stays on Cilium.

The reflector learns outside membership from gateway heartbeats. It
publishes that union to the active and standby bridges as
``GP_CTRL_INTEREST``. The bridge injects traffic from the reflector
without joining the group. The standby probes the active bridge's
health port, takes over after ``hb_miss_limit`` missed probes, and
returns to idle when the active bridge answers again.

``gp-igmp`` captures IGMP and multicast UDP with ``AF_PACKET``,
creates Cilium groups before joins are useful, creates a group when a
pod sends to a group that is not yet in the map, keeps a static group
list for known send-only feeds, programs remote subscribers as other
nodes' CiliumInternalIPs, re-injects a join when Cilium missed the
first report, and removes stale rows after pod delete. It publishes
its node's membership to peer snoopers and to the bridge.

Open items tracked in ``SHALL.md``:

- IGMP joins carry no UDP port. Membership is currently published
  only once a port is observed or configured. The required behavior
  is to advertise and subscribe by group IP and accept any port.
- The interest feed excludes other bridges, so two Cilium-mode
  clusters on one reflector do not yet forward to each other.
- The bridge Service selects only the active bridge, so the standby
  receives no membership publishes.

Control and wire protocol
-------------------------

Inter-gateway traffic uses two fixed UDP ports on the reflector (default
``7000`` for data, ``7001`` for control). All fields are network byte
order (big-endian).

**Inter-gateway data frame — unicast VXLAN (RFC 7348), VNI = ``cluster_id``:**

::

   VXLAN header (8 bytes):
     flags       0x08 (I bit set)
     reserved    0
     VNI         cluster_id (1..16777215)
     reserved    0
   Inner Ethernet (14 bytes):
     dst MAC     01:00:5e:xx:xx:xx for the inner multicast group
     src MAC     02:00:00:00:00:01
     ethertype   0x0800
   Inner IPv4 UDP multicast packet (the original or reconstructed datagram)

Every gateway role uses this one data format. ``tun`` wraps the raw
IPv4 packet read from ``gp0``. ``cloud``, ``lan``, ``node``, and
``bridge`` reconstruct a 20-byte IPv4 header and 8-byte UDP header
around the captured payload, using the local ``recvfrom`` source.
A loopback source is replaced with the host address that reaches the
reflector, so a remote ``tun`` receiver does not see a martian
``127.0.0.0/8`` packet on ``gp0``.
The reflector fans the VXLAN datagram out unchanged. A ``tun``
receiver writes the inner IPv4 packet into ``gp0``. An L4 receiver
strips VXLAN and Ethernet and delivers the UDP payload locally.

``cluster_id`` is the VXLAN VNI, so it must fit in 24 bits.
Heartbeats stay ``GPC2`` on ``ctrl_port``. Wireshark on the underlay
sees UDP ``data_port`` (default 7000). Decode As VXLAN to read the
inner 239 packet. Local ``gp0``, loopback, the Cilium pod interface,
and Cilium VXLAN on UDP 8472 still show native multicast.

Default ``max_payload`` is 1350 bytes, the maximum inner IPv4 packet
size. With the 22-byte VXLAN plus Ethernet overhead, the outer UDP
datagram stays at 1400 bytes and avoids fragmentation on ExpressRoute
and VPN gateways (configurable up to 65000 bytes). In ``role = tun``,
setting ``gp0`` MTU to ``max_payload`` causes the sending kernel IP
stack to fragment oversize UDP datagrams (up to 64 KiB) into
``<= 1350``-byte IPv4 packets that travel unfragmented in VXLAN and
reassemble transparently in the receiving kernel. L4 roles drop
those fragments; jumbo reassembly is a ``tun``-to-``tun`` path.
L4 UDP payloads are limited to ``max_payload - 28``.

**Gateway-to-reflector heartbeat — ``GPC2`` (24-byte header + 6-byte group entries):**

::

   magic       (4 bytes): 0x47504332 ("GPC2")
   cluster_id  (4 bytes): configured cluster identifier
   gw_id       (4 bytes): unique nonzero gateway identifier (CSPRNG when 'auto')
   seq         (4 bytes): monotonically increasing sequence number
   data_port   (2 bytes): gateway UDP port that receives reflector data
   group_count (2 bytes): number of (ip[4], port[2]) entries in this chunk (<= 200)
   type        (1 byte):  1 = HEARTBEAT, 2 = HEARTBEAT_ACK,
                          3 = INTEREST (reflector to Cilium-mode bridge)
   chunk_idx   (1 byte):  0-based chunk index
   chunk_total (1 byte):  total chunks for this seq (1..8)
   flags       (1 byte):  bit 0 (0x01) = DATA_EP (HB_ACK carries reflector data IP:port)
                          bit 1 (0x02) = BRIDGE, bit 2 (0x04) = BRIDGE_STANDBY

Each group entry is 6 bytes (``group_ip`` + ``group_port``, with
``group_port = 0`` for L3 ``tun`` subscriptions). Large group lists
(up to 512 groups) split across multiple ``<= 1224``-byte datagrams
and are applied atomically by the reflector once all chunks for a
``(cluster_id, gw_id, seq)`` arrive. ``HEARTBEAT_ACK`` includes the
reflector's actual data IP and port (``DATA_EP``) so gateways reaching
a reflector through a Kubernetes ``ClusterIP`` Service or L4 VIP still
authenticate reflector-originated VXLAN fan-out packets.

The reflector drops a gateway's groups after three missed intervals
(3 seconds). Leave is immediate when a gateway sends a heartbeat whose
group list omits that group.

**``gp-igmp`` membership publish — ``GPIG`` (20-byte header + 8-byte entries, default port 7003):**

::

   magic       (4 bytes): 0x47504947 ("GPIG")
   node_id     (4 bytes): publishing node identifier
   cilium_ip   (4 bytes): that node's CiliumInternalIP
   seq         (4 bytes): publish sequence number
   group_count (2 bytes): number of entries (<= 160)
   flags       (2 bytes): bit 0 = gossip reply

Each entry is ``group_ip`` (4), ``group_port`` (2), and ``flags`` (2):
bit 0 marks a pod member and bit 1 marks an observed send.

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

Cilium-mode pod sends
---------------------

1. Unmodified app container sends ``239.x.x.x`` on the pod interface.
2. Cilium copies it to other joined pods, locally and over VXLAN to
   remote nodes that have members.
3. If an outside member wants the group, the bridge has joined it and
   sends one unicast copy to the reflector.
4. The reflector sends one unicast copy to every other interested
   gateway in the same group plane.

Sidecar-mode pod sends
----------------------

1. Unmodified app container sends ``239.x.x.x`` on pod ``gp0`` (or
   pod ``lo`` in the fallback).
2. The pod's **tun** (or **cloud** fallback) sidecar reads local
   multicast, wraps it in unicast VXLAN, and sends one copy to the
   active reflector.
3. The reflector sends one unicast copy to every other gateway that
   has members, and only to gateways of the same group plane
   (excluding the sending pod's gateway id).

Receiving gateways
------------------

- A **tun** gateway strips VXLAN and writes the inner IPv4 packet
  into ``gp0``.
- A **cloud** gateway strips VXLAN and delivers the UDP payload as
  ``239.x.x.x`` on its local interface.
- The off-site **lan** gateway strips VXLAN and writes the raw
  payload once as ``239.x.x.x`` on the appliance LAN.
- A **bridge** strips VXLAN and injects the payload into the
  Cilium pod network, where Cilium delivers it to joined pods.

All of these roles share one VXLAN data format, so a ``tun`` VM can
exchange ordinary-sized datagrams with a ``cloud`` gateway, a LAN
gateway, or a Cilium-mode bridge.

Off-site appliance sends
------------------------

1. Appliance transmits ``239.x.x.x`` on its LAN.
2. The **lan** gateway on that LAN receives it (it has joined) and
   unicasts it to the reflector.
3. The reflector fans out as above. Another group plane does not get
   the packet.

Azure VM sends
--------------

1. The process transmits on ``gp0``, or on ``lo`` (Linux) or KM-TEST
   loopback (Windows) in the fallback.
2. The gateway on that VM reads it and unicasts to the reflector over
   the Azure NIC.
3. Same fan-out to the other interested gateways.

Return traffic is the same path in reverse. There is no second
protocol.

Group identity
--------------

A group is an IPv4 multicast address and, for L4 roles, a UDP port.
``tun`` gateways subscribe by address alone (port 0). Static groups
are configuration:

::

   group = feed-a 5000 239.1.1.10

Two group planes may use the same address and port. The cluster id
keeps them apart.

Isolation
=========

- One reflector pair per group plane, or one ``cluster_id = any``
  reflector that isolates group planes by id. Gateways reject packets
  from any other reflector address.
- The off-site Linux host is configured for one cluster. An appliance
  that must talk to two clusters gets two hosts, or two LANs, not
  one joined LAN.
- nftables on cloud hosts drops non-link-local multicast out the
  cloud NIC (``239.0.0.0/8`` in the loopback fallback).
- One lan gateway per off-site LAN. Two gateways on one LAN both forward
  and the group loops through the reflector.
- Same group number in cluster A and cluster B is allowed. Isolation
  is the reflector and cluster id, not the number.

Kubernetes
==========

Cilium mode is the preferred Kubernetes install: a privileged
``gp-igmp`` DaemonSet in the same style as igmpshark, plus the
cluster bridge and an optional in-cluster reflector.

Sidecar mode is the fallback for clusters without Cilium multicast.
The install is the ``group-plane`` Helm chart with ``gp-inject``.
New pods in the listed namespaces receive the sidecar automatically.
Each injected multicast pod includes:

- A native ``group-plane`` sidecar in **tun** mode, with ``gp0``,
  ``/dev/net/tun``, and a ``gp0`` startup probe. Restricted clusters
  can set ``gateway.mode=cloud``, which adds the loopback setup
  init container instead.
- The sidecar uses a random ``gateway_id`` (``gateway_id = auto``)
  and speaks unicast UDP (ports ``7000``/``7001``) over the CNI to
  the reflector.

In sidecar mode the CNI carries plain pod unicast only. No Cilium
multicast setting and no custom eBPF hooks on pod veths.

Azure VMs use **tun** when the virtual NIC is available, otherwise
**cloud**. The off-site host runs mode **lan**. They meet at the
reflector, which may be in-cluster or an Azure VM in the same region.
It must be reachable by unicast from every gateway of that group
plane, including the off-site lan gateway. An in-cluster reflector
that serves outside gateways uses a LoadBalancer Service with
``externalTrafficPolicy: Local``. A single-cluster reflector must not
be reachable as a reflector by any other cluster.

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
  During that window, remote members stop. Processes on the same pod
  or Azure VM still get the local copy, and Cilium-mode pod-to-pod
  traffic continues.
- Bridge down: the standby bridge takes over after missed health
  probes. Cilium-mode pod-to-pod traffic continues.
- Gateway down: only its local members disappear. Others continue.
- Heartbeat too slow for a very short-lived pod: it can miss traffic
  for up to one interval after join. Default one second. Do not set
  this to tens of seconds if join latency matters.
- Fan-out overload: the reflector drops packets it cannot send. That
  shows up as loss, not as silent mixing across clusters. Split
  groups across reflectors before this is steady state.
- Operator gives two separate clusters the same ``cluster_id`` and
  reflector: they share one group plane. Do this only on purpose.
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
4. AKS pod sidecar via sidecar-mode Helm injection
   (``deploy/k8s/charts/group-plane/values-sidecar.yaml``).
   An unmodified pod app sends ``239`` to its injected sidecar.
   The Azure VM receives it. Cilium multicast stays off.
5. Off-site LAN. Appliance unchanged. Lan gateway joins. The pod
   receives the payload via the reflector. A capture on ExpressRoute
   or the VPN shows unicast.
6. Second AKS cluster, same ``239`` address, its own reflector. No
   cross traffic.
7. Cilium mode on BYOCNI Cilium VXLAN. Same-node and cross-node pod
   delivery, a send-only pod, two UDP ports on one group IP, and VM
   plus LAN members through the cluster bridge.

What is not in this plan
========================

- A second copy of the payload on the cloud NIC as ``239.x.x.x``.
- Transit Gateway multicast, dedicated multicast ENIs, or Multus for
  the AWS underlay.
- Cilium multicast on managed AKS. Cilium mode requires BYOCNI Cilium
  VXLAN.
- GRE, IP-in-IP, or VXLAN multicast underlay on the Azure VNet.
  Azure blocks GRE. Cloud VPCs will not flood VXLAN multicast.
  Cilium-mode VXLAN multicast stays inside the Cilium pod network.
- A full mesh of every pod.
- Shared state between cluster reflectors.
- Mixing sidecar mode and Cilium mode on the same cluster.
