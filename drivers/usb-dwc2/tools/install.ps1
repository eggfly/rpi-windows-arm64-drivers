# SPDX-License-Identifier: MIT
# Install / remove the DWC2 host controller driver on the target (run elevated).
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File install.ps1 -Dir <dir containing dwc2hcd.inf>
#   powershell -NoProfile -ExecutionPolicy Bypass -File install.ps1 -Uninstall
#
# Install: re-signs dwc2hcd.sys and a fresh catalog with the local test
# certificate (tools\new_test_cert.ps1 at the repository root), then
# pnputil /add-driver /install. No reboot is needed. The INF creates
# Parameters\DisableHardwareAccess = 1 (inert) unless a value already exists,
# so a first install never touches the controller registers. The boot gate
# also keeps the device off until tools\arm.ps1 is run (see README).
# Output goes to -LogDir\install.log; the console gets a few lines only.
[CmdletBinding()]
param(
    [string]$Dir = '',
    [string[]]$CertSubject = @('CN=CM5 Test Driver Signing', 'CN=CYW43455 Test Driver Signing'),
    [string]$LogDir = 'C:\pi5setup\usb',
    [switch]$Uninstall
)
$ErrorActionPreference = 'Stop'
New-Item $LogDir -ItemType Directory -Force | Out-Null
$log = Join-Path $LogDir 'install.log'
function L([string]$m) { "$(Get-Date -Format s) $m" | Out-File $log -Append -Encoding utf8 }

function Get-OurPackages {
    $pkgs = pnputil /enum-drivers | Out-String
    foreach ($m in [regex]::Matches($pkgs, 'Published Name:\s+(oem\d+\.inf)\s+Original Name:\s+(\S+)')) {
        if ($m.Groups[2].Value -eq 'dwc2hcd.inf') { $m.Groups[1].Value }
    }
}

if ($Uninstall) {
    foreach ($p in Get-OurPackages) {
        L "delete $p"
        pnputil /delete-driver $p /uninstall /force | Out-String | ForEach-Object { L $_ }
    }
    'uninstalled (details in ' + $log + ')'
    exit 0
}

if (!$Dir) { throw 'Specify -Dir <package directory>.' }
$Dir = (Resolve-Path $Dir).Path
$inf = Join-Path $Dir 'dwc2hcd.inf'
if (!(Test-Path $inf)) { throw "Missing $inf" }
if ((bcdedit /enum '{current}' | Out-String) -notmatch 'testsigning\s+Yes') { throw 'Test signing is off.' }
$cert = $null
foreach ($s in $CertSubject) { if (!$cert) { $cert = Get-ChildItem Cert:\LocalMachine\My | Where-Object Subject -eq $s | Select-Object -First 1 } }
if (!$cert) { throw 'No test certificate in LocalMachine\My: run tools\new_test_cert.ps1 first.' }
L "package $Dir, certificate $($cert.Subject) $($cert.Thumbprint)"
L ("sys sha256 before signing: " + (Get-FileHash (Join-Path $Dir 'dwc2hcd.sys') -Algorithm SHA256).Hash)

$r = Set-AuthenticodeSignature (Join-Path $Dir 'dwc2hcd.sys') -Certificate $cert -HashAlgorithm SHA256
L "sign sys: $($r.Status)"
Remove-Item (Join-Path $Dir 'dwc2hcd.cat') -ErrorAction SilentlyContinue
Remove-Item (Join-Path $Dir '*.pdb') -ErrorAction SilentlyContinue
$tmp = Join-Path $env:TEMP 'dwc2hcd.cat'
New-FileCatalog -Path $Dir -CatalogFilePath $tmp -CatalogVersion 2.0 | Out-Null
Move-Item $tmp (Join-Path $Dir 'dwc2hcd.cat') -Force
$r = Set-AuthenticodeSignature (Join-Path $Dir 'dwc2hcd.cat') -Certificate $cert -HashAlgorithm SHA256
L "sign cat: $($r.Status)"

L "pnputil /add-driver $inf /install"
pnputil /add-driver $inf /install | Out-String | ForEach-Object { L $_ }
Start-Sleep 5
foreach ($d in Get-PnpDevice -ErrorAction SilentlyContinue | Where-Object { $_.InstanceId -like 'ACPI\RPI101A\*' -or $_.InstanceId -like 'ACPI\BCM2848\*' }) {
    $p = (Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName DEVPKEY_Device_ProblemCode -ErrorAction SilentlyContinue).Data
    $svc = (Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName DEVPKEY_Device_Service -ErrorAction SilentlyContinue).Data
    $s = "$($d.InstanceId) $($d.Status) problem=$p service=$svc"
    L $s
    $s
}
