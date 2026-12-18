locals {
  deploy_linux   = var.dummy_os == "linux" || var.dummy_os == "both"
  deploy_windows = var.dummy_os == "windows" || var.dummy_os == "both"

  reflector_active_ip  = "10.50.1.10"
  reflector_standby_ip = var.enable_standby_reflector ? "10.50.1.11" : ""
  linux_dummy_ip       = "10.50.1.20"
  windows_dummy_ip     = "10.50.1.30"
  win_mcast_addr       = "198.18.0.1"

  reflector_cloud_init = templatefile("${path.module}/../templates/cloud-init-reflector.yaml.tftpl", {
    cluster_id        = var.cluster_id
    data_port         = var.data_port
    ctrl_port         = var.ctrl_port
    log_level         = var.log_level
    repo_url          = var.repo_url
    repo_branch       = var.repo_branch
    artifact_base_url = var.artifact_base_url
  })

  linux_dummy_cloud_init = templatefile("${path.module}/../templates/cloud-init-linux-dummy.yaml.tftpl", {
    gateway_role      = var.gateway_role
    cluster_id        = var.cluster_id
    gateway_id        = 201
    data_port         = var.data_port
    ctrl_port         = var.ctrl_port
    reflector_active  = local.reflector_active_ip
    reflector_standby = local.reflector_standby_ip
    group_ip          = var.group_ip
    group_port        = var.group_port
    node_name         = "${var.prefix}-linux"
    log_level         = var.log_level
    repo_url          = var.repo_url
    repo_branch       = var.repo_branch
    artifact_base_url = var.artifact_base_url
  })

  win_bootstrap = templatefile("${path.module}/../templates/win-bootstrap.ps1.tftpl", {
    gateway_role      = var.gateway_role
    cluster_id        = var.cluster_id
    gateway_id        = 251
    data_port         = var.data_port
    ctrl_port         = var.ctrl_port
    mcast_addr        = local.win_mcast_addr
    reflector_active  = local.reflector_active_ip
    reflector_standby = local.reflector_standby_ip
    group_ip          = var.group_ip
    group_port        = var.group_port
    node_name         = "${var.prefix}-win"
    log_level         = var.log_level
    artifact_base_url = var.artifact_base_url
  })
}

resource "azurerm_resource_group" "this" {
  name     = "${var.prefix}-rg"
  location = var.location
}

resource "azurerm_virtual_network" "this" {
  name                = "${var.prefix}-vnet"
  location            = azurerm_resource_group.this.location
  resource_group_name = azurerm_resource_group.this.name
  address_space       = ["10.50.0.0/16"]
}

resource "azurerm_subnet" "this" {
  name                 = "${var.prefix}-subnet"
  resource_group_name  = azurerm_resource_group.this.name
  virtual_network_name = azurerm_virtual_network.this.name
  address_prefixes     = ["10.50.1.0/24"]
}

resource "azurerm_network_security_group" "this" {
  name                = "${var.prefix}-nsg"
  location            = azurerm_resource_group.this.location
  resource_group_name = azurerm_resource_group.this.name

  security_rule {
    name                       = "allow-group-plane-vnet"
    priority                   = 100
    direction                  = "Inbound"
    access                     = "Allow"
    protocol                   = "Udp"
    source_port_range          = "*"
    destination_port_ranges    = [tostring(var.data_port), tostring(var.ctrl_port)]
    source_address_prefix      = "VirtualNetwork"
    destination_address_prefix = "VirtualNetwork"
  }

  security_rule {
    name                       = "allow-ssh-admin"
    priority                   = 110
    direction                  = "Inbound"
    access                     = "Allow"
    protocol                   = "Tcp"
    source_port_range          = "*"
    destination_port_range     = "22"
    source_address_prefix      = var.admin_cidr
    destination_address_prefix = "*"
  }

  security_rule {
    name                       = "allow-rdp-admin"
    priority                   = 120
    direction                  = "Inbound"
    access                     = "Allow"
    protocol                   = "Tcp"
    source_port_range          = "*"
    destination_port_range     = "3389"
    source_address_prefix      = var.admin_cidr
    destination_address_prefix = "*"
  }
}

resource "azurerm_subnet_network_security_group_association" "this" {
  subnet_id                 = azurerm_subnet.this.id
  network_security_group_id = azurerm_network_security_group.this.id
}

# ---------------------------------------------------------------------------
# Reflector VM (Active, plus optional Standby)
# ---------------------------------------------------------------------------

resource "azurerm_public_ip" "reflector" {
  count               = var.enable_standby_reflector ? 2 : 1
  name                = "${var.prefix}-reflector-${count.index}-pip"
  location            = azurerm_resource_group.this.location
  resource_group_name = azurerm_resource_group.this.name
  allocation_method   = "Static"
  sku                 = "Standard"
}

resource "azurerm_network_interface" "reflector" {
  count               = var.enable_standby_reflector ? 2 : 1
  name                = "${var.prefix}-reflector-${count.index}-nic"
  location            = azurerm_resource_group.this.location
  resource_group_name = azurerm_resource_group.this.name

  ip_configuration {
    name                          = "primary"
    subnet_id                     = azurerm_subnet.this.id
    private_ip_address_allocation = "Static"
    private_ip_address            = count.index == 0 ? local.reflector_active_ip : local.reflector_standby_ip
    public_ip_address_id          = azurerm_public_ip.reflector[count.index].id
  }
}

