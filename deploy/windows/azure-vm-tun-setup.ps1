# SPDX-License-Identifier: MIT
# Host setup for a Windows VM running group-plane.exe in Layer-3 Wintun mode
# (role = tun). Blocks outbound non-link-local multicast (224.0.1.0-239.255.255.255)
# on cloud NICs, ensures signed wintun.dll is present beside group-plane.exe,
# and optionally installs/starts the GroupPlane Windows Service (with
# SERVICE_CONTROL_PARAMCHANGE live reload support via 'sc.exe control GroupPlane paramchange').
#
# Run from an elevated PowerShell prompt:
#   .\azure-vm-tun-setup.ps1 -InstallService

[CmdletBinding()]
param(
    [string]$TunAlias = "gp0",
    [string]$BinaryPath = "C:\Program Files\group-plane\group-plane.exe",
    [string]$ConfigPath = "C:\ProgramData\group-plane\tun.conf",
    [string]$WintunUrl = "",
    [switch]$InstallService
)

$ErrorActionPreference = "Stop"

$BinDir = Split-Path -Parent $BinaryPath
$WintunDll = Join-Path $BinDir "wintun.dll"

# 1. Verify or fetch signed wintun.dll
if (-not (Test-Path $WintunDll)) {
    if ($WintunUrl -ne "") {
        New-Item -ItemType Directory -Force -Path $BinDir | Out-Null
        Invoke-WebRequest -Uri $WintunUrl -OutFile $WintunDll -UseBasicParsing
    } else {
        Write-Warning "wintun.dll not found at $WintunDll. Place signed x64 wintun.dll beside group-plane.exe before starting role=tun."
    }
}

# 2. Block outbound non-link-local multicast (224.0.1.0-239.255.255.255) on cloud NICs
$rulePrefix = "GroupPlane-Block-Outbound-Mcast-CloudNIC"
Remove-NetFirewallRule -DisplayName "$rulePrefix-*" -ErrorAction SilentlyContinue
$cloudAdapters = Get-NetAdapter | Where-Object { $_.Name -ne $TunAlias -and $_.Status -eq "Up" }
foreach ($nic in $cloudAdapters) {
    New-NetFirewallRule `
        -DisplayName "$rulePrefix-$($nic.Name)" `
        -Direction Outbound `
        -Action Block `
        -Protocol UDP `
        -RemoteAddress 224.0.1.0-239.255.255.255 `
        -InterfaceAlias $nic.Name | Out-Null
}

Write-Host "OK: outbound non-link-local multicast (224.0.1.0-239.255.255.255) blocked on cloud NICs."

# 3. Optionally validate config and install/start GroupPlane Windows Service
if ($InstallService) {
    if (-not (Test-Path $BinaryPath)) { throw "Binary not found: $BinaryPath" }
    if (-not (Test-Path $WintunDll)) { throw "wintun.dll not found: $WintunDll" }
    if (-not (Test-Path $ConfigPath)) { throw "Config not found: $ConfigPath" }

    & $BinaryPath -t -c $ConfigPath
    if ($LASTEXITCODE -ne 0) { throw "Config validation failed for $ConfigPath" }

    $binArg = "`"$BinaryPath`" --service -c `"$ConfigPath`""
    if (Get-Service -Name "GroupPlane" -ErrorAction SilentlyContinue) {
        Stop-Service -Name "GroupPlane" -Force -ErrorAction SilentlyContinue
        & sc.exe config GroupPlane binPath= $binArg start= auto | Out-Null
    } else {
        & sc.exe create GroupPlane binPath= $binArg start= auto DisplayName= "Group Plane Multicast Relay" | Out-Null
    }
    Start-Service -Name "GroupPlane"
    Write-Host "OK: Windows Service 'GroupPlane' started in L3 Wintun mode."
    Write-Host "    Live reload: sc.exe control GroupPlane paramchange"
}
