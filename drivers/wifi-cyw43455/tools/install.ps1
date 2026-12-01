# SPDX-License-Identifier: GPL-3.0-or-later
# Install (or remove) the CYW43455 Wi-Fi driver packages on the target board.
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File install.ps1 -Dir <build output dir>
#   powershell -NoProfile -ExecutionPolicy Bypass -File install.ps1 -Uninstall
#
# -Dir is the directory given to build.ps1 -Output (it contains cyw43455\,
# cyw43455null\ and cyw43455sdio\). Only cyw43455 (FN_1 miniport) and
# cyw43455null (FN_3) are installed. cyw43455sdio binds FN_2 and must not be
# installed in the default configuration (see drivers/wifi-cyw43455/docs/DESIGN.md); -IncludeF2Transport
# overrides that for experiments.
#
# Signing: every .sys is re-signed and each package catalog is regenerated and
# signed with the local test certificate created by tools/new_test_cert.ps1
# (at the repository root).
# Test signing must be enabled (bcdedit /set testsigning on, then reboot).
#
# Run elevated, on the target. Installing over a *running* adapter is usually
# fine; if the Wi-Fi chip disappears afterwards, power-cycle the board (see
# drivers/wifi-cyw43455/docs/INSTALL.md, "Things to avoid").
[CmdletBinding()]
param(
    [string]$Dir = '',
    [string]$CertSubject = 'CN=CYW43455 Test Driver Signing',
    [string]$LogDir = "$env:ProgramData\cyw43455",
    [switch]$IncludeF2Transport,
    [switch]$Uninstall
)
$ErrorActionPreference = 'Stop'
New-Item $LogDir -ItemType Directory -Force | Out-Null
$log = Join-Path $LogDir 'install.log'
function L([string]$m) { $s = "$(Get-Date -Format s) $m"; $s; $s | Out-File $log -Append -Encoding utf8 }

if ($Uninstall) {
    $pkgs = pnputil /enum-drivers | Out-String
    foreach ($m in [regex]::Matches($pkgs, 'Published Name:\s+(oem\d+\.inf)\s+Original Name:\s+(\S+)')) {
        if ($m.Groups[2].Value -match '^cyw43455(null|sdio)?\.inf$') {
            L "remove $($m.Groups[2].Value) ($($m.Groups[1].Value))"
            pnputil /delete-driver $m.Groups[1].Value /uninstall /force | Out-String | ForEach-Object { L $_ }
        }
    }
    exit 0
}

if (!$Dir) { throw 'Specify -Dir <build output directory>.' }
$Dir = (Resolve-Path $Dir).Path
if ((bcdedit /enum '{current}' | Out-String) -notmatch 'testsigning\s+Yes') {
    throw 'Test signing is off: run "bcdedit /set testsigning on" and reboot.'
}
$cert = Get-ChildItem Cert:\LocalMachine\My | Where-Object Subject -eq $CertSubject | Select-Object -First 1
if (!$cert) { throw "Certificate '$CertSubject' not found: run tools\new_test_cert.ps1 (repository root) first." }
L "packages in $Dir, certificate $($cert.Thumbprint)"

# FN_3 null driver first, then the miniport.
$names = @('cyw43455null', 'cyw43455')
if ($IncludeF2Transport) { $names += 'cyw43455sdio'; L 'WARNING: also installing cyw43455sdio on FN_2 (experimental)' }

foreach ($name in $names) {
    $pkg = Join-Path $Dir $name
    $inf = Join-Path $pkg "$name.inf"
    if (!(Test-Path $inf)) { throw "Missing $inf" }
    foreach ($sys in Get-ChildItem $pkg -Filter *.sys) {
        $r = Set-AuthenticodeSignature $sys.FullName -Certificate $cert -HashAlgorithm SHA256
        L "sign $($sys.Name): $($r.Status)"
    }
    $cat = (Select-String -Path $inf -Pattern '^\s*CatalogFile\s*=\s*(\S+)' | Select-Object -First 1).Matches.Groups[1].Value
    if (!$cat) { throw "$name.inf has no CatalogFile=" }
    Remove-Item (Join-Path $pkg $cat) -ErrorAction SilentlyContinue
    $tmp = Join-Path $env:TEMP $cat
    New-FileCatalog -Path $pkg -CatalogFilePath $tmp -CatalogVersion 2.0 | Out-Null
    Move-Item $tmp (Join-Path $pkg $cat) -Force
    $r = Set-AuthenticodeSignature (Join-Path $pkg $cat) -Certificate $cert -HashAlgorithm SHA256
    L "catalog ${cat}: $($r.Status)"
    L "pnputil /add-driver $name.inf /install"
    pnputil /add-driver $inf /install | Out-String | ForEach-Object { L $_ }
}

Start-Sleep 10
Get-PnpDevice | Where-Object { $_.InstanceId -like 'SD\VID_02D0*' } | ForEach-Object {
    L ('{0} {1} {2} {3}' -f $_.InstanceId, $_.Status, $_.Problem, $_.FriendlyName)
}
L 'Next: tools\read_diag.ps1 (DiagStage should reach 120; 130 after the first scan).'
