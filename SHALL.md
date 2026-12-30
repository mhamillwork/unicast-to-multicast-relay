# `shall` document. This software shall ...

This is the source of truth for the operational capability of group-plane. Other documents describe how it is built and operated and defer to this one. `[x]` means implemented. `[ ]` means required and still open.

A **group plane** is the set of members that share one cluster identity. A **gateway** is any process that registers with the reflector: a Kubernetes sidecar, a VM service, an off-site LAN node, or a Cilium-mode bridge.

## System and operating modes

- [x] Unmodified applications in Kubernetes pods, on Linux and Windows cloud VMs, and on off-site appliances shall exchange IPv4 UDP multicast within one group plane, and each receiver shall get the sender's exact UDP payload.
- [x] Every cloud NIC, VNet, VPN, and ExpressRoute link shall carry only unicast traffic for the group plane. Multicast shall be confined to a local interface on a pod or VM, to the Cilium pod network, or to an off-site appliance LAN.
- [x] Each Kubernetes cluster shall run in one of two modes, chosen at deploy time. **Cilium mode** shall be the default and preferred mode. **Sidecar mode** shall be the fallback for clusters whose CNI does not carry multicast, including managed AKS Cilium.
- [x] In Cilium mode, Cilium shall forward multicast between pods, the IGMP snooper shall manage Cilium's multicast tables, and the bridge shall connect the cluster to the reflector. Application pods shall run without a sidecar.
- [x] In sidecar mode, and on every cloud VM, a gateway attached to each multicast workload shall capture multicast on a local interface and relay it as unicast through the reflector.
- [x] Sidecars and VM services shall use the Layer-3 virtual multicast interface by default. Loopback delivery shall remain available as a fallback where a virtual interface is not permitted.

## Wire protocol

- [x] Data between every gateway role and the reflector shall travel as unicast VXLAN on `data_port` (default 7000). The VXLAN VNI shall be the group-plane `cluster_id`, and `cluster_id` shall fit in 24 bits.
- [x] Each VXLAN frame shall carry an inner Ethernet header and one IPv4 UDP multicast packet. A Layer-3 `tun` gateway shall wrap the original `gp0` packet, including IPv4 fragments. Loopback, LAN, node, and bridge gateways shall reconstruct that IPv4 UDP packet around the captured payload.
- [x] Membership shall continue to use `GPC2` heartbeats on `ctrl_port` (default 7001).
- [x] An underlay capture of UDP `data_port` shall be readable as VXLAN and shall expose the inner multicast addresses, UDP ports, and application payload.

## Cilium mode: IGMP snooper

- [x] One IGMP snooper shall run on each Kubernetes node as a control-plane process. Cilium shall remain the only forwarder of multicast data between pods.
- [x] The snooper shall observe IGMPv2 and IGMPv3 joins and leaves from pods on its node for non-link-local groups (`224.0.1.0` through `239.255.255.255`) and shall ignore link-local multicast (`224.0.0.0/24`).
- [x] The snooper shall create a Cilium multicast group when a pod joins it or sends to it, including a sender that never joins, and shall support a static list of groups created before the first packet.
- [x] When a join arrives for a group that Cilium did not yet know, the snooper shall create the group and replay the join so the pod becomes a subscriber.
- [x] For each group, the snooper shall program the local pods that joined it and the remote nodes that have at least one member, so Cilium sends each packet only where members exist.
- [x] Snoopers on different nodes shall exchange membership with one another. A node that stops publishing (default 25 s) shall be removed from the other nodes' tables.
- [ ] An IGMP join alone shall be enough to advertise a group to other snoopers and to the bridge. The advertised membership shall be keyed by group IP and shall not require a known UDP port or prior traffic on that group.
- [ ] When a pod leaves one group, the snooper shall remove that pod from that group only and keep its memberships in other groups.
- [x] When a pod is deleted, the snooper shall remove that pod's stale memberships. After startup, the snooper shall hold off deletions for a grace period (default 15 s) so a restart does not drop live groups.
- [ ] When a new pod reuses a deleted pod's IP, the snooper shall not carry the deleted pod's memberships over to the new pod.
- [x] The snooper shall periodically query pods for their membership (default every 125 s) so memberships can be rediscovered after a snooper restart.
- [ ] The bridge's own joins shall be programmed in Cilium so the bridge receives traffic, and shall be excluded from the application membership advertised back to the bridge.
- [ ] The snooper shall publish its node's application membership to both the active and the standby bridge.
- [ ] Membership publication shall cover the full group capacity (512 groups) while keeping each UDP packet under 1400 bytes.
- [x] If Cilium's multicast tables are unavailable, the snooper shall log a warning and report itself not ready.
- [x] The snooper shall validate its configuration at startup, report counters on request, and shut down cleanly on termination signals.
- [ ] The snooper shall support live configuration reload, rejecting an invalid reload while keeping the active configuration, and runtime log-level changes.

