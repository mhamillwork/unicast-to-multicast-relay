========================================
Off-site edge hardware
========================================

Status
======

Hardware that can sit on the off-site appliance LAN, run ``group-plane``
in **lan** mode, and reach the cluster reflector over unicast. Platform
limits are in ``platforms.rst``. The role's requirements are in
``SHALL.md``. It is described in ``design.rst`` and installed in
``operations.rst``.

This file names current products and the NIC layout each one should
use. It is a purchasing suggestion, not a lab parts list.

What this host does
===================

One Linux host per off-site LAN, one cluster, role ``lan``. The
appliance is unchanged and keeps sending wire ``239`` on its VLAN.
This host joins those groups and speaks unicast UDP to the Azure
reflector pair (default ports ``7000`` data and ``7001`` control).

The reflector does the fan-out. This host sends **one** unicast copy
of each LAN datagram to the active reflector, and writes **one**
multicast datagram on the appliance VLAN for each frame the reflector
sends back. WAN rate is the traffic that crosses the site, plus the
22-byte VXLAN and inner Ethernet header, plus one heartbeat per
second. It does not grow with the number of cloud members.

``group-plane`` on this role is one thread: ``epoll``, then
``recvfrom`` / ``sendto`` per datagram. The reflector uses
``recvmmsg``; the lan gateway does not. A faster clock on one core
raises the ceiling. Extra cores do not. The process does not use
DPDK, SR-IOV, or a SmartNIC data plane. It needs a normal kernel
UDP socket on a NIC whose driver programs the hardware multicast
filter from the IGMP join.

Two ports, two jobs
===================

- **LAN port.** Member of the appliance L2 VLAN. ``lan_iface`` in
  ``configs/lan-gw.conf.example``. Joins each configured ``239.x.x.x``.
  Transmits with ``IP_MULTICAST_LOOP=0``. Match the switch: 1000BASE-T
  when the appliance VLAN is 1 GbE, 10 GbE when that VLAN is already
  10 GbE or the aggregate group rate is a large fraction of 1 Gbit/s.
- **WAN port.** Routed unicast toward Azure. ExpressRoute private
  peering or a VPN whose inner address is stable. The reflector learns
  this host from ``recvfrom`` and sends replies to that source address
  and the advertised data port. A changing NAT pool breaks the return
  path.
- **Management port.** The BMC (iDRAC, iLO, XCC, or IPMI) on a separate
  management network. A hung forwarder is still reachable.

Keep the two data ports on separate controllers. Set
``rp_filter=2`` on the LAN port, as ``operations.rst`` already
requires. Permit UDP **both directions** between this host and both
reflector addresses on ``7000`` and ``7001``. A quiet group still has
to accept a new flow from the reflector; a stateful "reply only" rule
drops it.

Stay at ``max_payload = 1350``. The VXLAN datagram then stays at
1400 bytes and fits a 1500-byte path. ExpressRoute gateways do
not fragment. Raise ``max_payload`` only after the whole path,
including the VPN or provider edge, is jumbo and has been measured.

After boot, ``ip maddr show dev <lan_iface>`` must list every
configured group. If the switch runs IGMP snooping and has no querier,
enable the querier on the switch. The config limit is 512 groups.
Typical deployments use far fewer, but check the NIC's multicast
filter capacity before approaching that limit. A switch with no
querier still drops them.

On the LAN port, turn GRO and LRO off (``ethtool -K <lan_iface> gro off
lro off``) and leave checksum offload on. Pin ``group-plane`` and that
port's IRQ to the same core. Give the process a core whose boost is
the high one. Leave the other cores for IRQs, SSH, and monitoring.

16 GB of ECC RAM is enough. One SSD holds Ubuntu and the journal;
mirror the boot device when the chassis has two M.2 slots. The
reflector stays on its Azure VM. This host does not run it.

A second cluster at the same site gets a second host on a second LAN.
One host with two ``lan`` processes on one VLAN loops the group.

