### `shall` document. This software shall ...

## Kube sidecar

- [x] Each multicast-enabled Kubernetes pod shall run a sidecar container in the application container's shared network namespace, without requiring host networking, a per-node DaemonSet, or CNI multicast support.
- [x] Before the application container starts, the pod's loopback interface shall be enabled for multicast and routed for `239.0.0.0/8` so application multicast traffic remains inside the pod and never leaks onto the cluster network.
- [x] When an unmodified application in the pod transmits an IPv4 UDP multicast datagram, the sidecar shall capture it from the pod loopback interface and forward one unicast UDP copy, with the application payload unchanged, to the cluster's active reflector.
- [x] When the sidecar receives a relayed datagram from a configured reflector for a group active in that pod, it shall deliver the exact original UDP payload once as IPv4 UDP multicast on the pod loopback interface.
- [x] A datagram injected onto pod loopback by the sidecar shall never be re-captured and re-forwarded back to the reflector, and a relayed datagram originally sent by the same pod shall never be re-delivered locally.
- [x] Each pod replica shall automatically obtain a unique gateway identity (such as from its pod IP) without requiring manual per-pod ID configuration.
- [x] When an application container joins or leaves a non-link-local multicast group (outside `224.0.0.0/24`), the sidecar shall detect the change automatically and update its reflector subscriptions without restarting the pod or application.
- [x] When no container in the pod is listening on a configured group, the sidecar shall support suppressing that group's subscription so the reflector does not forward unused traffic to the pod.
- [x] Any datagram whose payload exceeds the maximum permitted size (default 1350 bytes, configurable up to 65,000 bytes) shall be dropped and counted rather than fragmented or forwarded.
- [x] Any unicast packet arriving from an address or port other than the configured active or standby reflector, carrying a different cluster identity, or targeting a group not active in the pod shall be dropped and counted.
- [x] The sidecar shall send periodic heartbeats (default every 1 s) to the active reflector; if consecutive heartbeats go unacknowledged (default 3), it shall fail over to the standby reflector and immediately register all active groups.
- [x] If no standby reflector is configured and heartbeats time out, the sidecar shall re-resolve the active reflector's address and retry registration.
- [x] If the pod loopback interface is unavailable or lacks an IPv4 address at startup, the sidecar shall exit with an error rather than silently dropping traffic.
- [x] Configuration changes (groups, reflectors, limits) shall be reloadable without restarting the sidecar; an invalid reload shall be rejected while preserving the active configuration.
- [x] Packet counts, drop counts, and logging verbosity shall be inspectable and adjustable at runtime, and termination signals shall flush final counters before exit.

## VM systemd

- [x] On each cloud VM hosting unmodified IPv4 UDP multicast applications, the relay shall run as a systemd-managed service that starts automatically once host networking is online.
- [x] Before starting the relay process, systemd shall validate the configuration and prevent startup on any invalid configuration; if the relay exits unexpectedly, systemd shall automatically restart it within 1 second.
- [x] The VM shall route `239.0.0.0/8` to its local loopback interface and block outbound `239.0.0.0/8` on its cloud NIC so zero multicast packets ever leave the VM onto the cloud network.
- [x] If the loopback interface is down or has no IPv4 address at startup, the service shall fail fast with an error.
- [x] When a local process on the VM transmits a `239.x.x.x` UDP datagram, other processes on the same VM shall receive it locally regardless of reflector reachability, and the service shall forward one unicast UDP copy with the untouched payload to the cluster's active reflector.
- [x] When the service receives a relayed datagram from a configured reflector for a group active on the VM, it shall inject the exact original UDP payload once as IPv4 UDP multicast on loopback so all local listeners receive it.
- [x] Datagrams injected onto loopback by the service shall never be re-forwarded to the reflector, and datagrams originating from the same VM shall never be re-delivered locally.
- [x] The service shall support static group lists, automatic discovery of local multicast listeners (excluding `224.0.0.0/24`), and suppression of idle group advertisements when no local process is listening.
- [x] Oversized payloads (default >1350 bytes), packets from unconfigured reflector addresses, and packets bearing a mismatched cluster identity shall be dropped and counted.
- [x] On consecutive missed heartbeat acknowledgements (default 3 at 1 s intervals), the service shall fail over to the standby reflector and immediately re-register its active groups; with no standby configured, it shall re-resolve the active reflector address.
- [x] Live configuration reload, runtime log-level changes, counter reporting, and graceful shutdown shall be supported without interrupting local applications.

## Reflector