## Cilium mode: bridge

- [x] Each Cilium-mode cluster that exchanges multicast with members outside the cluster shall run one active bridge as an ordinary pod on the Cilium pod network, without host networking. An optional standby bridge may run beside it.
- [x] A Cilium-mode cluster with no outside members shall be deployable with only the IGMP snooper, without a bridge or a reflector.
- [x] The bridge shall join a group on Cilium only while at least one other member of the group plane wants that group, and shall leave it when that interest ends.
- [x] When a pod sends to a group the bridge has joined, the bridge shall forward one unicast VXLAN copy with the unchanged payload to the reflector.
- [x] The bridge shall subscribe at the reflector to the groups that application pods in its cluster have joined, and shall support optional static groups.
- [ ] The bridge shall subscribe to each joined group by group IP, accept traffic for any UDP port on that group, and deliver it into the cluster on the original UDP port.
- [ ] When another member wants a group by group IP alone, the bridge shall capture and forward traffic for every UDP port on that group.
- [x] When the bridge receives a relayed datagram for a group that application pods have joined, it shall inject the unchanged payload once as IPv4 UDP multicast on the Cilium pod network, without joining the group to do so.
- [x] Traffic for a group with no outside interest shall stay on Cilium and shall not reach the bridge or the reflector.
- [x] A datagram the bridge injects shall never be forwarded back to the reflector, and a relayed datagram that originated from the same bridge shall never be injected.
- [x] Inner IPv4 packets larger than `max_payload` (default 1350 bytes) shall be dropped and counted. The reconstructed UDP payload on the bridge is limited to `max_payload - 28`. Packets from an unconfigured reflector source, from another cluster identity, or for a group no application pod has joined shall be dropped.
- [x] Cluster membership that snoopers stop refreshing shall expire, and the bridge shall stop subscribing to it.
- [x] The standby bridge shall stay idle while the active bridge answers health probes. After consecutive missed probes (default 3), it shall take over forwarding, and it shall return to idle when the active bridge answers again.
- [ ] After taking over, the standby bridge shall forward in both directions using current cluster membership.
- [x] The bridge shall fail over to the standby reflector after consecutive missed heartbeat acknowledgements (default 3).
- [ ] If no standby reflector is configured and heartbeats time out, the bridge shall re-resolve the active reflector's address and retry registration.
- [x] The bridge shall report packet counters on request and shut down cleanly on termination signals.
- [ ] The bridge shall support live configuration reload, rejecting an invalid reload while keeping the active configuration, and runtime log-level changes.

## Reflector

- [x] The reflector shall run as a standalone unicast UDP relay, either as a Kubernetes pod or on a VM, deployed as an active/standby pair per group plane. It shall require no L2 failover mechanism (such as VRRP) and share no state between active and standby instances.
- [x] An in-cluster reflector that serves members outside the cluster shall be exposable through a LoadBalancer or NodePort Service that preserves each gateway's source address.
- [x] When a gateway sends a valid heartbeat, the reflector shall record the gateway's return IP from the packet's network source address and its data port from the registration message, update that gateway's subscribed groups, and return an acknowledgement.
- [x] The reflector shall maintain live group memberships keyed by cluster, multicast IP, and UDP port, supporting at least 4096 concurrent gateways and 512 groups per gateway.
- [ ] A subscription keyed by group IP alone shall receive traffic for every UDP port on that group IP, and traffic from a sender that does not name a port shall reach subscribers of the matching group IP and UDP port.
- [x] When a gateway's heartbeat omits a previously subscribed group, the reflector shall immediately stop forwarding that group to that gateway.
- [x] When a gateway fails to send a valid heartbeat within the expiry window (default 3 missed 1 s intervals), the reflector shall expire the gateway and remove all of its group subscriptions.
- [x] When a valid VXLAN data datagram arrives, the reflector shall forward one unicast copy of that frame, with the inner packet untouched, to every other currently subscribed gateway in the same cluster and group, excluding the sending gateway.
- [x] The reflector shall not buffer or cache payloads, shall not rewrite application payloads, and shall forward traffic from a sender even if that sender is not itself subscribed to the group.
- [x] When a valid data datagram arrives for a group with no other active subscribers, the reflector shall discard it.
- [x] The reflector shall send each bridge the set of groups that other gateways in the same group plane want, and shall refresh that set as membership changes.
- [ ] Multiple Cilium-mode clusters shall be able to share one group plane through their bridges. The interest sent to each bridge shall include the groups advertised by every other active bridge and exclude its own.
- [x] Cluster isolation shall be strictly enforced: a single-cluster reflector shall drop all heartbeats and VXLAN data whose VNI is any other cluster, and a multi-cluster reflector shall never forward traffic across clusters even when two clusters use the same multicast IP and UDP port.
- [x] Malformed packets, invalid or zero identifiers, and inner IPv4 packets exceeding `max_payload` (default 1350 bytes) shall be dropped and counted; invalid heartbeats or heartbeats arriving when the gateway table is full shall be dropped without acknowledgement.
- [x] A standby reflector shall hold no subscriptions until gateways fail over to it, at which point one heartbeat from each gateway shall populate its forwarding table within one round-trip.
- [x] Configuration reloads shall apply updated cluster policy, payload limits, heartbeat timeouts, and log level without restarting (immediately evicting gateways from disallowed clusters if restricted to a single cluster), while rejecting invalid configs without disrupting active traffic.
- [x] Packet/drop counters, runtime log-level changes, and graceful shutdown with a counter summary shall be supported.