resource "azurerm_linux_virtual_machine" "reflector" {
  count               = var.enable_standby_reflector ? 2 : 1
  name                = "${var.prefix}-reflector-${count.index}"
  location            = azurerm_resource_group.this.location
  resource_group_name = azurerm_resource_group.this.name
  size                = var.vm_size_reflector
  admin_username      = var.admin_username
  network_interface_ids = [
    azurerm_network_interface.reflector[count.index].id,
  ]

  admin_ssh_key {
    username   = var.admin_username
    public_key = var.ssh_public_key
  }

  os_disk {
    caching              = "ReadWrite"
    storage_account_type = "Standard_LRS"
  }

  source_image_reference {
    publisher = "Canonical"
    offer     = "0001-com-ubuntu-server-jammy"
    sku       = "22_04-lts-gen2"
    version   = "latest"
  }

  custom_data = base64encode(local.reflector_cloud_init)
}

# ---------------------------------------------------------------------------
# Dummy Linux VM (cloud-gw on lo + mcast-dummy-driver)
# ---------------------------------------------------------------------------

resource "azurerm_public_ip" "linux_dummy" {
  count               = local.deploy_linux ? 1 : 0
  name                = "${var.prefix}-linux-dummy-pip"
  location            = azurerm_resource_group.this.location
  resource_group_name = azurerm_resource_group.this.name
  allocation_method   = "Static"
  sku                 = "Standard"
}

resource "azurerm_network_interface" "linux_dummy" {
  count               = local.deploy_linux ? 1 : 0
  name                = "${var.prefix}-linux-dummy-nic"
  location            = azurerm_resource_group.this.location
  resource_group_name = azurerm_resource_group.this.name

  ip_configuration {
    name                          = "primary"
    subnet_id                     = azurerm_subnet.this.id
    private_ip_address_allocation = "Static"
    private_ip_address            = local.linux_dummy_ip
    public_ip_address_id          = azurerm_public_ip.linux_dummy[0].id
  }
}

resource "azurerm_linux_virtual_machine" "linux_dummy" {
  count               = local.deploy_linux ? 1 : 0
  name                = "${var.prefix}-linux-dummy"
  location            = azurerm_resource_group.this.location
  resource_group_name = azurerm_resource_group.this.name
  size                = var.vm_size_linux
  admin_username      = var.admin_username
  network_interface_ids = [
    azurerm_network_interface.linux_dummy[0].id,
  ]

  admin_ssh_key {
    username   = var.admin_username
    public_key = var.ssh_public_key
  }

  os_disk {
    caching              = "ReadWrite"
    storage_account_type = "Standard_LRS"
  }

  source_image_reference {
    publisher = "Canonical"
    offer     = "0001-com-ubuntu-server-jammy"
    sku       = "22_04-lts-gen2"
    version   = "latest"
  }

  custom_data = base64encode(local.linux_dummy_cloud_init)

  depends_on = [azurerm_linux_virtual_machine.reflector]
}

# ---------------------------------------------------------------------------
# Dummy Windows VM (cloud-gw on KM-TEST loopback + mcast-dummy-driver.exe)
# ---------------------------------------------------------------------------

resource "azurerm_public_ip" "windows_dummy" {
  count               = local.deploy_windows ? 1 : 0
  name                = "${var.prefix}-win-dummy-pip"
  location            = azurerm_resource_group.this.location
  resource_group_name = azurerm_resource_group.this.name
  allocation_method   = "Static"
  sku                 = "Standard"
}

resource "azurerm_network_interface" "windows_dummy" {
  count               = local.deploy_windows ? 1 : 0
  name                = "${var.prefix}-win-dummy-nic"
  location            = azurerm_resource_group.this.location
  resource_group_name = azurerm_resource_group.this.name

  ip_configuration {
    name                          = "primary"
    subnet_id                     = azurerm_subnet.this.id
    private_ip_address_allocation = "Static"
    private_ip_address            = local.windows_dummy_ip
    public_ip_address_id          = azurerm_public_ip.windows_dummy[0].id
  }
}

resource "azurerm_windows_virtual_machine" "windows_dummy" {
  count               = local.deploy_windows ? 1 : 0
  name                = "${var.prefix}-win"
  location            = azurerm_resource_group.this.location
  resource_group_name = azurerm_resource_group.this.name
  size                = var.vm_size_windows
  admin_username      = var.admin_username
  admin_password      = var.windows_admin_password
  network_interface_ids = [
    azurerm_network_interface.windows_dummy[0].id,
  ]

  os_disk {
    caching              = "ReadWrite"
    storage_account_type = "Standard_LRS"
  }

  source_image_reference {
    publisher = "MicrosoftWindowsServer"
    offer     = "WindowsServer"
    sku       = "2022-datacenter-azure-edition"
    version   = "latest"
  }

  depends_on = [azurerm_linux_virtual_machine.reflector]
}

resource "azurerm_virtual_machine_extension" "windows_bootstrap" {
  count                = local.deploy_windows ? 1 : 0
  name                 = "group-plane-bootstrap"
  virtual_machine_id   = azurerm_windows_virtual_machine.windows_dummy[0].id
  publisher            = "Microsoft.Compute"
  type                 = "CustomScriptExtension"
  type_handler_version = "1.10"

  protected_settings = jsonencode({
    commandToExecute = "powershell -ExecutionPolicy Bypass -Command \"[IO.File]::WriteAllBytes('C:\\gp-boot.ps1',[Convert]::FromBase64String('${base64encode(local.win_bootstrap)}')); & 'C:\\gp-boot.ps1'\""
  })
}
