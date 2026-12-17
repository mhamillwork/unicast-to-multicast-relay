output "reflector_ips" {
  description = "Static IP(s) of the Proxmox reflector VM(s)"
  value       = var.enable_standby_reflector ? [var.reflector_active_ip, var.reflector_standby_ip] : [var.reflector_active_ip]
}

output "linux_dummy_ip" {
  description = "Static IP of the Proxmox dummy Linux VM"
  value       = local.deploy_linux ? var.linux_dummy_ip : null
}

output "windows_dummy_vm_id" {
  description = "Proxmox VMID of the dummy Windows VM"
  value       = local.deploy_windows ? proxmox_virtual_environment_vm.windows_dummy[0].vm_id : null
}

output "windows_bootstrap_script" {
  description = "Path to rendered PowerShell script to run on the Proxmox Windows VM"
  value       = local.deploy_windows ? local_file.windows_bootstrap_ps1[0].filename : null
}