## Gateway behavior shared by sidecars and VM services

- [x] When an unmodified local application transmits an IPv4 UDP multicast datagram, the gateway shall capture it from the local multicast interface and forward one unicast VXLAN copy, with the application payload unchanged, to the active reflector.
- [x] When the gateway receives a relayed datagram from a configured reflector for a group active locally, it shall deliver the exact original UDP payload once as IPv4 UDP multicast on the local multicast interface.
- [x] Local applications on the same pod or VM shall receive each other's multicast regardless of reflector reachability.
- [x] A datagram injected locally by the gateway shall never be re-captured and re-forwarded to the reflector, and a relayed datagram originally sent by the same gateway shall never be re-delivered locally.
- [x] When a local application joins or leaves a non-link-local multicast group (outside `224.0.0.0/24`), the gateway shall detect the change automatically and update its reflector subscriptions without restarting the pod or application.
- [x] When no local application is listening on a configured group, the gateway shall support suppressing that group's subscription so the reflector does not forward unused traffic to it.
- [x] Any relayed inner IPv4 packet larger than `max_payload` (default 1350 bytes, configurable up to 65,000 bytes) shall be dropped and counted rather than fragmented on the unicast underlay. Loopback, LAN, node, and bridge gateways shall also drop a reconstructed UDP payload larger than `max_payload - 28`.
- [x] Any unicast packet arriving from an address or port other than the configured active or standby reflector, carrying a different cluster identity, or targeting a group not active locally shall be dropped and counted.
- [x] The gateway shall send periodic heartbeats (default every 1 s) to the active reflector; if consecutive heartbeats go unacknowledged (default 3), it shall fail over to the standby reflector and immediately register all active groups.
- [x] If no standby reflector is configured and heartbeats time out, the gateway shall re-resolve the active reflector's address and retry registration.
- [x] If the local multicast interface is unavailable or lacks an IPv4 address at startup, the gateway shall exit with an error rather than silently dropping traffic.
- [x] Configuration changes (groups, reflectors, limits) shall be reloadable without restarting the gateway or interrupting local applications; an invalid reload shall be rejected while preserving the active configuration.
- [x] Packet counts, drop counts, and logging verbosity shall be inspectable and adjustable at runtime, and termination signals shall flush final counters before exit.

## Sidecar mode: Kubernetes sidecar

- [x] Each multicast-enabled pod shall run a sidecar container in the application container's shared network namespace, without requiring host networking, a per-node DaemonSet, or CNI multicast support.
- [x] New pods in the namespaces selected by the operator shall receive the sidecar automatically, including replacement replicas. A pod shall be able to opt out, and the group-plane's own pods shall never be injected.
- [x] Manual sidecar attachment shall remain available for clusters that cannot run an admission webhook.
- [x] The local multicast interface shall be ready before the application container starts, so application multicast traffic remains inside the pod and never leaks onto the cluster network.
- [x] Each pod replica shall automatically obtain a unique gateway identity without requiring manual per-pod ID configuration.

## VM service

- [x] On each cloud VM hosting unmodified IPv4 UDP multicast applications, the gateway shall run as a systemd service on Linux or a Windows service on Windows, and shall start automatically with the host.
- [x] Before starting the gateway, the service setup shall validate the configuration and prevent startup on any invalid configuration; if the Linux service exits unexpectedly, systemd shall automatically restart it within 1 second.
- [x] The VM shall route multicast to its local multicast interface and block that multicast outbound on its cloud NIC so zero multicast packets ever leave the VM onto the cloud network.
- [x] The service shall support static group lists and automatic discovery of local multicast listeners (excluding `224.0.0.0/24`).

