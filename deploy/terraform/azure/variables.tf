variable "prefix" {
  description = "Resource name prefix"
  type        = string
  default     = "gp-lab"
}

variable "location" {
  description = "Azure region"
  type        = string
  default     = "eastus"
}

variable "admin_cidr" {
  description = "CIDR allowed to SSH/RDP to lab VMs (e.g. your public IP /32)"
  type        = string
}

variable "admin_username" {
  description = "Admin username for Linux and Windows VMs"
  type        = string
  default     = "gpadmin"
}

variable "ssh_public_key" {
  description = "SSH public key for Linux VMs"
  type        = string
}

variable "windows_admin_password" {
  description = "Admin password for the dummy Windows VM (required if dummy_os is windows or both)"
  type        = string
  sensitive   = true
  default     = ""
}

variable "dummy_os" {
  description = "Which dummy workload VM(s) to deploy: linux, windows, or both"
  type        = string
  default     = "both"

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

variable "vm_size_reflector" {
  description = "Azure VM SKU for the reflector VM(s)"
  type        = string
  default     = "Standard_B2s"
}

variable "vm_size_linux" {
  description = "Azure VM SKU for the dummy Linux VM"
  type        = string
  default     = "Standard_B2s"
}

variable "vm_size_windows" {
  description = "Azure VM SKU for the dummy Windows VM"
  type        = string
  default     = "Standard_B2ms"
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
  description = "Optional HTTPS base URL hosting prebuilt group-plane(.exe) and mcast-dummy-driver(.exe)"
  type        = string
  default     = ""
}
