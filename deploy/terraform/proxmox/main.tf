locals {
  deploy_linux   = var.dummy_os == "linux" || var.dummy_os == "both"
  deploy_windows = var.dummy_os == "windows" || var.dummy_os == "both"

  linux_dummy_ips = local.deploy_linux ? var.linux_dummy_ips : []

  reflector_standby_ip = var.enable_standby_reflector ? var.reflector_standby_ip : ""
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

  linux_dummy_cloud_inits = [
    for idx, _ip in local.linux_dummy_ips :
    templatefile("${path.module}/../templates/cloud-init-linux-dummy.yaml.tftpl", {
      gateway_role      = var.gateway_role
      cluster_id        = var.cluster_id
      gateway_id        = 201 + idx
      data_port         = var.data_port
      ctrl_port         = var.ctrl_port
      reflector_active  = var.reflector_active_ip
      reflector_standby = local.reflector_standby_ip
      group_ip          = var.group_ip
      group_port        = var.group_port
      node_name         = "${var.prefix}-linux-${idx}"
      log_level         = var.log_level
      repo_url          = var.repo_url
      repo_branch       = var.repo_branch
      artifact_base_url = var.artifact_base_url
    })
  ]

  win_bootstrap = templatefile("${path.module}/../templates/win-bootstrap.ps1.tftpl", {
    gateway_role      = var.gateway_role
    cluster_id        = var.cluster_id
    gateway_id        = 251
    data_port         = var.data_port
    ctrl_port         = var.ctrl_port
    mcast_addr        = local.win_mcast_addr
    reflector_active  = var.reflector_active_ip
    reflector_standby = local.reflector_standby_ip
    group_ip          = var.group_ip
    group_port        = var.group_port
    node_name         = "${var.prefix}-win"
    log_level         = var.log_level
    artifact_base_url = var.artifact_base_url
  })
}

# ---------------------------------------------------------------------------
# Cloud-init snippets uploaded to Proxmox
# ---------------------------------------------------------------------------

resource "proxmox_virtual_environment_file" "reflector_ci" {
  content_type = "snippets"
  datastore_id = var.snippets_datastore
  node_name    = var.node_name

  source_raw {
    data      = local.reflector_cloud_init
    file_name = "${var.prefix}-reflector-ci.yaml"
  }
}

resource "proxmox_virtual_environment_file" "linux_dummy_ci" {
  count        = length(local.linux_dummy_ips)
  content_type = "snippets"
  datastore_id = var.snippets_datastore
  node_name    = var.node_name

  source_raw {
    data      = local.linux_dummy_cloud_inits[count.index]
    file_name = "${var.prefix}-linux-dummy-${count.index}-ci.yaml"
  }
}

# ---------------------------------------------------------------------------
# Reflector VM (Active, plus optional Standby)
# ---------------------------------------------------------------------------

resource "proxmox_virtual_environment_vm" "reflector" {
  count     = var.enable_standby_reflector ? 2 : 1
  name      = "${var.prefix}-reflector-${count.index}"
  node_name = var.node_name
  on_boot   = true

  clone {
    vm_id = var.linux_template_id
    full  = true
  }

  cpu {
    cores = 2
    type  = "host"
  }

  memory {
    dedicated = 512
  }

  agent {
    enabled = true
  }

  network_device {
    bridge  = var.bridge
    vlan_id = var.vlan_id
    model   = "virtio"
  }

  initialization {
    datastore_id      = var.vm_datastore
    user_data_file_id = proxmox_virtual_environment_file.reflector_ci.id

    dns {
      servers = var.dns_servers
    }

    ip_config {
      ipv4 {
        address = "${count.index == 0 ? var.reflector_active_ip : var.reflector_standby_ip}/${var.cidr_prefix}"
        gateway = var.gateway_ip
      }
    }

    user_account {
      username = var.admin_username
      keys     = [var.ssh_public_key]
    }
  }
}

# ---------------------------------------------------------------------------
# Dummy Linux VM (cloud-gw on lo + nftables 239 drop + mcast-dummy-driver)
# ---------------------------------------------------------------------------

resource "proxmox_virtual_environment_vm" "linux_dummy" {
  count     = length(local.linux_dummy_ips)
  name      = "${var.prefix}-linux-${count.index}"
  node_name = var.node_name
  on_boot   = true

  clone {
    vm_id = var.linux_template_id
    full  = true
  }

  cpu {
    cores = 2
    type  = "host"
  }

  memory {
    dedicated = 1024
  }

  agent {
    enabled = true
  }

  network_device {
    bridge  = var.bridge
    vlan_id = var.vlan_id
    model   = "virtio"
  }

  initialization {
    datastore_id      = var.vm_datastore
    user_data_file_id = proxmox_virtual_environment_file.linux_dummy_ci[count.index].id

    dns {
      servers = var.dns_servers
    }

    ip_config {
      ipv4 {
        address = "${local.linux_dummy_ips[count.index]}/${var.cidr_prefix}"
        gateway = var.gateway_ip
      }
    }

    user_account {
      username = var.admin_username
      keys     = [var.ssh_public_key]
    }
  }

  depends_on = [proxmox_virtual_environment_vm.reflector]
}

# ---------------------------------------------------------------------------
# Dummy Windows VM (cloud-gw on KM-TEST loopback + mcast-dummy-driver.exe)
# ---------------------------------------------------------------------------

resource "proxmox_virtual_environment_vm" "windows_dummy" {
  count     = local.deploy_windows ? 1 : 0
  name      = "${var.prefix}-win-dummy"
  node_name = var.node_name
  on_boot   = true

  clone {
    vm_id = var.windows_template_id
    full  = true
  }

  cpu {
    cores = 2
    type  = "host"
  }

  memory {
    dedicated = 4096
  }

  agent {
    enabled = true
  }

  network_device {
    bridge  = var.bridge
    vlan_id = var.vlan_id
    model   = "virtio"
  }

  # Optional static IP if your Windows template includes cloudbase-init
  dynamic "initialization" {
    for_each = var.windows_dummy_ip != "" ? [1] : []
    content {
      datastore_id = var.vm_datastore
      ip_config {
        ipv4 {
          address = "${var.windows_dummy_ip}/${var.cidr_prefix}"
          gateway = var.gateway_ip
        }
      }
    }
  }

  depends_on = [proxmox_virtual_environment_vm.reflector]
}

# Renders the Windows bootstrap PowerShell script locally for execution on the
# Proxmox Windows VM (via WinRM, QEMU guest agent, or Administrator PowerShell).
resource "local_file" "windows_bootstrap_ps1" {
  count    = local.deploy_windows ? 1 : 0
  filename = "${path.module}/generated-win-bootstrap.ps1"
  content  = local.win_bootstrap
}
