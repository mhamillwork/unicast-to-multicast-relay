========================================
Requirements
========================================

Status
======

``SHALL.md`` is the source of truth for what the system must do.
This page records the problem, the scope, the performance model, and
the acceptance tests. If anything here disagrees with ``SHALL.md``,
``SHALL.md`` wins. Platform limits are in ``platforms.rst``. The
implementation is described in ``design.rst``.

Problem
=======

Pods, cloud VMs, and off-site hosts must share UDP group traffic:
one send, many receivers, payload unchanged. Several group planes
may run at the same time. Group plane A and group plane B must not
see each other's groups.

The reference network is Azure. Pods run on AKS. Virtual machines
run in the same VNet or a peered VNet. An off-site appliance, if
present, keeps wire multicast on its own LAN and reaches Azure by
unicast over VPN Gateway or ExpressRoute.

- An Azure VNet drops ``239.x.x.x``. VPN Gateway and ExpressRoute do
  not add it back. There is no L2 in the VNet, so VRRP does not work.
- AWS is the same unicast rule, not the example used below.
- Cilium multicast can carry multicast inside one Kubernetes cluster.
  It does not reach Azure VMs or an off-site host.

A design that emits ``239.x.x.x`` on an Azure NIC does not work. A
design that depends on a paid multicast overlay is out of scope.

Operating modes
===============

- **Cilium mode** is the default Kubernetes deploy. Cilium carries
  in-cluster multicast, the IGMP snooper manages Cilium's multicast
  tables, and one bridge connects the cluster to the reflector.
- **Sidecar mode** is the fallback for clusters whose CNI does not
  carry multicast. Each multicast pod runs a gateway sidecar.
- **Cloud VMs** run the same gateway as a systemd or Windows service.
- **Off-site appliances** keep wire multicast on their LAN, and one
  LAN node connects that LAN to the reflector.

Sidecars and VM services use the ``gp0`` virtual multicast interface
by default and fall back to loopback where a virtual interface is not
permitted.

Scope
=====

In
--

- IPv4 UDP.
- One group plane, many groups.
- Join and leave without redeploying the cluster.
- Static members for gateways that are always on.
- Dynamic members for pods and VMs that come and go.
- More than one Kubernetes cluster sharing one group plane.

Out
---

- Paid or marketplace multicast products.
- Provider wire multicast as a required path.
- PIM routing, IGMP proxy products, or a multicast WAN.
- IPv6.
- Non-UDP.
- Letting traffic cross between two separate group planes.
- VRRP or keepalived on Azure or AWS. Those clouds have no L2 for it.

Performance
===========

State the real cost. Do not treat fan-out as free.

- Local delivery on one host is one copy on that host. A real LAN,
  used only by an off-site appliance, is one copy on that LAN.
- In Cilium mode, pod-to-pod traffic is copied by Cilium and does not
  pass through the reflector.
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
bridge does not pass. The lab stages are drawn in
``group-plane-test.html``.

1. **Azure VMs.** Two VMs in one VNet using ``gp0``. tcpdump on each
   NIC shows unicast UDP only, with no non-link-local multicast
   destinations. The receiving application still gets the payload.
2. **Cilium mode.** Two pods on different nodes exchange ``239.x.x.x``
   through Cilium. An Azure VM in the same group plane exchanges the
   same payload with those pods through the bridge and reflector. A
   group with only pod members never reaches the reflector. tcpdump
   on the node NIC and the VM NIC shows unicast only.
3. **Sidecar mode.** On a cluster without Cilium multicast, an
   injected sidecar relays a pod's ``239.x.x.x`` to an Azure VM in
   the same group plane. tcpdump on the node NIC and the VM NIC shows
   unicast only.
4. **Off-site appliance.** The appliance sends wire multicast on its
   LAN. A pod in the matching AKS cluster receives the payload. The
   reverse works. A capture on VPN Gateway or ExpressRoute shows
   unicast only.
5. **Isolation.** Two AKS clusters, same group address, separate
   group planes. No payload crosses.
6. **Membership.** A pod leaves. Within the heartbeat timeout it
   stops receiving. A new pod joins and starts receiving without a
   process restart on the sender. A pod that only listens is
   included.
7. **Failover.** Losing the active reflector or the active bridge
   moves traffic to the standby. In-cluster Cilium traffic continues
   during the gap.
8. **Cilium upgrade.** Cilium mode works on the supported Cilium
   release, and sidecar mode works on a CNI without multicast.
