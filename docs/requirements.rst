========================================
Requirements
========================================

Status
======

What the system must do. Platform limits are in ``platforms.rst``.
The implementation plan is in ``design.rst``.

Problem
=======

Pods, cloud VMs, and off-site hosts must share UDP group traffic:
one send, many receivers, payload unchanged. Several clusters may
run at the same time. Cluster A and cluster B must not see each
other's groups.

The reference network is Azure. Pods run on AKS. Virtual machines
run in the same VNet or a peered VNet. An off-site appliance, if
present, keeps wire multicast on its own LAN and reaches Azure by
unicast over VPN Gateway or ExpressRoute.

- An Azure VNet drops ``239.x.x.x``. VPN Gateway and ExpressRoute do
  not add it back. There is no L2 in the VNet, so VRRP does not work.
- AWS is the same unicast rule, not the example used below.
- Cilium multicast is an in-cluster beta. It does not reach Azure VMs
  or an off-site host, and it is not stable enough to build on.

A design that emits ``239.x.x.x`` on an Azure NIC does not work. A
design that depends on a paid multicast overlay is out of scope.

Required outcome
================

Each cluster has its own group plane.

1. A pod can send a UDP payload to a group and every current member
   of that group in that cluster receives the same payload.
2. Members may be pods, cloud VMs we operate, and off-site hosts.
3. An off-site host that can only speak wire multicast keeps doing
   so on its LAN. A host we operate on that LAN connects it to the
   group plane.
4. A cloud VM we operate can join the same groups. Its cloud NIC
   carries unicast only.
5. Cluster B receives nothing from cluster A, including when both use
   the same group address.
6. Cilium stays the pod unicast network. The group plane does not
   call Cilium multicast APIs and does not require
   ``multicast-enabled``.
7. Azure is the reference. AKS pods (sidecar) and Azure VMs (Linux
   and Windows) run the same **cloud** mode: ``239`` stays on the
   worker's local loopback interface, and every cloud NIC carries
   unicast UDP only.

Payload
=======

At the member, the UDP payload is the sender's payload. No
encryption, no rewrite, no extra bytes above the socket.

The unicast hop between a gateway and the reflector uses fixed UDP
ports and a small inter-gateway framing header carrying cluster id,
sender gateway id, and group port. The receiving gateway strips that
header before delivering the original payload to members.

Default maximum payload size is 1350 bytes so the framed UDP packet
stays under 1400 bytes and avoids fragmentation across ExpressRoute
and VPN gateways (configurable up to 65000 bytes for jumbo-capable
paths). Oversized payloads are dropped and counted.

Scope
=====

In
--

- IPv4 UDP.
- One cluster, many groups.
- Join and leave without redeploying the cluster.
- Static members for gateways that are always on.
- Dynamic members for pods and VMs that come and go.

Out
---

- Paid or marketplace multicast products.
- Provider wire multicast as a required path.
- PIM routing, IGMP proxy products, or a multicast WAN.
- IPv6.
- Non-UDP.
- Making two clusters share one group plane.
- VRRP or keepalived on Azure or AWS. Those clouds have no L2 for it.

Performance
===========

State the real cost. Do not treat fan-out as free.

- Local delivery on one Azure host is one copy on that host
  (loopback or unicast to pods on the node). A real LAN, used only
  by an off-site appliance, is one copy on that LAN.
- Remote delivery is one unicast copy per remote gateway that has
  members, then one local copy per member behind that gateway.
- A reflector that has G interested gateways sends at most G packets
  per input packet (G - 1 when the sending gateway is itself in the
  interested set; the sender is excluded). Gateway CPU and NIC, not
  the cloud fabric, set the ceiling.
- Cross-site delay is the unicast RTT of that path (VPN or
  ExpressRoute), plus one user-space forward at each gateway. Budget
  milliseconds between sites. Do not budget microseconds.
- Size the reflector for ``input packets/s × interested gateways``.
  If that product exceeds what one VM can forward, split groups
  across reflectors. Do not promise a single 2-vCPU box will hold
  every group at line rate.

Acceptance
==========

These are pass/fail tests on Azure. A test that never leaves a lab
bridge does not pass.

1. **Azure VMs.** Two VMs in one VNet. tcpdump on each NIC shows
   unicast UDP only, no ``239.0.0.0/8`` destinations. The receiving
   application still gets the payload from loopback.
2. **AKS.** A pod sends ``239.x.x.x`` on its pod loopback to its
   ``cloud`` sidecar. An Azure VM in the same cluster receives the same
   payload. tcpdump on the node NIC and the VM NIC shows unicast only.
3. **Off-site appliance.** The appliance sends wire multicast on its
   LAN. A pod in the matching AKS cluster receives the payload. The
   reverse works. A capture on VPN Gateway or ExpressRoute shows
   unicast only.
4. **Isolation.** Two AKS clusters, same group address, each with its
   own reflector. No payload crosses.
5. **Membership.** A pod leaves. Within the heartbeat timeout it
   stops receiving. A new pod joins and starts receiving without a
   process restart on the sender.
6. **Cilium upgrade.** Pod sidecar unicast to the cluster reflector
   still works on the supported Cilium majors without turning Cilium
   multicast on.
