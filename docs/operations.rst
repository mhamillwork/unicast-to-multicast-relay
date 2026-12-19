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

   make all          # produces bin/group-plane, bin/gpctl, bin/mcast-dummy-driver
   make test         # runs unit tests (proto, config, log, igmp) + tests/test_e2e.sh
   make test-tun     # runs multi-container Linux L3 TUN E2E suite (tests/test_tun_e2e.sh)
   make test-qemu    # runs rootless 3-VM QEMU/KVM E2E suite (tests/qemu/test-qemu-vm.sh --mode tun|cloud|all)
   make sanitize     # runs unit + E2E tests under AddressSanitizer + UBSan
   make clean        # removes build/, build-win/, and bin/

Install onto a Linux VM
-----------------------

::

   sudo make install
   # installs /usr/local/bin/group-plane and /usr/local/bin/gpctl

Build the AKS container image
-----------------------------

::

   docker build -f deploy/k8s/Dockerfile -t group-plane:1.0.0 .

Build for Windows (Azure Windows VMs)
-------------------------------------

Cross-compile from Linux with ``mingw-w64``:

::

   make windows      # produces bin/group-plane.exe and bin/gpctl.exe

Or build natively on Windows from an **x64 Native Tools Command Prompt**
(MSVC):

::

   deploy\windows\build-msvc.bat

Both link only standard Windows libraries (``ws2_32``, ``advapi32``,
and ``iphlpapi``). In ``role = tun``, ``wintun.dll`` is loaded
dynamically at runtime from the directory containing
``group-plane.exe`` (no WDK build dependency).

Binaries
========

``bin/group-plane``
   Main daemon. Runs one role per process as set in its config file:
   ``reflector``, ``tun``, ``cloud``, ``lan``, or ``node``.

   Flags:

   - ``-c <path>`` — configuration file (required)
   - ``-l <level>`` — log level: ``off`` | ``error`` | ``warn`` |
     ``info`` | ``debug`` | ``trace`` (overrides ``GP_LOG_LEVEL`` env
     and config ``log_level``)
   - ``-t`` — validate configuration and exit
   - ``-v`` — print version and exit

   Environment:

   - ``GP_LOG_LEVEL`` — overrides config ``log_level`` (overridden by
     ``-l``); handy for Kubernetes sidecars without editing ConfigMaps

   Signals (Linux):

   - ``SIGINT`` / ``SIGTERM`` — log final counters and exit cleanly
   - ``SIGHUP`` — live-reload configuration without restarting (invalid
     reloads are rejected while keeping the active config; in ``tun``
     mode ``gp0`` is kept up without disruption)
   - ``SIGUSR1`` — log live packet, loop-drop, rejection, and failover
     counters to stderr/journald without interrupting forwarding
   - ``SIGUSR2`` — cycle runtime log level
     (``info -> debug -> trace -> warn -> error -> info``) without
     restarting

   Windows Service control:

   - ``SERVICE_CONTROL_PARAMCHANGE`` — live-reload configuration without
     restarting the Windows Service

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

2. Layer-3 TUN / Wintun gateway (PRIMARY for Linux VMs, Windows VMs, and K8s pods)
----------------------------------------------------------------------------------

**Where:** Preferred mode everywhere ``/dev/net/tun`` (Linux) or
``wintun.dll`` (Windows) is available. Presents a non-loopback
multicast virtual NIC (``gp0``, MTU ``1350``), routes all
non-link-local multicast (``224.0.1.0``–``239.255.255.255``) to
``gp0``, preserves real remote ``src_ip:src_port``, fragments/reassembles
jumbo UDP datagrams automatically, and discovers local listeners via a
built-in IGMPv2/v3 querier/snooper with zero static ``group =`` lines.

- **Linux VM:** Run ``sudo deploy/systemd/azure-vm-tun-setup.sh eth0``,
  copy ``configs/tun-gw.conf.example`` to ``/etc/group-plane/tun.conf``,
  and start ``sudo systemctl enable --now group-plane@tun``.
- **Windows VM:** Place ``group-plane.exe`` and signed ``wintun.dll`` in
  ``C:\Program Files\group-plane\``, copy ``configs/tun-gw.conf.example``
  to ``C:\ProgramData\group-plane\tun.conf``, and run
  ``.\deploy\windows\azure-vm-tun-setup.ps1 -InstallService``.