- [x] The reflector shall run as a standalone unicast UDP relay deployed as an active/standby pair per cluster, requiring no L2 failover mechanism (such as VRRP) and sharing no state between active and standby instances.
- [x] When a gateway sends a valid heartbeat, the reflector shall record the gateway's return IP from the packet's network source address and its data port from the registration message, update that gateway's subscribed groups, and return an acknowledgement.
- [x] The reflector shall maintain live group memberships keyed by cluster, multicast IP, and UDP port, supporting at least 4096 concurrent gateways and 512 groups per gateway.
- [x] When a gateway's heartbeat omits a previously subscribed group, the reflector shall immediately stop forwarding that group to that gateway.
- [x] When a gateway fails to send a valid heartbeat within the expiry window (default 3 missed 1 s intervals), the reflector shall expire the gateway and remove all of its group subscriptions.
- [x] When a valid data datagram arrives, the reflector shall forward one unicast UDP copy with the application payload untouched to every other currently subscribed gateway in the same cluster and group, excluding the sending gateway.
- [x] The reflector shall not buffer or cache payloads, shall not rewrite application payloads, and shall forward traffic from a sender even if that sender is not itself subscribed to the group.
- [x] When a valid data datagram arrives for a group with no other active subscribers, the reflector shall discard it.
- [x] Cluster isolation shall be strictly enforced: a single-cluster reflector shall drop all heartbeats and data from any other cluster, and a multi-cluster reflector shall never forward traffic across clusters even when two clusters use the same multicast IP and UDP port.
- [x] Malformed packets, invalid or zero identifiers, and payloads exceeding the maximum size (default 1350 bytes) shall be dropped and counted; invalid heartbeats or heartbeats arriving when the gateway table is full shall be dropped without acknowledgement.
- [x] A standby reflector shall hold no subscriptions until gateways fail over to it, at which point one heartbeat from each gateway shall populate its forwarding table within one round-trip.
- [x] Configuration reloads shall apply updated cluster policy, payload limits, heartbeat timeouts, and log level without restarting (immediately evicting gateways from disallowed clusters if restricted to a single cluster), while rejecting invalid configs without disrupting active traffic.
- [x] Packet/drop counters, runtime log-level changes, and graceful shutdown with a counter summary shall be supported.

## Off-site LAN node

- [x] A single Linux host attached to an off-site appliance L2 VLAN shall bridge unmodified wire-multicast appliances on that VLAN to the cluster reflector using unicast UDP only across the WAN, VPN, or ExpressRoute link.
- [x] Exactly one LAN node shall serve a given appliance VLAN and cluster; running a second LAN node on the same VLAN is prohibited because it creates a forwarding loop through the reflector.
- [x] At startup, the LAN node shall verify that its appliance-facing interface exists, is up, has an IPv4 address, and supports multicast, and shall exit with an error if any check fails.
- [x] On a multi-homed host with separate LAN and WAN interfaces, loose or disabled reverse-path filtering shall be configured on the LAN interface so inbound multicast packets from appliances are not dropped by the host OS.
- [x] When an off-site appliance transmits an IPv4 UDP multicast datagram on its VLAN, the LAN node shall receive it via standard IGMP membership (even if the appliance itself never joins the group) and forward one unicast UDP copy with the untouched payload to the active reflector.
- [x] When the LAN node receives a relayed datagram from a configured reflector for an active group, it shall transmit the exact original UDP payload once as wire IPv4 UDP multicast onto the appliance VLAN with the configured multicast TTL (default 1).
- [x] The LAN node shall prevent forwarding loops by disabling multicast loopback on its LAN transmit path, dropping any LAN packet originating from its own transmit socket, and dropping any relayed packet bearing its own gateway identity.
- [x] Zero wire-multicast packets shall be emitted onto the WAN or tunnel interface; unicast payloads shall be bounded (default 1350 bytes) so framed datagrams do not fragment across VPN or ExpressRoute links, with oversized packets dropped and counted.
- [x] Unicast packets from unconfigured reflector sources, packets from a different cluster, and packets for inactive groups shall be dropped and counted.
- [x] Where the appliance VLAN switch performs IGMP snooping without an active querier, an IGMP querier shall operate on the VLAN (on the switch or host bridge) so the switch preserves the LAN node's group memberships.
- [x] Heartbeat monitoring, active-to-standby reflector failover (default 3 missed 1 s intervals), optional automatic group discovery, live configuration reload, and runtime counter/log controls shall follow the same requirements as cloud gateways.

## Layer-3 virtual multicast interface

