# group-plane

Unicast-underlay IPv4 UDP multicast relay for Kubernetes (AKS), cloud VMs (Linux and Windows), and off-site multicast LANs. Written in GNU11 C with zero external dependencies.

- Unmodified applications keep speaking standard IPv4 UDP multicast locally — via a Layer-3 virtual multicast interface (`role = tun`, Linux TUN / Windows Wintun) with zero static group configuration, or via Layer-4 loopback fallback (`role = cloud`) in restricted pods/VMs, or on an off-site L2 VLAN (`role = lan`).
- Every cloud NIC, VNet, VPN Gateway, and ExpressRoute link carries unicast UDP only.
- One binary (`group-plane`) covers all roles: `reflector`, `tun`, `cloud`, `lan`, and optional `node`.

> **Start here:** Read **[`SHALL.md`](SHALL.md)** — the behavioral requirements, edge cases, and implementation status (`[x]` / `[ ]`) for the entire system.

## Documentation

- **[`SHALL.md`](SHALL.md)** *(primary spec)* — Behavioral requirements and edge-case guarantees for the Kube sidecar, VM systemd service, reflector, off-site LAN node, Layer-3 virtual interface (`tun`), and scaling/resilience behavior.
- [`docs/operations.rst`](docs/operations.rst) — Build, install, host setup, firewall/NSG ports, signals, and runbooks.
- [`docs/design.rst`](docs/design.rst) — Architecture, wire framing (`GPD3`/`GPD2`/`GPC2`), IGMPv2/v3 discovery, loop suppression, and reflector failover.
- [`docs/platforms.rst`](docs/platforms.rst) — Verified Azure, AWS, Cilium, and Linux kernel/bridge facts.
- [`docs/requirements.rst`](docs/requirements.rst) — Payload rules, performance model, and acceptance tests.
- [`docs/edge-device/hardware.rst`](docs/edge-device/hardware.rst) — Off-site LAN gateway hardware sizing, NIC layout, and server recommendations.
- [`docs/group-plane.html`](docs/group-plane.html) — Reference architecture drawing.

## Where It Runs

Run one role per host or pod. Each cluster uses its own `cluster_id` and active/standby reflector pair (or a shared `cluster_id = any` reflector isolating clusters by ID).

| Component | Deployment | Starting Point |
| --- | --- | --- |
| **L3 Virtual NIC (`tun`) — Primary** | Linux VMs (`/dev/net/tun`), Windows VMs (`wintun.dll`), and K8s native sidecar pods (Helm + `helmfile`) — zero static groups, real remote `src_ip:src_port`, jumbo UDP fragmentation | [`configs/tun-gw.conf.example`](configs/tun-gw.conf.example), [`deploy/k8s/charts/group-plane/`](deploy/k8s/charts/group-plane/), [`deploy/k8s/helmfile/helmfile.yaml.example`](deploy/k8s/helmfile/helmfile.yaml.example), [`deploy/k8s/pod-sidecar-tun.yaml`](deploy/k8s/pod-sidecar-tun.yaml) |
| **L4 Loopback (`cloud`) — Fallback** | Restricted K8s sidecar pods or VMs without `/dev/net/tun` or `wintun.dll` (`lo` on Linux, KM-TEST Loopback on Windows) | [`deploy/k8s/pod-sidecar.yaml`](deploy/k8s/pod-sidecar.yaml), [`configs/cloud-gw.conf.example`](configs/cloud-gw.conf.example), [`configs/cloud-gw-win.conf.example`](configs/cloud-gw-win.conf.example) |
| **Reflector** (`reflector`) | Active + standby Linux VMs (or K8s `ClusterIP` Service) per cluster | [`configs/reflector.conf.example`](configs/reflector.conf.example) |
| **Off-site LAN node** (`lan`) | Single Linux host on the appliance L2 VLAN bridging wire `239` to the reflector | [`configs/lan-gw.conf.example`](configs/lan-gw.conf.example) |

*(Optional `node` mode is available in [`configs/node-gw.conf.example`](configs/node-gw.conf.example) for unicast-native clients speaking `GPM1`.)*

## Build & Test

### Linux

Requires Linux (kernel >= 4.x), `gcc` or `clang`, GNU `make`, and glibc.

```sh
make all                         # builds bin/group-plane, bin/gpctl, bin/mcast-dummy-driver
make test                        # unit tests (proto, config, log, igmp) + L4 E2E tests
make sanitize                    # unit + L4 E2E tests under ASan + UBSan
make test-tun                    # multi-container Linux L3 TUN E2E suite (Docker + /dev/net/tun)
make test-qemu                   # rootless 3-VM QEMU/KVM E2E suite (systemd, nftables, SIGHUP, reboot; --mode tun|cloud|all)
bash tests/k8s/test-kind-tun.sh  # 2-worker kind Kubernetes L3 TUN + ClusterIP Service test
bash tests/k8s/test-kind-helm.sh # 2-worker kind Helm charts + native sidecar cross-namespace test
sudo make install                # installs group-plane and gpctl to /usr/local/bin
```

### Windows

Cross-compile from Linux with `mingw-w64`, or build natively with MSVC:

```sh
make windows                   # Linux cross-compile -> bin/*.exe
deploy\windows\build-msvc.bat  # Windows x64 Native Tools Command Prompt
```

For Windows `role = tun`, place the signed x64 `wintun.dll` beside `group-plane.exe` (loaded dynamically at runtime; zero WDK compile dependency).

### Run & Inspect

```sh
./bin/group-plane -t -c configs/reflector.conf.example    # validate config only
./bin/group-plane -c configs/tun-gw.conf.example -l debug # override log level
```

Log levels (`off`, `error`, `warn`, `info`, `debug`, `trace`) resolve in order: `-l` > `GP_LOG_LEVEL` > config `log_level`. On Linux: `SIGHUP` reloads config live, `SIGUSR1` logs packet/drop counters, and `SIGUSR2` cycles log level at runtime. On Windows Service deployments, `SERVICE_CONTROL_PARAMCHANGE` triggers live config reload.
