========================================
Platform facts
========================================

Status
======

Facts checked against vendor and kernel docs. This file states what
each network will and will not do. It is not a design.

Sources are listed at the end. If a behavior is not in those sources,
it is not claimed here.

Words
=====

**Underlay**
   The network that actually forwards packets: a Proxmox bridge, an
   Azure VNet, an AWS VPC, a site-to-site VPN, ExpressRoute, Direct
   Connect.

**Wire multicast**
   An IP packet whose destination is inside ``224.0.0.0/4`` (for this
   system, UDP to a ``239.x.x.x`` group) forwarded by that underlay.

**Unicast**
   An IP packet with one normal destination address. Azure and AWS
   forward this. VPNs and ExpressRoute forward this.

Reference
=========

Azure is the reference network for the design. AKS and Azure VMs are
the examples. AWS follows the same unicast rule and is not drawn as
the example. A Proxmox lab can forward wire multicast on a bridge.
That fact is recorded below. It is not the system under design.

Proxmox
=======

What works
----------

Proxmox guests on the same Linux bridge (``vmbr``) share an L2
segment. The bridge forwards UDP multicast between those ports. No
multicast router is required for that hop. Sending does not require
a join. Receiving, once snooping is selective, does.

Snooping is on by default. The bridge querier is off by default.
Linux bridge behavior, not a guess:

- Snooping on and no querier known: the bridge floods multicast.
  Delivery works, including to ports that never joined.
- A querier exists (this bridge, or queries arriving from a switch):
  groups that have an MDB entry go only to ports with an IGMP join,
  plus router ports. Groups with no MDB entry still flood while
  per-port ``mcast_flood`` stays at its default (on).
- ``224.0.0.0/24`` is not in that filtered set.

A physical switch is a different device. Proxmox documents that a
switch with IGMP snooping and no querier drops multicast. That
applies when frames leave the host (two hosts on one VLAN). It does
not apply to two VMs on one host-local bridge. For a VLAN that spans
hosts, run a querier on the bridge or on the switch, and have every
receiver join.

``rp_filter`` does not filter pure bridge forwarding. It applies when
a host socket receives the packet. Strict mode drops a packet whose
source is not routed back out the arrival interface. That hits a
multi-homed gateway. It does not hit two single-NIC VMs on one bridge.

One VLAN per cluster. Do not put two clusters on the same multicast
VLAN. The bridge will not enforce a Kubernetes boundary. PVE 6 and
later cluster traffic (corosync) is unicast. That fact is not a VM
multicast feature.

What does not work
------------------

A Proxmox bridge does not extend across Azure or AWS. IPsec and
WireGuard carry unicast to one peer. They do not replicate a group.
WireGuard's own design binds traffic to AllowedIPs and does not
forward multicast. Azure drops GRE, so a GRE tunnel plus ``pimd`` or
``smcroute`` cannot land inside a VNet. ``igmpproxy``, ``smcroute``,
and ``pimd`` move multicast between interfaces on a host you control.
They do not turn a VPN into a multicast LAN. Same VLAN needs none of
them.

Pods do not automatically sit on ``vmbr``. Cilium gives them their own
network. A pod sees the Proxmox VLAN only if you attach it on purpose:

- macvlan in bridge mode on that NIC, or
- ipvlan in **L2** mode (the kernel default ipvlan mode is L3, and
  L3 does not send or receive multicast), or
- ``hostNetwork`` on the node NIC.

Those interfaces are outside Cilium policy. The pod must join and
send on that interface. A route for ``239.0.0.0/8`` out the Cilium
interface sends the packet into the overlay, where it dies.

Azure
=====

What the VNet does
------------------

Microsoft documents all of the following:

- Virtual networks do not support multicast or broadcast.
- ``224.0.0.0/4`` cannot be used as a VNet address range.
- Virtual networks are Layer 3 overlays. Azure does not support Layer
  2 semantics. You cannot bring a VLAN into a VNet.
- Unicast IP is supported.
- Multicast, broadcast, IP-in-IP, and GRE are blocked in the VNet.

A packet from a VM or node NIC with destination ``239.x.x.x`` is
blocked by the fabric. ``239.0.0.0/8`` is inside ``224.0.0.0/4``. No
security-group rule changes that. Microsoft workload docs say the same
thing in product terms: UDP multicast is not supported on Azure VMs
(Oracle on Azure, SAP BusinessObjects, JBoss EAP).