## Layer-3 virtual multicast interface (default)

- [x] On a host or pod operating in Layer-3 mode, the system shall present a non-loopback virtual network interface that advertises multicast capability so unmodified applications and frameworks that skip loopback interfaces (such as DDS, JGroups, Hazelcast, and .NET) discover and use it automatically.
- [x] In Layer-3 mode, the relay shall intercept and deliver IPv4 multicast packets without claiming any application UDP ports, so applications that require exclusive port ownership or load-balanced port sharing never suffer port conflicts or split delivery.
- [x] Multiple multicast groups sharing the same UDP port (such as `239.10.0.1:5000` and `239.10.0.2:5000`) shall remain strictly isolated with zero cross-group leakage or duplicate forwarding on both Linux and Windows.
- [x] All non-link-local IPv4 multicast traffic (`224.0.1.0` through `239.255.255.255`) shall be routed to the virtual multicast interface and blocked outbound on the cloud NIC, while link-local control multicast (`224.0.0.0/24`, such as IGMP and mDNS) shall remain on the default network interface.
- [x] When a Layer-3 multicast packet is delivered to a receiving host or pod, its original source IPv4 address and UDP ports shall be preserved so receiving applications observe the true remote sender, can send unicast replies directly to it, and can filter traffic using Source-Specific Multicast (SSM).
- [x] The virtual multicast interface MTU shall default to 1350 bytes so outbound application datagrams larger than 1350 bytes (up to 64 KiB) are fragmented by the sending OS before relay, carried unfragmented as VXLAN across the unicast underlay in packets of 1400 bytes, and transparently reassembled by the receiving OS.
- [x] When any local application joins or leaves a non-link-local multicast group on the virtual interface—whether bound to a specific group address or a wildcard address—the relay shall detect IGMPv2 and IGMPv3 joins immediately, process explicit leaves, periodically query local membership (default every 10 s), and expire unrefreshed groups after two missed query intervals plus 2 seconds.
- [x] IGMP control traffic and link-local multicast (`224.0.0.0/24`) on the virtual interface shall be handled locally and never forwarded across the unicast underlay; non-IPv4 packets (such as IPv6 multicast) shall be discarded cleanly without disrupting IPv4 forwarding.
- [x] When a local application transmits to a multicast group without joining it or opening a receive socket, its packets shall still be captured from the virtual interface and forwarded to subscribed remote peers without requiring static group configuration.
- [x] When multiple applications on the same host or pod share a group on the virtual interface, local delivery between them shall succeed regardless of reflector reachability; packets delivered from remote peers shall never loop back to the reflector, and packets sent locally shall never be re-delivered from the reflector.
- [x] On Linux hosts and pods in Layer-3 mode, reverse-path filtering on the virtual interface shall be loose or disabled so delivered packets carrying remote peer source IPs are not dropped by the OS; if strict filtering is active at startup, the relay shall surface an explicit warning or startup failure.
- [x] In Kubernetes, Layer-3 sidecar pods shall access `/dev/net/tun` with `CAP_NET_ADMIN` (via a TUN device plugin such as `squat.ai/tun` when running non-privileged, or `privileged: true` on cgroups v2 runtimes when using bare `hostPath`).
- [x] On Windows VMs in Layer-3 mode, the relay shall provision the virtual multicast adapter, its address, MTU, and non-link-local multicast routes automatically, provide the same zero-configuration IGMPv2/v3 group discovery as Linux, and support live configuration reload through the Windows service manager.

## Loopback fallback

- [x] In loopback fallback mode, the loopback interface shall be enabled for multicast and `239.0.0.0/8` shall be routed to it. On a VM, outbound `239.0.0.0/8` shall be blocked on the cloud NIC.
- [x] Configuring automatic discovery with no static groups on a platform that does not support it (such as Windows) shall fail validation at startup rather than silently running with zero groups, and any runtime inability to inspect local group memberships shall log a visible error rather than failing silently.

## Off-site LAN node