- **Kubernetes pod sidecar (Helm / ``helmfile`` or standalone YAML):**
  Deploy the ``deploy/k8s/charts/group-plane/`` Helm chart (replicates
  the shared ``group-plane-config`` ``ConfigMap`` across
  ``targetNamespaces``; ``reflector.enabled=false`` by default for
  external VM reflectors, or ``true`` for K8s-only/dev clusters). Attach
  the K8s >= 1.29 native sidecar (``initContainers`` +
  ``restartPolicy: Always`` + ``gp0`` ``startupProbe``) to existing app
  charts either via ``helmfile`` ``strategicMergePatches``
  (``deploy/k8s/helmfile/patches/tun-native-sidecar.yaml``) or the
  ``deploy/k8s/charts/group-plane-sidecar/`` Helm library chart. See
  ``deploy/k8s/helmfile/helmfile.yaml.example`` and standalone
  ``deploy/k8s/pod-sidecar-tun.yaml``. Verified by
  ``bash tests/k8s/test-kind-helm.sh`` and
  ``bash tests/k8s/test-kind-tun.sh``.

2b. AKS Pod sidecar (cloud mode — L4 loopback fallback)
-------------------------------------------------------

**Where:** Sidecar container inside each AKS pod that needs multicast.
No DaemonSet, no ``hostNetwork``, no Cilium multicast setting. Every
multicast pod runs the same ``cloud`` mode as an Azure VM.

**How it works inside the pod:**

1. An ``initContainer`` (with ``NET_ADMIN``) runs once before the app
   starts: ``ip link set lo multicast on && ip route replace
   239.0.0.0/8 dev lo`` inside the pod's network namespace.
2. The ``group-plane`` sidecar starts in ``role = cloud`` on that
   shared pod ``lo``, derives a unique 32-bit ``gateway_id`` from
   ``status.podIP``, and talks unicast UDP (ports ``7000``/``7001``)
   over Cilium to the cluster reflector VM.
3. The application container runs unmodified using standard
   ``239.x.x.x`` multicast sockets.

**Deploy:**

Edit ``deploy/k8s/pod-sidecar.yaml`` with your image, ``cluster_id``,
reflector IPs, groups, and application container, then apply:

::

   kubectl create namespace group-plane
   kubectl apply -f deploy/k8s/pod-sidecar.yaml

*(The binary also retains optional ``node`` mode for unicast-native
apps speaking ``GPM1`` directly; see ``configs/node-gw.conf.example``.)*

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

3b. Cloud gateway (Azure Windows VM)
------------------------------------

**Where:** Any Azure Windows VM running applications that bind/send
``239.x.x.x`` multicast sockets. Reflectors remain on Linux Azure VMs;
the Windows binary implements the same ``GPD2``/``GPD3``/``GPC2`` wire protocol.

**Why KM-TEST Loopback Adapter instead of 127.0.0.1:** Windows apps
joining on ``INADDR_ANY`` pick the default interface (the Azure NIC),
not ``127.0.0.1``, and Winsock fails ``sendto(239)`` on ``127.0.0.1``
with ``WSAENETUNREACH`` unless joined first. Assigning a dedicated
``/32`` IP (e.g., ``198.18.0.1``) on the built-in **Microsoft KM-TEST
Loopback Adapter** and routing ``239.0.0.0/8`` to it keeps all ``239``
traffic local on the Windows VM.

**Install and start (Admin PowerShell):**

1. Copy ``bin\group-plane.exe`` and ``bin\gpctl.exe`` to
   ``C:\Program Files\group-plane\``.
2. Copy ``configs\cloud-gw-win.conf.example`` to
   ``C:\ProgramData\group-plane\cloud.conf`` and set a unique
   ``gateway_id``, ``cluster_id``, ``mcast_addr`` (default
   ``198.18.0.1``), reflector IPs, and groups.
3. Ensure the **Microsoft KM-TEST Loopback Adapter** is installed, then
   run:

::

   .\deploy\windows\azure-vm-mcast-setup.ps1 -LoopbackIP 198.18.0.1 -InstallService

That script assigns ``198.18.0.1/32`` to the loopback adapter, adds a
persistent route for ``239.0.0.0/8``, adds a Windows Firewall outbound
block rule for ``239.0.0.0/8`` on the Azure NIC, validates the config,
and registers/starts ``GroupPlane`` as a native Windows Service
(``--service``).