VPN Gateway and ExpressRoute move virtual-network unicast. ExpressRoute
advertises the VNet address space, which cannot be ``224.0.0.0/4``.
Their docs do not describe a multicast feature. They also do not contain
a sentence that says "multicast is unsupported" by name. There is no
documented path that converts an on-premises multicast frame into VNet
delivery. ExpressRoute gateways do not support fragmented packets.
Azure Load Balancer hashes a unicast flow to one backend. It does not
copy one datagram to every member.

There is no first-party Azure service that forwards wire multicast.
Marketplace overlays exist. They are out of scope.

What you can do
---------------

Send and receive ordinary UDP unicast between Azure VMs, AKS nodes,
and a peered or VPN-connected site. Build group delivery in software
on top of that.

VRRP and other L2 failover protocols do not work. There is no LAN to
carry them.

AWS
===

VPC alone
---------

A VPC is not a multicast LAN. ``224.0.0.0/4`` cannot be a VPC CIDR.
AWS documents no multicast forwarding path except Transit Gateway, and
that path exists only for subnets associated with a multicast domain.
Two EC2 instances do not receive each other's ``239.x.x.x`` traffic
just by sharing a subnet. The sender's ``sendto`` can still succeed.
Delivery is the part the VPC does not provide.

Transit Gateway multicast
-------------------------

AWS can route multicast between subnets of VPCs attached to a
multicast-enabled Transit Gateway. That feature is real. It is not
the underlay for this system. Limits, from the AWS docs:

- It routes multicast only between VPC attachments on that transit
  gateway.
- It does not route multicast over Direct Connect, Site-to-Site VPN,
  peering attachments, or Connect attachments. Off-site assets are
  outside this feature.
- A subnet belongs to one multicast domain.
- Membership is per elastic network interface, not per pod.
- IGMPv2 is the dynamic protocol. EC2's default IGMP is v3. Members
  must be forced to v2 (``net.ipv4.conf.<if>.force_igmp_version=2``).
- ``Igmpv2Support`` and ``StaticSourcesSupport`` cannot both be
  enabled. With static sources on, only registered sources may send,
  and members only receive. With static sources off, any instance in
  an associated subnet may send; members receive.
- A non-Nitro instance cannot be a multicast sender.
- The transit gateway does not fragment multicast. Fragments are
  dropped.
- Hard quotas on the quotas page: 100 members per group, 1 Gbps per
  flow, 20 Gbps aggregate per Availability Zone. Per-flow packet rate
  drops from 75,000 pps below 10 receivers to 15,000 pps above 10.
  AWS states this may be unsuitable for high-frequency or
  performance-sensitive applications. Region support is a separate
  FAQ list and is not every region where Transit Gateway itself
  exists. Check that list before any AWS-only experiment.
- IGMP queries come from ``0.0.0.0`` to ``224.0.0.1``, protocol 2.
  Security groups and network ACLs must allow them. Linux often emits
  IGMPv3; AWS documents forcing IGMPv2
  (``net.ipv4.conf.<if>.force_igmp_version=2``).

EKS
---

Transit Gateway multicast membership is an ENI property. The default
pod interface on EKS does not become a group member because the pod
sent IGMP. An open EKS containers-roadmap request (issue 2517) reports
that IGMPv2 from pods is not applied to the transit gateway, while
the same join works on EC2 and ECS.

Published AWS examples that do get multicast into EKS add a second
ENI on a multicast-domain subnet, tag it so the VPC CNI leaves it
alone, and hand that NIC to the pod with Multus. That is extra
machinery, AWS-only, and it still cannot cross Direct Connect or VPN
to an off-site host, and it does not exist on Azure.

Cilium on AWS
-------------

Cilium's own multicast path encapsulates between nodes. The transit
gateway never sees a pod's ``239.x.x.x`` packet. Do not combine the
two and expect wire multicast.

Cilium
======

Cilium is the pod network. It carries unicast pod traffic and, with
its multicast feature enabled, in-cluster multicast.