Suggested machines
==================

All four run stock Ubuntu LTS and ``systemd``, the same userland
``operations.rst`` already uses. Buy the 8-core part when the vendor
offers a choice. ``group-plane`` will not go faster on a 64-core
socket.

Default: Supermicro SYS-110D-16C-FRAN8TP
----------------------------------------

Short 1U (399 mm), redundant 800 W supplies, ECC, BMC, and the port
split this role wants already on the board:

- 4× 1GbE RJ45, Intel I350 (``igb``). Use one of these as
  ``lan_iface`` when the appliance VLAN is copper gigabit.
- 2× 10GBASE-T, Intel X550 (``ixgbe``), and 2× 25GbE SFP28 from the
  Xeon D SoC. Use one of these as the WAN port toward the existing
  ExpressRoute customer edge or VPN firewall.
- Dedicated 1GbE BMC port.

The soldered CPU is a 16-core Xeon D-2775TE at 100 W. The extra cores
stay idle and that is fine; the reason to buy this chassis is the
I350 plus a separate 10/25GbE controller, not the core count. Put it
in a conditioned closet next to the site router. The router keeps
doing BGP or IPsec. This host only routes unicast at the WAN NIC and
forwards groups in user space.

OEM rack, small CPU: HPE ProLiant DL145 Gen11
----------------------------------------------

2U, about 16 inches deep without the filter bezel, wall or desk or
rack, dual AC or −48 V supplies, iLO, dust filter, inlet air from
−5 °C to 55 °C. Order the **EPYC 8024P**: 8 cores, 2.4 GHz base,
3.0 GHz max, 90 W. The same chassis offers up to 64 cores; those
parts add heat and do not speed this forwarder.

NICs, from the HPE adapter list for this server:

- LAN: Intel I350-T4 1GbE OCP (P08449-B21) when the appliance VLAN is
  1000BASE-T.
- WAN: Intel E810-XXVDA2 10/25GbE (P08443-B21 or the OCP part
  P10106-B21) when the handoff is 10 or 25 GbE. A second I350 port is
  enough when the crossing rate fits in 1 GbE.

Install Ubuntu on the NS204i-u boot device. iLO goes on the management
network.

Harsh site: Dell PowerEdge XR4000z with one XR4510c
---------------------------------------------------

The stackable XR4000z chassis holds one compute sled, redundant power,
and a lockable filtered bezel. The sled is a Xeon D-2700 class SoC
with an Intel E823 NIC (``ice``) on a 4× SFP28 I/O board, ECC, iDRAC9,
and a chassis rated −5 °C to 55 °C, MIL-STD-810H, and NEBS Level 3.
Order BIOS 1.15.1 or later on the XR4510c so the E823 is still present
after a warm reboot.

Pick the 8-core **Xeon D-2733NT** (2.1 GHz, 80 W). On that part the
I/O board is 4× 10GbE, which is more than this role needs. Use one
SFP+ port as ``lan_iface`` and a second as the WAN port. If the
appliance switch is copper, use the XR4520c sled instead: it has two
PCIe Gen4 x16 slots, so an Intel I350 can be the LAN port while one
onboard SFP28 stays the WAN port.

One XR sled per LAN. A second sled in the same chassis is a second
host only when it is cabled to a different VLAN and a different
cluster.

No separate WAN router: Advantech FWA-3051
------------------------------------------

1U uCPE. Ubuntu is on the vendor OS list. Order the 8-core
**Xeon D-2832NT** (2.1 GHz). The front panel has 4× 1GbE on Intel
I350-AM4, 4× 1GbE on a Marvell 88E1543 with LAN bypass, 4× 10GbE SFP+
from the SoC, and a Redfish BMC.

- ``lan_iface`` is an **I350** port. Leave the bypass pair unused and
  bypass disabled. A fail-open short between those ports would bridge
  the appliance VLAN around the process that is supposed to be the
  only gateway.