- [x] On a host or pod operating in Layer-3 mode, the system shall present a non-loopback virtual network interface that advertises multicast capability so unmodified applications and frameworks that skip loopback interfaces (such as DDS, JGroups, Hazelcast, and .NET) discover and use it automatically.
- [x] In Layer-3 mode, the relay shall intercept and deliver IPv4 multicast packets without claiming any application UDP ports, so applications that require exclusive port ownership or load-balanced port sharing never suffer port conflicts or split delivery.
- [x] Multiple multicast groups sharing the same UDP port (such as `239.10.0.1:5000` and `239.10.0.2:5000`) shall remain strictly isolated with zero cross-group leakage or duplicate forwarding on both Linux and Windows.
- [x] All non-link-local IPv4 multicast traffic (`224.0.1.0` through `239.255.255.255`) shall be routed to the virtual multicast interface and blocked outbound on the cloud NIC, while link-local control multicast (`224.0.0.0/24`, such as IGMP and mDNS) shall remain on the default network interface.
- [x] When a Layer-3 multicast packet is delivered to a receiving host or pod, its original source IPv4 address and UDP ports shall be preserved so receiving applications observe the true remote sender, can send unicast replies directly to it, and can filter traffic using Source-Specific Multicast (SSM).
- [x] The virtual multicast interface MTU shall default to 1350 bytes so outbound application datagrams larger than 1350 bytes (up to 64 KiB) are fragmented by the sending OS before relay, carried unfragmented across the unicast underlay in packets under 1400 bytes, and transparently reassembled by the receiving OS.
- [x] When any local application joins or leaves a non-link-local multicast group on the virtual interface—whether bound to a specific group address or a wildcard address—the relay shall detect IGMPv2 and IGMPv3 joins immediately, process explicit leaves, periodically query local membership (default every 10 s), and expire unrefreshed groups after two missed query intervals plus 2 seconds.
- [x] IGMP control traffic and link-local multicast (`224.0.0.0/24`) on the virtual interface shall be handled locally and never forwarded across the unicast underlay; non-IPv4 packets (such as IPv6 multicast) shall be discarded cleanly without disrupting IPv4 forwarding.
- [x] When a local application transmits to a multicast group without joining it or opening a receive socket, its packets shall still be captured from the virtual interface and forwarded to subscribed remote peers without requiring static group configuration.
- [x] When multiple applications on the same host or pod share a group on the virtual interface, local delivery between them shall succeed regardless of reflector reachability; packets delivered from remote peers shall never loop back to the reflector, and packets sent locally shall never be re-delivered from the reflector.
- [x] On Linux hosts and pods in Layer-3 mode, reverse-path filtering on the virtual interface shall be loose or disabled so delivered packets carrying remote peer source IPs are not dropped by the OS; if strict filtering is active at startup, the relay shall surface an explicit warning or startup failure.
- [x] In Kubernetes, Layer-3 sidecar pods shall access `/dev/net/tun` with `CAP_NET_ADMIN` (via a TUN device plugin such as `squat.ai/tun` when running non-privileged, or `privileged: true` on cgroups v2 runtimes when using bare `hostPath`); loopback-based delivery shall remain available as a fallback in environments that forbid virtual interfaces.
- [x] On Windows VMs in Layer-3 mode, the relay shall provision the virtual multicast adapter, its address, MTU, and non-link-local multicast routes automatically, provide the same zero-configuration IGMPv2/v3 group discovery as Linux, and support live configuration reload through the Windows service manager.
- [x] In loopback fallback mode, configuring automatic discovery with no static groups on a platform that does not support it (such as Windows) shall fail validation at startup rather than silently running with zero groups, and any runtime inability to inspect local group memberships shall log a visible error rather than failing silently.

## Resilience, identity, and scaling guarantees

- [x] If a configured reflector hostname cannot be resolved or is unreachable when a gateway starts, the gateway shall still start, preserve local multicast delivery, and retry DNS resolution on subsequent heartbeat intervals rather than exiting.
- [x] Once a gateway fails over to the standby reflector, it shall stay on that reflector until the standby itself misses the configured consecutive heartbeat limit (default 3) rather than flapping back automatically while the standby is healthy.
- [x] When an already-registered gateway sends a valid heartbeat from a changed source IP address or data port (for example after restarting on a new ephemeral port or a NAT mapping change), the reflector shall immediately update that gateway's return endpoint without waiting for the previous lease to expire.
- [x] During a reflector live configuration reload, changes to its listening address or UDP ports shall log a warning and require a restart rather than dropping active traffic by rebinding sockets mid-flight.
- [x] On Windows, an ICMP Port Unreachable error from an offline or restarting peer or reflector shall never disrupt or terminate subsequent UDP receives on the gateway.
- [x] Automatic gateway identity shall assign a cryptographically random, collision-resistant instance identifier (optionally persisted across restarts) rather than relying solely on the host's IPv4 address, so co-located gateways, host-networked pods on the same node, and remote sites behind NAT with overlapping private IP ranges never collide or overwrite one another at the reflector.
- [x] Heartbeats carrying large group lists (up to 512 or more groups) shall stay under 1400 bytes per UDP packet by splitting across multiple datagrams and being applied atomically by the reflector only once all parts of a heartbeat arrive, preventing fragmentation across ExpressRoute, VPN gateways, and firewalls.
- [x] When a gateway reaches a reflector through a virtual IP or load balancer (such as a Kubernetes Service VIP), the gateway shall still validate and accept legitimate fan-out packets from the backing reflector instance while continuing to reject packets from unrelated hosts.
- [ ] A single reflector deployment shall serve Layer-3 virtual-interface gateways and loopback fallback gateways concurrently within the same cluster, routing traffic accurately between both types of gateways.
- [x] Each gateway role shall allocate memory only for features active in that role so sidecar pods and hosts maintain a minimal baseline memory footprint without reserving unused state for inactive modes.
- [x] Per-packet group lookup and dispatch latency in both gateways and reflectors shall remain constant as the number of active groups scales up to the maximum capacity.
- [x] Under a sustained packet flood on one or more groups, both gateways and reflectors shall continue processing heartbeats, gateway expirations, configuration reloads, and shutdown requests without starvation.
- [x] When a reflector's outbound capacity saturates during high-fanout bursts, packet loss shall be distributed fairly across subscribed gateways over time rather than persistently dropping the same subset of subscribers.
