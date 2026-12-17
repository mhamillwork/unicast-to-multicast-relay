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

### Linux

Requirements: Linux (kernel >= 4.x), `gcc` (or `clang`), GNU `make`, glibc.
No third-party libraries.

```sh
make all          # builds bin/group-plane and bin/gpctl
make test         # runs unit tests + live Linux end-to-end integration tests
make sanitize     # runs unit + E2E tests under ASan and UBSan
sudo make install # installs binaries to /usr/local/bin
```

### Windows (Azure Windows VMs — `cloud` / `lan` / `node` gateway)

Cross-compile from Linux with MinGW-w64 (`mingw-w64` package):

```sh
make windows      # builds bin/group-plane.exe and bin/gpctl.exe
```

Or build natively on Windows from an **x64 Native Tools Command Prompt** (MSVC):

```bat
deploy\windows\build-msvc.bat
```

Validate any configuration file without starting sockets (or override log level with `-l` or `GP_LOG_LEVEL`):

```sh
./bin/group-plane -t -c configs/reflector.conf.example
./bin/group-plane -c configs/cloud-gw.conf.example -l debug
```

Log levels: `off`, `error`, `warn`, `info` (default), `debug` (heartbeats/drops), `trace` (per-packet data path). Precedence: `-l` > `GP_LOG_LEVEL` > `log_level` in config. On Linux, send `SIGUSR2` to cycle levels at runtime without restarting.

## Where and how the code runs

Run one role per host. Every cluster gets its own `cluster_id` and its own
reflector pair.

| Role | Where it runs | Config example | How it runs |
| --- | --- | --- | --- |
| `reflector` | Two Azure Linux VMs per cluster (active + standby) | `configs/reflector.conf.example` | `systemd`: `group-plane -c /etc/group-plane/reflector.conf` |
| `cloud` (AKS Pod sidecar) | Sidecar container in each multicast AKS pod (no DaemonSet, no `hostNetwork`) | `deploy/k8s/pod-sidecar.yaml` | `initContainer` routes `239.0.0.0/8` to pod `lo`; sidecar bridges pod `lo` to reflector via Cilium unicast |
| `cloud` (Linux VM) | Azure Linux VM with local `239` apps on `lo` | `configs/cloud-gw.conf.example` | Run `deploy/systemd/azure-vm-mcast-setup.sh eth0`, then `systemd` |
| `cloud` (Windows VM) | Azure Windows VM with local `239` apps on KM-TEST Loopback Adapter | `configs/cloud-gw-win.conf.example` | Run `deploy/windows/azure-vm-mcast-setup.ps1 -InstallService` (Windows Service) |
| `lan` | Single Linux (or Windows) host on an off-site appliance VLAN | `configs/lan-gw.conf.example` | `systemd` (or Windows Service); set `rp_filter=2` or `0` on `lan_iface` if multi-homed |
| `node` *(optional)* | Dedicated unicast aggregator host for unicast-native clients | `configs/node-gw.conf.example` | Optional mode for apps that speak unicast + `GPM1` directly |

See `docs/operations.rst` for step-by-step setup commands, port tables,
firewall/NSG rules, signal handling (`SIGUSR1` stats), and verification tests.
