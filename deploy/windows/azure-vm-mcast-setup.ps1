# SPDX-License-Identifier: MIT
# Host network setup for an Azure Windows VM running group-plane.exe in cloud mode.
# Configures the Microsoft KM-TEST Loopback Adapter, routes 239.0.0.0/8 to it,
# blocks outbound 239.0.0.0/8 on the Azure NIC, and optionally installs the service.
#
# Run from an elevated PowerShell prompt:
#   .\azure-vm-mcast-setup.ps1 -LoopbackIP 198.18.0.1 -InstallService

[CmdletBinding()]
param(
    [string]$LoopbackIP = "198.18.0.1",
    [string]$LoopbackAlias = "GroupPlaneLoopback",
    [string]$BinaryPath = "C:\Program Files\group-plane\group-plane.exe",
    [string]$ConfigPath = "C:\ProgramData\group-plane\cloud.conf",
    [switch]$InstallService
)

$ErrorActionPreference = "Stop"

# 1. Locate Microsoft KM-TEST Loopback Adapter (install via pnputil/devcon or hdwwiz if absent).
$adapter = Get-NetAdapter -ErrorAction SilentlyContinue |
    Where-Object { $_.InterfaceDescription -like "*KM-TEST Loopback*" -or $_.Name -eq $LoopbackAlias } |
    Select-Object -First 1

if (-not $adapter) {
    throw @"
Microsoft KM-TEST Loopback Adapter not found.
Install it once (Admin PowerShell or Device Manager):
  hdwwiz -> Add legacy hardware -> Network adapters -> Microsoft -> Microsoft KM-TEST Loopback Adapter
Or with Windows WDK devcon.exe:
  devcon.exe install $env:WINDIR\Inf\netloop.inf *MSLOOP
Then re-run this script.
"@
}

if ($adapter.Name -ne $LoopbackAlias) {
    Rename-NetAdapter -Name $adapter.Name -NewName $LoopbackAlias
}

# 2. Assign static /32 IP and disable DNS registration on the loopback adapter.
Get-NetIPAddress -InterfaceAlias $LoopbackAlias -AddressFamily IPv4 -ErrorAction SilentlyContinue |
    Remove-NetIPAddress -Confirm:$false -ErrorAction SilentlyContinue

New-NetIPAddress -InterfaceAlias $LoopbackAlias -IPAddress $LoopbackIP -PrefixLength 32 | Out-Null
Set-DnsClient -InterfaceAlias $LoopbackAlias -RegisterThisConnectionsAddress $false

$ifIndex = (Get-NetAdapter -Name $LoopbackAlias).ifIndex

# 3. Route 239.0.0.0/8 onto the KM-TEST adapter (leave 224.0.0.0/24 alone).
& route delete 239.0.0.0 2>$null | Out-Null
& route -p add 239.0.0.0 mask 255.0.0.0 $LoopbackIP metric 1 if $ifIndex | Out-Null

# 4. Block outbound 239.0.0.0/8 on non-loopback (Azure) NICs via Windows Firewall.
$ruleName = "GroupPlane-Block-Outbound-239-CloudNIC"
Remove-NetFirewallRule -DisplayName "$ruleName-*" -ErrorAction SilentlyContinue
$azureAdapters = Get-NetAdapter | Where-Object { $_.ifIndex -ne $ifIndex -and $_.Status -eq "Up" }
foreach ($nic in $azureAdapters) {
    New-NetFirewallRule `
        -DisplayName "$ruleName-$($nic.Name)" `
        -Direction Outbound `
        -Action Block `
        -Protocol UDP `
        -RemoteAddress 239.0.0.0/8 `
        -InterfaceAlias $nic.Name | Out-Null
}

Write-Host "OK: $LoopbackAlias ($LoopbackIP, ifIndex=$ifIndex) configured; 239.0.0.0/8 routed locally; outbound 239 blocked on Azure NIC."

# 5. Optionally register and start group-plane.exe as a Windows Service.
if ($InstallService) {
    if (-not (Test-Path $BinaryPath)) {
        throw "Binary not found: $BinaryPath"
    }
    if (-not (Test-Path $ConfigPath)) {
        throw "Config not found: $ConfigPath"
    }

    & $BinaryPath -t -c $ConfigPath
    if ($LASTEXITCODE -ne 0) {
        throw "Config validation failed for $ConfigPath"
    }

    $binArg = "`"$BinaryPath`" --service -c `"$ConfigPath`""
    $existing = Get-Service -Name "GroupPlane" -ErrorAction SilentlyContinue
    if ($existing) {
        Stop-Service -Name "GroupPlane" -Force -ErrorAction SilentlyContinue
        & sc.exe config GroupPlane binPath= $binArg start= auto | Out-Null
    } else {
        & sc.exe create GroupPlane binPath= $binArg start= auto DisplayName= "Group Plane Multicast Relay" | Out-Null
    }
    Start-Service -Name "GroupPlane"
    Write-Host "OK: Windows Service 'GroupPlane' started."
}
