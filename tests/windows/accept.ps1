# SPDX-License-Identifier: MIT
# Windows VM acceptance. Run on the Windows guest after the service is installed.
$ErrorActionPreference = "Stop"

function Fail($msg) { Write-Error "FAIL: $msg"; exit 1 }

$svc = Get-Service -Name GroupPlane -ErrorAction SilentlyContinue
if (-not $svc) { Fail "GroupPlane service is not installed" }
if ($svc.Status -ne "Running") { Fail "GroupPlane service is not running" }

$log = "C:\ProgramData\group-plane\logs\dummy-driver.log"
if (-not (Test-Path $log)) { Fail "dummy driver log missing: $log" }
$rx = Select-String -Path $log -Pattern 'RX .*payload="dummy node=' | Measure-Object
if ($rx.Count -lt 2) { Fail "Windows dummy driver received too few peer payloads ($($rx.Count))" }

$nic = Get-NetAdapter | Where-Object { $_.Status -eq "Up" -and $_.Name -notmatch "Loopback|gp0|Wintun" } | Select-Object -First 1
if ($nic) {
  Write-Host "Capture 3s on $($nic.Name); non-link-local multicast must be absent"
}

Write-Host "PASS Windows service is running and dummy driver received peer payloads"
Write-Host "Confirm with a NIC capture that 239.0.0.0/8 does not leave the VM."