Cilium multicast is absent from the 1.15 docs and present from 1.16
as a beta. The 1.20.5 page is still marked beta. The control command
is not stable across those versions: 1.16 documents per-agent
``cilium-dbg bpf multicast``; later docs add ``cilium multicast``.
Do not build on that CLI.

Documented limits:

- Requires VXLAN tunnel mode. Geneve and native routing are outside
  that page.
- Kernels: ``>= 5.10`` on AMD64, ``>= 6.0`` on AArch64.
- The flag defaults off.
- Group and subscriber maps are programmed per node. Subscribers in
  the documented flow are other nodes' Cilium internal IPs, not
  external hosts.
- Does not work with IPsec between Cilium-managed pods.
- Does not attach the cluster to a Proxmox VLAN, an Azure VNet, or an
  off-site LAN.

Cilium mode uses this feature, pinned to Cilium 1.20.x, VXLAN tunnel
mode, ``multicast-enabled=true``, and no IPsec or WireGuard between
Cilium pods. On AKS that means bring-your-own CNI. Sidecar mode does
not depend on it. Managed Azure CNI powered by Cilium stays on
sidecar mode.

Off-site assets
===============

An appliance that only sends and receives wire multicast can keep
doing that on its own LAN. That LAN must contain a Linux host we run.
That host joins the group and talks unicast to the rest of the
system.

Nothing in Azure VPN Gateway, ExpressRoute, or AWS Site-to-Site VPN /
Direct Connect will carry the appliance's ``239.x.x.x`` packets into
the cloud. The Linux host on the appliance LAN is mandatory if that
appliance cannot speak unicast.

Cross-site rule
===============

Wire multicast stays inside an L2 domain that actually forwards it.
In the Azure reference design, that is only the off-site LAN (a
Proxmox lab bridge is the same L2 case for testing only).

Everywhere else, including every cloud NIC and every tunnel into
Azure or AWS, the packet on the underlay is unicast UDP.

Sources
=======

Azure Virtual Network FAQ (multicast and broadcast: no; ``224.0.0.0/4``
not an address range; no L2; GRE and IP-in-IP blocked; unicast
allowed):
https://learn.microsoft.com/en-us/azure/virtual-network/virtual-networks-faq

Azure workload notes that UDP multicast is not supported on VMs:
https://learn.microsoft.com/en-us/azure/virtual-machines/workloads/oracle/oracle-overview

AWS VPC CIDR (``224.0.0.0/4`` not allowed) and Transit Gateway quotas
(100 members per group, 1 Gbps per flow):
https://docs.aws.amazon.com/vpc/latest/userguide/vpc-cidr-blocks.html
https://docs.aws.amazon.com/vpc/latest/tgw/transit-gateway-quotas.html

Transit Gateway FAQ (multicast attachments; IGMPv2):
https://aws.amazon.com/transit-gateway/faqs/

Azure ExpressRoute gateways (unicast routing; fragmented packets not
supported on the gateway):
https://learn.microsoft.com/en-us/azure/expressroute/expressroute-about-virtual-network-gateways

AWS Transit Gateway multicast (VPC-only; no DX, VPN, peering, or
Connect; Nitro senders; no multicast fragmentation; IGMP query
behavior):
https://docs.aws.amazon.com/vpc/latest/tgw/tgw-multicast-overview.html

EKS and transit gateway multicast (pod IGMP not applied; workaround is
a dedicated ENI plus Multus):
https://github.com/aws/containers-roadmap/issues/2517
https://aws.amazon.com/blogs/networking-and-content-delivery/modernizing-financial-networks-huatai-securities-multicast-implementation-on-aws/

Cilium 1.20.5 multicast (beta, VXLAN, kernel floors, per-node
subscribers, no IPsec):
https://docs.cilium.io/en/stable/network/multicast/
https://docs.cilium.io/en/stable/operations/system_requirements/

Linux bridge multicast (snooping default on, querier default off;
no querier means flood; a querier stops the flood):
https://docs.kernel.org/networking/bridge.html
https://man7.org/linux/man-pages/man8/bridge.8.html

Proxmox bridge notes (switch IGMP snooping without a querier drops
multicast once frames leave the host):
https://pve.proxmox.com/wiki/Multicast_notes

ipvlan (L3/L3S do not send or receive multicast; L2 does):
https://docs.kernel.org/networking/ipvlan.html
