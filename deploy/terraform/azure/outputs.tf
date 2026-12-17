output "reflector_private_ips" {
  description = "Private IP(s) of the reflector VM(s)"
  value       = azurerm_network_interface.reflector[*].private_ip_address
}

output "reflector_public_ips" {
  description = "Public IP(s) of the reflector VM(s)"
  value       = azurerm_public_ip.reflector[*].ip_address
}

output "linux_dummy_private_ip" {
  description = "Private IP of the dummy Linux VM"
  value       = local.deploy_linux ? azurerm_network_interface.linux_dummy[0].private_ip_address : null
}

output "linux_dummy_public_ip" {
  description = "Public IP of the dummy Linux VM"
  value       = local.deploy_linux ? azurerm_public_ip.linux_dummy[0].ip_address : null
}

output "windows_dummy_private_ip" {
  description = "Private IP of the dummy Windows VM"
  value       = local.deploy_windows ? azurerm_network_interface.windows_dummy[0].private_ip_address : null
}

output "windows_dummy_public_ip" {
  description = "Public IP of the dummy Windows VM"
  value       = local.deploy_windows ? azurerm_public_ip.windows_dummy[0].ip_address : null
}
