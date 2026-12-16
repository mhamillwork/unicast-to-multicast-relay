# group-plane

Unicast-underlay UDP group delivery for Azure (AKS + Azure VMs) and off-site
multicast LANs. Written in Linux C (GNU11, zero external libraries).

- Wire multicast (`239.x.x.x`) stays on loopback (`lo`) on cloud VMs and on
  the local L2 segment of an off-site appliance LAN.
- Every cloud NIC, VNet, VPN Gateway, and ExpressRoute link carries unicast
  UDP only.
- One binary (`group-plane`) implements all four host roles: `reflector`,
  `node`, `cloud`, and `lan`.

## Documentation

- `docs/platforms.rst` — Verified vendor and Linux kernel facts (Azure, AWS,
  Cilium, Proxmox).
- `docs/requirements.rst` — System requirements, payload rules, and acceptance
  tests.
- `docs/design.rst` — Architecture, wire protocol (`GPD1`, `GPC1`, `GPM1`),
  loop suppression, and failover rules.
- `docs/operations.rst` — Full build, install, host setup, and runbook for
  every role.
- `docs/group-plane.html` — Engineering drawing (Azure reference).

## Build

Requirements: Linux (kernel >= 4.x), `gcc` (or `clang`), GNU `make`, glibc.
No third-party libraries.

```sh
make all          # builds bin/group-plane and bin/gpctl
make test         # runs unit tests + live Linux end-to-end integration tests
make sanitize     # runs unit + E2E tests under ASan and UBSan
sudo make install # installs binaries to /usr/local/bin
```

Validate any configuration file without starting sockets:

```sh
./bin/group-plane -t -c configs/reflector.conf.example
```

## Where and how the code runs

Run one role per host. Every cluster gets its own `cluster_id` and its own
reflector pair.

| Role | Where it runs | Config example | How it runs |
| --- | --- | --- | --- |
| `reflector` | Two Azure VMs per cluster (active + standby) | `configs/reflector.conf.example` | `systemd`: `group-plane -c /etc/group-plane/reflector.conf` |
| `node` | Every AKS node (DaemonSet, `hostNetwork: true`) | `configs/node-gw.conf.example` | `deploy/k8s/daemonset.yaml` (Cilium carries unicast only) |
| `cloud` | Azure VM (non-K8s) with local `239` apps on `lo` | `configs/cloud-gw.conf.example` | Run `deploy/systemd/azure-vm-mcast-setup.sh eth0`, then `systemd` |
| `lan` | Single Linux host on an off-site appliance VLAN | `configs/lan-gw.conf.example` | `systemd`; set `rp_filter=2` or `0` on `lan_iface` if multi-homed |

See `docs/operations.rst` for step-by-step setup commands, port tables,
firewall/NSG rules, signal handling (`SIGUSR1` stats), and verification tests.