- WAN is one SoC 10GbE port: BGP to the provider, or IPsec to Azure
  VPN Gateway, on the same Ubuntu install.

AES-NI covers typical VPN Gateway rates. QuickAssist on this CPU
matters only if the IPsec stack is built to use it. Pin that daemon
off the ``group-plane`` core. The address Azure sees must still be
stable.

NIC rules
=========

Use Intel I350 or I210 (``igb``) for a copper appliance VLAN, and
Intel X550 (``ixgbe``), E810, or E823 (``ice``) for 10/25GbE. NVIDIA
ConnectX in kernel mode (``mlx5``), as on the HPE OCP list, is also
fine for this socket API. Confirm the driver is in-tree on the Ubuntu
kernel ``operations.rst`` builds against.

The NIC must deliver joined groups to the socket and must honor
``IP_MULTICAST_IF`` and ``IP_MULTICAST_LOOP``. Check both with one
local sender on the VLAN and ``tcpdump`` on ``lan_iface``: the join
is visible, the host's own TX is not fed back into ``group-plane``
(the process also drops its own source port), and a capture on the
WAN port shows UDP unicast only.

Leave these out
===============

- A Cisco IOS, Junos, or FortiOS box as the place to run this binary.
  Those systems can be the WAN router in front of the Linux host.
  They are not the lan gateway.
- A SmartNIC or DPU (BlueField, Intel IPU) in offload mode. The
  process never sees the LAN if the NIC is not a normal kernel port.
- USB Ethernet, Realtek, and client boards. Lenovo ThinkEdge SE100
  is current and too small for this role: client CPU, in-band ECC
  only, two onboard 1GbE ports, and a rack limit of 5–35 °C.
- ThinkEdge SE350 V2 and SE360 V2. Both were withdrawn from marketing
  on 30 June 2026.
- Wi-Fi or LTE as ``lan_iface`` or as the path to the reflector.
- Two of these hosts on the same appliance VLAN.
- A 64-core edge server, a GPU, or a TSN NIC. The budget between this
  site and Azure is milliseconds, the cost of the unicast RTT plus
  one user-space forward.

Sources
=======

Supermicro SYS-110D-16C-FRAN8TP (I350, X550, SoC 25GbE, redundant
power, 399 mm):
https://www.supermicro.com/en/products/system/iot/1u/sys-110d-16c-fran8tp

HPE ProLiant DL145 Gen11 (EPYC 8024P 8-core 2.4/3.0 GHz 90 W; I350-T4
and E810 on the adapter list; −5 °C to 55 °C):
https://www.hpe.com/us/en/collaterals/collateral.a50009217enw.html

Dell PowerEdge XR4000 / XR4510c (Xeon D-2733NT 8-core 2.1 GHz 80 W;
4× 10GbE on that part; E823; −5 °C to 55 °C) and the E823 warm-reboot
BIOS fix:
https://www.delltechnologies.com/asset/en-my/products/servers/technical-support/dell-poweredge-xr4000-spec-sheet.pdf
https://i.dell.com/sites/csdocuments/Product_Docs/en/dell-poweredge-xr4000-technical-guide.pdf
https://www.dell.com/support/kbdoc/en-us/000221449/poweredge-xr4510c-intel-e823-c-not-detected-after-warm-reboot

Advantech FWA-3051 (D-2832NT 8-core 2.1 GHz; I350 and bypass ports;
Ubuntu listed):
https://www.advantech.com/en-us/products/5f790122-c29e-4453-bb73-0da4c95b7eca/fwa-3051/mod_0aa88783-5bc1-4879-b7b0-2d739be7e14f

Lenovo ThinkEdge SE100 limits, and SE350 V2 withdrawal (30 June 2026):
https://lenovopress.lenovo.com/lp1995-lenovo-thinkedge-se100-server
https://lenovopress.lenovo.com/lp1676-thinkedge-se350-v2-server
