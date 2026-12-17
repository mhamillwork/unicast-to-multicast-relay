# Group Plane Test Labs — Terraform (Azure & Local Proxmox)

Two matching Terraform stacks that launch:

1. **Reflector VM** (Linux, `role = reflector`, optional standby VM for failover).
2. **Dummy Linux VM** (`role = cloud` on `lo`, `nftables` drop for outbound `239.0.0.0/8` on the NIC, plus `mcast-dummy-driver` sending/receiving `239.1.1.10:5000`).
3. **Dummy Windows VM** (`role = cloud` on Microsoft KM-TEST Loopback Adapter `198.18.0.1`, Windows Firewall drop for outbound `239.0.0.0/8` on the NIC, plus `mcast-dummy-driver.exe`).

Set `dummy_os = "linux"`, `"windows"`, or `"both"` (default `"both"`).

On Proxmox, the `nftables` and Windows Firewall rules intentionally block `239.0.0.0/8` on the bridge NIC (`vmbr0`) so the Proxmox lab enforces the exact same unicast-only underlay as Azure.

---

## Prebuilt Windows binaries (when deploying Windows)

Linux VMs automatically build `group-plane` and `mcast-dummy-driver` from `repo_url` when `artifact_base_url = ""`.

For Windows VMs, build `group-plane.exe` and `mcast-dummy-driver.exe` once (`make windows` on Linux with `mingw-w64`, or `deploy\windows\build-msvc.bat` on Windows), host them on an HTTPS/HTTP URL (e.g., Azure Blob SAS URL or local HTTP server on Proxmox), and set `artifact_base_url`.

---

## 1. Azure lab (`deploy/terraform/azure/`)

```sh
cd deploy/terraform/azure
cp terraform.tfvars.example terraform.tfvars
# Edit admin_cidr, ssh_public_key, windows_admin_password, dummy_os, artifact_base_url
terraform init
terraform apply
```

### Verify on Azure

- **Reflector stats:**
  ```sh
  ssh gpadmin@<reflector_public_ip> "sudo kill -USR1 \$(pidof group-plane); journalctl -u group-plane@reflector -n 20 --no-pager"
  ```
- **Linux dummy VM receiving packets from Windows dummy VM (and zero 239 on eth0):**
  ```sh
  ssh gpadmin@<linux_dummy_public_ip> "journalctl -u mcast-dummy-driver -n 20 --no-pager"
  ssh gpadmin@<linux_dummy_public_ip> "sudo tcpdump -n -i eth0 net 239.0.0.0/8 -c 1"   # must capture 0 packets
  ```
- **Windows dummy VM receiving packets from Linux dummy VM:**
  ```powershell
  Get-Content C:\ProgramData\group-plane\logs\dummy-driver.log -Tail 20
  Get-Service GroupPlane
  ```

Tear down: `terraform destroy`.

---

## 2. Local Proxmox lab (`deploy/terraform/proxmox/`)

Prerequisites on Proxmox VE:
- A Linux cloud-init VM template (`linux_template_id`, e.g., Ubuntu 22.04 or RHEL 9 with `qemu-guest-agent`).
- A Windows VM template (`windows_template_id`, if `dummy_os` includes `windows`).
- `snippets` enabled on `snippets_datastore` (Datacenter → Storage → `local` → Content → Snippets).

```sh
cd deploy/terraform/proxmox
cp terraform.tfvars.example terraform.tfvars
# Edit proxmox_endpoint, proxmox_api_token, node_name, template IDs, static IPs, ssh_public_key
terraform init
terraform apply
```

- The Linux Reflector VM and Linux Dummy VM bootstrap automatically via Proxmox cloud-init snippets.
- For the Windows VM, Terraform renders `generated-win-bootstrap.ps1` with the exact reflector IP, cluster ID, and group — run it from an elevated PowerShell prompt on the Windows VM (or push via WinRM/cloudbase-init).

### Verify on Proxmox

Same verification commands as Azure:
- `journalctl -u mcast-dummy-driver` on the Linux dummy VM shows `RX ... payload="dummy node=gp-pve-win seq=..."`
- `C:\ProgramData\group-plane\logs\dummy-driver.log` on the Windows dummy VM shows `RX ... payload="dummy node=gp-pve-linux seq=..."`
- `sudo tcpdump -n -i ens18 net 239.0.0.0/8` on the Linux dummy VM shows **zero** `239` packets on `vmbr0` (all traffic between VMs is unicast UDP `7000`/`7001` via the reflector).

Tear down: `terraform destroy`.
