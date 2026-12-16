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

- **Gateway** — on every node and on every cloud VM that joins groups.
  Also on a Linux host that sits on an off-site multicast LAN.
- **Reflector** — one active process per cluster, plus a standby.
  Gateways send it one copy. It sends one unicast copy to each other
  gateway that has members of that group, excluding the sender.
- **Member** — a pod, a process on a VM, or an appliance on a LAN.

Cilium carries unicast from a pod to the gateway on its node. It is
not in the multicast path.

Why this shape
--------------

A full mesh of every pod does not scale and is unnecessary. Most
copies are local: a node only duplicates for pods on that node, a LAN
gateway only transmits once onto that LAN. The reflector's fan-out
scales with the number of other gateways that joined, not the number
of pods.

Transit Gateway multicast is not used. It cannot reach off-site
networks, it does not cover Azure, and a normal pod interface is not
a multicast member. Running it beside this plane would be a second
design, not a fix.

Components
==========

Gateway modes
-------------

One binary. The mode is set on the host. A host runs one mode.

**node**
   The AKS case. DaemonSet on every node. Pods send and receive
   unicast UDP. Cilium routes that. The gateway on the node speaks
   unicast to the reflector for anything that must leave the node.
   The node NIC is not a multicast interface.

**cloud**
   An Azure VM that is not a Kubernetes node. The Azure NIC is never
   the multicast interface. Processes join and send on ``lo``. The
   gateway reads ``lo`` and unicasts toward the reflector on the NIC.
   A dummy interface is not a substitute. Its driver clears
   ``IFF_MULTICAST`` and discards transmits, so local sockets never
   see the packet.

**lan**
   Only the Linux host on an off-site appliance LAN. Data interface
   is that LAN NIC. The gateway joins ``239.x.x.x`` there and
   transmits one multicast datagram per payload from a separate TX
   socket with ``IP_MULTICAST_LOOP=0`` (and source-port filtering on
   RX as a second check) so it never re-forwards its own writes. The
   path to Azure is unicast. One lan gateway per LAN. A second one
   loops the group.

An AKS node runs **node**. An Azure VM runs **cloud**. Do not run
both modes on one host. Pods do not use ``lo`` when they can send
unicast to the node gateway. Prefer that.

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

AKS pods run against the **node** gateway using unicast UDP; they do
not share the host's ``lo``. If a legacy binary inside a pod must
call ``sendto(239)``, a sidecar inside that pod's own network
namespace sets up ``239.0.0.0/8 dev lo`` in the pod namespace and
bridges that pod's ``lo`` to the node gateway via unicast. The
sidecar is not a second fan-out.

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

**Inter-gateway data frame (16-byte header + raw member payload):**

::

   magic       (4 bytes): 0x47504431 ("GPD1")
   cluster_id  (4 bytes): configured cluster identifier
   sender_id   (4 bytes): unique nonzero gateway identifier
   group_port  (2 bytes): logical group port (1..65535)
   payload_len (2 bytes): length of raw member payload following header

The receiving gateway strips the 16-byte header before delivering the
raw payload to members. Default max payload is 1350 bytes so the total
UDP packet stays under 1400 bytes and avoids fragmentation on
ExpressRoute and VPN gateways (configurable up to 65000 bytes).

**Gateway-to-reflector heartbeat (24-byte header + group list):**

::

   magic       (4 bytes): 0x47504331 ("GPC1")
   cluster_id  (4 bytes): configured cluster identifier
   gw_id       (4 bytes): unique nonzero gateway identifier
   seq         (4 bytes): monotonically increasing sequence number
   data_port   (2 bytes): gateway UDP port that receives reflector data
   group_count (2 bytes): number of 16-bit group_port entries following
   type        (1 byte):  1 = HEARTBEAT, 2 = HEARTBEAT_ACK
   reserved    (3 bytes): 0

Each gateway sends a ``HEARTBEAT`` every second to the active
reflector. The reflector verifies ``cluster_id``, records the gateway's
source IP from ``recvfrom`` paired with ``data_port`` (solving
multi-homed ``lan`` gateways cleanly), updates group memberships, and
replies with ``HEARTBEAT_ACK`` echoing ``seq``.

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

1. Pod sends one unicast UDP datagram to the node gateway
   (``hostPort`` on the node, or the pod's unicast to the node IP).
   Payload is the application payload. Destination port selects the
   group.
2. The node gateway delivers one unicast copy to every other local
   pod that joined that group.
3. The node gateway sends one unicast copy to the active reflector.
4. The reflector sends one unicast copy to every other gateway that
   has members, and only to gateways of cluster A.
5. A **cloud** gateway writes the payload as multicast on ``lo``.
   Local processes receive it. The cloud NIC is not used for that
   write.
6. The off-site **lan** gateway, if it has members, writes the
   payload once as ``239.x.x.x`` on the appliance LAN.
7. A **node** gateway writes one unicast copy to each local member
   pod.

Off-site appliance sends
------------------------

1. Appliance transmits ``239.x.x.x`` on its LAN.
2. The **lan** gateway on that LAN receives it (it has joined).
3. Steps 3–7 above. Pods and cloud VMs in cluster A receive the
   payload. Cluster B's reflector is a different process and does
   not get the packet.

Azure VM sends
--------------

1. The process transmits on ``lo`` only.
2. The cloud gateway on that VM reads ``lo`` and unicasts to the
   reflector over the Azure NIC.
3. Same fan-out. AKS pods receive unicast from their node gateway.
   Another Azure VM receives ``239`` on its own ``lo``.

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

DaemonSet, one gateway pod per AKS node, ``hostNetwork: true`` so it
can send unicast on the node NIC. It does not own a multicast NIC.

Pod-to-gateway traffic uses the node IP and a fixed port. Cilium
network policy allows that port from pods in the cluster and denies
it from other namespaces if required. No Cilium multicast setting.

AKS nodes run mode **node**. Azure VMs run mode **cloud**. The
off-site host runs mode **lan**. They meet at the Azure reflector.

The reflector is an Azure VM in the same region as the AKS cluster.
It must be reachable by unicast from every gateway of that cluster,
including the off-site lan gateway. It must not be reachable as a
reflector by any other cluster.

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
4. AKS DaemonSet, mode **node**. A pod sends unicast to the node
   gateway. The Azure VM receives it. Cilium multicast stays off.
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