4. LAN gateway (Off-site Linux host on appliance VLAN)
------------------------------------------------------

**Where:** Exactly **one** Linux host attached to the off-site
appliance's L2 VLAN and able to reach the Azure reflectors by unicast
over VPN Gateway or ExpressRoute. Running two ``lan`` gateways on the
same VLAN loops the group. Suggested machines and NIC layout are in
``edge-device/hardware.rst``.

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

- ``role`` — ``reflector`` | ``tun`` | ``cloud`` | ``lan`` | ``node``
  (required)
- ``cluster_id`` — nonzero 32-bit integer isolation key, or ``any`` on
  reflectors to isolate multiple clusters by ID (required)
- ``gateway_id`` — nonzero 32-bit integer or ``auto`` (CSPRNG random ID,
  required for ``tun``, ``cloud``, ``lan``, ``node``)
- ``gateway_id_file`` — optional file path to persist ``gateway_id = auto``
  across restarts (e.g. ``/var/lib/group-plane/gateway_id``)
- ``bind_addr`` — IPv4 bind address (default ``0.0.0.0``)
- ``data_port`` — UDP port for inter-gateway ``GPD2``/``GPD3`` frames
  (default ``7000``)
- ``ctrl_port`` — UDP port for chunked ``GPC2`` heartbeats (default
  ``7001``)
- ``member_ctrl_port`` — UDP port for ``GPM1`` pod join/leave in ``node``
  mode (default ``7002``)
- ``reflector_active`` — ``<host_or_ip>`` or
  ``<host_or_ip>:<data_port>:<ctrl_port>``
- ``reflector_standby`` — ``<host_or_ip>`` or
  ``<host_or_ip>:<data_port>:<ctrl_port>``
- ``tun_iface`` — Layer-3 virtual interface name in ``tun`` mode
  (default ``gp0``, must not be ``lo``)
- ``tun_addr`` — ``auto`` (primary outbound IPv4 ``/32``) or explicit
  IPv4 address for ``gp0`` in ``tun`` mode
- ``igmp_query_ms`` — IGMPv2 General Query interval on ``gp0`` in ms
  (default ``10000``, range ``1000..300000``)
- ``lan_iface`` — appliance LAN interface name (Linux ``lan`` mode;
  forbidden for ``cloud``)
- ``mcast_addr`` — local IPv4 address for L4 multicast bind/join
  (Windows ``cloud`` KM-TEST Loopback Adapter IP e.g. ``198.18.0.1``, or
  Windows ``lan`` NIC IP)
- ``lan_ttl`` — multicast IP TTL on ``lan_iface`` (default ``1``)
- ``auto_discover`` — ``true`` | ``false`` (Linux L4 ``cloud``/``lan``
  ``/proc/net/{igmp,udp}`` discovery; not supported in Windows L4 mode)
- ``advertise_active_only`` — ``true`` | ``false`` (Linux L4 ``cloud``
  suppression of idle groups with no local listener)
- ``max_payload`` — max raw UDP payload (L4) or ``gp0`` MTU (L3) in
  bytes (default ``1350`` for ExpressRoute non-fragmentation; max
  ``65000``)
- ``hb_interval_ms`` — heartbeat interval in ms (default ``1000``)
- ``hb_miss_limit`` — missed intervals before timeout/failover (default ``3``)
- ``log_level`` — ``off`` | ``error`` | ``warn`` | ``info`` | ``debug`` |
  ``trace`` (default ``info``; overridden by ``GP_LOG_LEVEL`` and ``-l``)
- ``group`` — ``<name> <udp_port> <mcast_addr>`` (repeatable, up to 512;
  not needed in ``tun`` mode)
- ``static_member`` — ``<group_port> <ip>:<port>`` (``node`` mode only)

Verification
============

Validate every shipped example config:

::

   ./bin/group-plane -t -c configs/reflector.conf.example
   ./bin/group-plane -t -c configs/tun-gw.conf.example
   ./bin/group-plane -t -c configs/cloud-gw.conf.example
   ./bin/group-plane -t -c configs/cloud-gw-win.conf.example
   ./bin/group-plane -t -c configs/lan-gw.conf.example
   ./bin/group-plane -t -c configs/node-gw.conf.example

Dump live counters on any running instance:

::

   sudo kill -USR1 $(pidof group-plane)
   journalctl -u group-plane@reflector -n 20
