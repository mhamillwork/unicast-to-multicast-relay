variable "proxmox_endpoint" {
  description = "Proxmox VE API URL (e.g. https://192.168.1.10:8006/)"
  type        = string
}

variable "proxmox_api_token" {
  description = "Proxmox API token in format user@realm!tokenid=secret"
  type        = string
  sensitive   = true
}

variable "proxmox_insecure" {
  description = "Skip TLS certificate verification for self-signed Proxmox certs"
  type        = bool
  default     = true
}

variable "proxmox_ssh_user" {
  description = "SSH user on the Proxmox host (used by bpg/proxmox to upload cloud-init snippets)"
  type        = string
  default     = "root"
}

variable "node_name" {
  description = "Target Proxmox VE node name (e.g. pve)"
  type        = string
}

variable "vm_datastore" {
  description = "Proxmox storage for VM disks (e.g. local-lvm)"
  type        = string
  default     = "local-lvm"
}

variable "snippets_datastore" {
  description = "Proxmox storage with snippets enabled for cloud-init files (e.g. local)"
  type        = string
  default     = "local"
}

variable "bridge" {
  description = "Proxmox bridge name (e.g. vmbr0)"
  type        = string
  default     = "vmbr0"
}

variable "vlan_id" {
  description = "Optional VLAN tag on the bridge (null for untagged)"
  type        = number
  default     = null
}

variable "linux_template_id" {
  description = "VMID of a Linux cloud-init VM template on Proxmox (e.g. Ubuntu 22.04 / RHEL 9)"
  type        = number
}

variable "windows_template_id" {
  description = "VMID of a Windows Server VM template on Proxmox (required if dummy_os is windows or both)"
  type        = number
  default     = 0
}

variable "prefix" {
  description = "VM name prefix"
  type        = string
  default     = "gp-pve"
}

variable "dummy_os" {
  description = "Which dummy workload VM(s) to deploy: linux, windows, or both"
  type        = string
  default     = "linux"

  validation {
    condition     = contains(["linux", "windows", "both"], var.dummy_os)
    error_message = "dummy_os must be one of: linux, windows, both."
  }
}

variable "enable_standby_reflector" {
  description = "Deploy a second standby reflector VM for failover testing"
  type        = bool
  default     = false
}

variable "gateway_ip" {
  description = "Default IPv4 gateway for the Proxmox test subnet"
  type        = string
}

variable "cidr_prefix" {
  description = "Subnet CIDR prefix length (e.g. 24)"
  type        = number
  default     = 24
}

variable "dns_servers" {
  description = "DNS server IPs injected via cloud-init"
  type        = list(string)
  default     = ["1.1.1.1", "8.8.8.8"]
}

variable "reflector_active_ip" {
  description = "Static IPv4 address for the active reflector VM"
  type        = string
}

variable "reflector_standby_ip" {
  description = "Static IPv4 address for the optional standby reflector VM"
  type        = string
  default     = ""
}

variable "linux_dummy_ips" {
  description = "List of static IPv4 addresses for dummy Linux VMs (e.g. 2 IPs to test VM-to-VM multicast)"
  type        = list(string)
  default     = []
}

variable "windows_dummy_ip" {
  description = "Static IPv4 address for the dummy Windows VM (informational if DHCP/template-managed)"
  type        = string
  default     = ""
}

variable "admin_username" {
  description = "Cloud-init user for Linux VMs"
  type        = string
  default     = "gpadmin"
}

variable "ssh_public_key" {
  description = "SSH public key for Linux VMs"
  type        = string
}

variable "cluster_id" {
  description = "Group plane cluster isolation ID"
  type        = number
  default     = 1001
}

variable "data_port" {
  description = "Inter-gateway UDP data port"
  type        = number
  default     = 7000
}

variable "ctrl_port" {
  description = "Inter-gateway UDP control/heartbeat port"
  type        = number
  default     = 7001
}

variable "group_ip" {
  description = "Test multicast 239.x.x.x group address"
  type        = string
  default     = "239.1.1.10"
}

variable "group_port" {
  description = "Test multicast UDP port"
  type        = number
  default     = 5000
}

variable "log_level" {
  description = "Log level: off|error|warn|info|debug|trace"
  type        = string
  default     = "info"
}

variable "repo_url" {
  description = "Git repo URL used by Linux VMs to build binaries when artifact_base_url is empty"
  type        = string
  default     = "https://github.com/mhamillwork/unicast-to-multicast-relay.git"
}

variable "repo_branch" {
  description = "Git branch to clone when building on Linux VMs"
  type        = string
  default     = "main"
}

variable "gateway_role" {
  description = "Gateway mode for dummy VMs: cloud (L4 loopback) or tun (L3 gp0 TUN/Wintun)"
  type        = string
  default     = "cloud"
}

variable "artifact_base_url" {
  description = "Optional HTTP/HTTPS base URL hosting prebuilt group-plane(.exe) and mcast-dummy-driver(.exe)"
  type        = string
  default     = ""
}