- [x] A single Linux host attached to an off-site appliance L2 VLAN shall bridge unmodified wire-multicast appliances on that VLAN to the cluster reflector using unicast VXLAN only across the WAN, VPN, or ExpressRoute link.
- [x] Exactly one LAN node shall serve a given appliance VLAN and cluster; running a second LAN node on the same VLAN is prohibited because it creates a forwarding loop through the reflector.
- [x] At startup, the LAN node shall verify that its appliance-facing interface exists, is up, has an IPv4 address, and supports multicast, and shall exit with an error if any check fails.
- [x] On a multi-homed host with separate LAN and WAN interfaces, loose or disabled reverse-path filtering shall be configured on the LAN interface so inbound multicast packets from appliances are not dropped by the host OS.
- [x] When an off-site appliance transmits an IPv4 UDP multicast datagram on its VLAN, the LAN node shall receive it via standard IGMP membership (even if the appliance itself never joins the group) and forward one unicast VXLAN copy with the untouched payload to the active reflector.
- [x] When the LAN node receives a relayed datagram from a configured reflector for an active group, it shall transmit the exact original UDP payload once as wire IPv4 UDP multicast onto the appliance VLAN with the configured multicast TTL (default 1).
- [x] The LAN node shall prevent forwarding loops by disabling multicast loopback on its LAN transmit path, dropping any LAN packet originating from its own transmit socket, and dropping any relayed packet bearing its own gateway identity.
- [x] Zero wire-multicast packets shall be emitted onto the WAN or tunnel interface; inner IPv4 packets shall be bounded (default 1350 bytes) so VXLAN datagrams stay at 1400 bytes and do not fragment across VPN or ExpressRoute links, with oversized packets dropped and counted.
- [x] Unicast packets from unconfigured reflector sources, packets from a different cluster, and packets for inactive groups shall be dropped and counted.
- [x] Where the appliance VLAN switch performs IGMP snooping without an active querier, an IGMP querier shall operate on the VLAN (on the switch or host bridge) so the switch preserves the LAN node's group memberships.
- [x] Heartbeat monitoring, active-to-standby reflector failover (default 3 missed 1 s intervals), optional automatic group discovery, live configuration reload, and runtime counter/log controls shall follow the same requirements as cloud gateways.

## Resilience, identity, and scaling guarantees

- [x] If a configured reflector hostname cannot be resolved or is unreachable when a gateway starts, the gateway shall still start, preserve local multicast delivery, and retry DNS resolution on subsequent heartbeat intervals rather than exiting.
- [x] Once a gateway fails over to the standby reflector, it shall stay on that reflector until the standby itself misses the configured consecutive heartbeat limit (default 3) rather than flapping back automatically while the standby is healthy.
- [x] When an already-registered gateway sends a valid heartbeat from a changed source IP address or data port (for example after restarting on a new ephemeral port or a NAT mapping change), the reflector shall immediately update that gateway's return endpoint without waiting for the previous lease to expire.
- [x] During a reflector live configuration reload, changes to its listening address or UDP ports shall log a warning and require a restart rather than dropping active traffic by rebinding sockets mid-flight.
- [x] On Windows, an ICMP Port Unreachable error from an offline or restarting peer or reflector shall never disrupt or terminate subsequent UDP receives on the gateway.
- [x] Automatic gateway identity shall assign a cryptographically random, collision-resistant instance identifier (optionally persisted across restarts) rather than relying solely on the host's IPv4 address, so co-located gateways, host-networked pods on the same node, and remote sites behind NAT with overlapping private IP ranges never collide or overwrite one another at the reflector.
- [x] Heartbeats carrying large group lists (up to 512 or more groups) shall stay under 1400 bytes per UDP packet by splitting across multiple datagrams and being applied atomically by the reflector only once all parts of a heartbeat arrive, preventing fragmentation across ExpressRoute, VPN gateways, and firewalls.
- [x] When a gateway reaches a reflector through a virtual IP or load balancer (such as a Kubernetes Service VIP), the gateway shall still validate and accept legitimate fan-out packets from the backing reflector instance while continuing to reject packets from unrelated hosts.
- [x] A single reflector deployment shall serve Layer-3 virtual-interface gateways, loopback fallback gateways, off-site LAN nodes, and Cilium-mode bridges concurrently within the same group plane, routing traffic accurately between all of them.
- [x] Each gateway role shall allocate memory only for features active in that role so sidecar pods and hosts maintain a minimal baseline memory footprint without reserving unused state for inactive modes.
- [x] Per-packet group lookup and dispatch latency in both gateways and reflectors shall remain constant as the number of active groups scales up to the maximum capacity.
- [x] Under a sustained packet flood on one or more groups, both gateways and reflectors shall continue processing heartbeats, gateway expirations, configuration reloads, and shutdown requests without starvation.
- [x] When a reflector's outbound capacity saturates during high-fanout bursts, packet loss shall be distributed fairly across subscribed gateways over time rather than persistently dropping the same subset of subscribers.
