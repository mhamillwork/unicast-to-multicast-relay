# group-plane tests

Daily gate on a Linux machine with Docker:

```sh
make test
```

That runs unit tests, a decoder fuzzer, isolated cloud-gateway checks, a Docker role matrix (`tun`, `cloud`, `lan`, `bridge`) with an underlay capture, and memory/CPU/scale/flood checks.

| Target | What it proves |
| --- | --- |
| `make test-unit` | VXLAN/GPC2 codecs, config, IGMP, snooper tables, inject |
| `make test-fuzz` | Decoders survive mutated and random inputs |
| `make test-local` | Cloud pair, isolation, reload, reflector failover |
| `make test-matrix` | All four gateway roles exchange payloads; underlay capture is VXLAN VNI=`cluster_id` plus GPC2; 8KiB tun-to-tun; malformed frames increment `drop_frame` |
| `make test-perf` | Isolated Docker RSS, 64 groups, 16 gateways, flood does not starve heartbeats |
| `make sanitize` | Unit, fuzz, and local tests under ASan/UBSan |
| `make coverage` | gcov report for `src/` after unit tests |
| `make test-cilium` | Cilium 1.20 kind cluster, snooper-only, in-cluster multicast, bridge failover |
| `make test-sidecar` | Helm inject of default `tun` sidecars and replacement replicas |
| `make test-qemu` | Three Ubuntu VMs, systemd `gp0`, leak counter, reboot |
| `make test-windows` | Windows service acceptance script (run on the guest) |
| `make test-azure` | Azure VM payload and NIC capture; needs `AZURE_VM0` and `AZURE_VM1` |

Data frames are unicast VXLAN. Membership stays GPC2. `cluster_id` is the VXLAN VNI.
