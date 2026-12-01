# SPDX-License-Identifier: GPL-3.0-or-later
# Build the CYW43455 SDIO Wi-Fi driver packages (ARM64) with MSVC + WDK.
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File drivers\wifi-cyw43455\build.ps1 -Output C:\build\wifi-cyw43455
#
# Produces three driver packages under -Output:
#   cyw43455\      cyw43455.sys + cyw43455.inf + cyw43455.cat + fw\*   (FN_1, NDIS miniport)  <- install
#   cyw43455null\  cyw43455null.inf + .cat                             (FN_3, null driver)    <- install
#   cyw43455sdio\  cyw43455sdio.sys + .inf + .cat                      (FN_2, optional F2 transport;
#                                                                      do NOT install by default)
# -Output is mandatory: under Windows PowerShell 5.1 $PSScriptRoot is empty
# inside param() defaults (see drivers/wifi-cyw43455/docs/BUILD.md).
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$Output,
    [string]$Source = '',
    [string]$WdkRoot = "${env:ProgramFiles(x86)}\Windows Kits\10",
    [string]$SdkVersion = '10.0.26100.0',
    [string]$WdkVersion = '10.0.26100.0',
    [ValidateSet('Debug', 'Release')]
    [string]$Configuration = 'Release',
    [switch]$NoDiag,
    [switch]$Analyze,
    [switch]$KeepWork,
    [string]$CertificateThumbprint = ''
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

if (!$Source) { $Source = $PSScriptRoot }
$Source = [IO.Path]::GetFullPath($Source)
$Output = [IO.Path]::GetFullPath($Output)

$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
if (!(Test-Path $vswhere)) { throw 'Visual Studio with ARM64 C++ tools is required.' }
$vs = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.ARM64 -property installationPath
if (!$vs) { throw 'Visual Studio ARM64 C++ tools were not found.' }
$init = 'call "' + $vs + '\VC\Auxiliary\Build\vcvarsall.bat" amd64_arm64 ' + $SdkVersion + ' >nul'

$km = Join-Path $WdkRoot "Include\$WdkVersion\km"
$shared = Join-Path $WdkRoot "Include\$WdkVersion\shared"
$kmLib = Join-Path $WdkRoot "Lib\$WdkVersion\km\arm64"
$inf2cat = Join-Path $WdkRoot "bin\$WdkVersion\x86\Inf2Cat.exe"
$sign = Join-Path $WdkRoot "bin\$SdkVersion\x64\signtool.exe"

function Require-File([string]$Path) {
    if (!(Test-Path -LiteralPath $Path -PathType Leaf)) { throw "Missing build prerequisite: $Path" }
}
foreach ($f in @("$km\ntddk.h", "$km\ndis.h", "$km\ntddsd.h", "$km\sddef.h", "$shared\windot11.h",
                 "$kmLib\ntoskrnl.lib", "$kmLib\hal.lib", "$kmLib\ndis.lib", "$kmLib\sdbus.lib",
                 "$kmLib\BufferOverflowFastFailK.lib", $inf2cat)) { Require-File $f }
if ($CertificateThumbprint) {
    if ($CertificateThumbprint -notmatch '^[0-9A-Fa-f]{40}$') { throw 'CertificateThumbprint must be a SHA-1 thumbprint.' }
    Require-File $sign
}

function Invoke-Vc([string]$Command, [string]$What) {
    & cmd.exe /d /s /c ($init + ' && ' + $Command)
    if ($LASTEXITCODE) { throw "$What failed (exit $LASTEXITCODE)" }
}

function Set-PackageIdentity([string]$Directory) {
    # Windows deduplicates driver packages by INF content; stamp the binary
    # hashes into the INF so every rebuild is a distinct package.
    $identity = @("; Build configuration: $Configuration$(if ($NoDiag) { ' (no diag)' })")
    foreach ($file in Get-ChildItem $Directory -File | Where-Object Extension -in '.sys' | Sort-Object Name) {
        $identity += "; $($file.Name) SHA256: $((Get-FileHash $file.FullName -Algorithm SHA256).Hash)"
    }
    foreach ($inf in Get-ChildItem $Directory -Filter *.inf) {
        $contents = [IO.File]::ReadAllText($inf.FullName).TrimEnd() + "`r`n" + ($identity -join "`r`n") + "`r`n"
        [IO.File]::WriteAllText($inf.FullName, $contents, [Text.Encoding]::Unicode)
    }
}

function Get-PeMachine([string]$Path) {
    $b = [IO.File]::ReadAllBytes($Path)
    $pe = [BitConverter]::ToInt32($b, 0x3C)
    return ('0x{0:X4}' -f [BitConverter]::ToUInt16($b, $pe + 4))
}

$work = Join-Path $Output ('.work\' + [Guid]::NewGuid().ToString('N'))
New-Item $work -ItemType Directory -Force | Out-Null
Copy-Item (Join-Path $Source 'src\*') $work

$diag = if ($NoDiag) { '/DCYW_ENABLE_DIAG=0' } else { '/DCYW_ENABLE_DIAG=1' }
$opt = if ($Configuration -eq 'Debug') { '/Od /DDBG=1' } else { '/O2 /DDBG=0' }
$common = 'cl /nologo /TC /W4 /WX /kernel /Zi /Gy /GS /guard:cf- /external:anglebrackets /external:W0 ' + $opt +
    ' /D_ARM64_ /DARM64 /DWINNT=1 /D_ARM64_WINAPI_PARTITION_DESKTOP_SDK_AVAILABLE=1' +
    ' /DNTDDI_VERSION=0x0A000008 /D_WIN32_WINNT=0x0A00 ' + $diag +
    ' /I"' + $km + '" /I"' + $shared + '" /I"' + $work + '"'
if ($Analyze) { $common = $common.Replace(' /WX', '') + ' /analyze /analyze:external-' }
$link = 'link /nologo /DRIVER /SUBSYSTEM:NATIVE,10.00 /ENTRY:GsDriverEntry /MACHINE:ARM64 /DEBUG /INCREMENTAL:NO' +
    ' /OPT:REF /OPT:ICF /LIBPATH:"' + $kmLib + '"'
$rc = 'rc /nologo /i"' + $km + '" /i"' + $shared + '"'

Push-Location $work
try {
    # NDIS 6.30 Native 802.11 miniport (binds FN_1)
    $mini = 'cyw43455.c sdio.c chip.c fwil.c oid.c oidx.c config.c diag.c'
    Invoke-Vc ($common + ' /DNDIS_MINIPORT_DRIVER /DNDIS630_MINIPORT /DNDIS_WDM=1 /Fdcyw43455.pdb /c ' + $mini) 'cyw43455 compile'
    Invoke-Vc ($rc + ' /fo cyw43455.res cyw43455.rc') 'cyw43455 resources'
    Invoke-Vc ($link + ' /OUT:cyw43455.sys /PDB:cyw43455.pdb ' + $mini.Replace('.c', '.obj') +
               ' cyw43455.res ndis.lib sdbus.lib ntoskrnl.lib hal.lib BufferOverflowFastFailK.lib') 'cyw43455 link'

    # Optional SDIO function transport (plain WDM; FN_2 only with UseF2Transport=1)
    Invoke-Vc ($common + ' /Fdcyw43455sdio.pdb /c cyw43455sdio.c') 'cyw43455sdio compile'
    Invoke-Vc ($rc + ' /fo cyw43455sdio.res cyw43455sdio.rc') 'cyw43455sdio resources'
    Invoke-Vc ($link + ' /OUT:cyw43455sdio.sys /PDB:cyw43455sdio.pdb cyw43455sdio.obj cyw43455sdio.res' +
               ' sdbus.lib ntoskrnl.lib hal.lib BufferOverflowFastFailK.lib') 'cyw43455sdio link'
} finally {
    Pop-Location
}

$packages = @(
    @{ Name = 'cyw43455';     Sys = 'cyw43455.sys';     Inf = 'cyw43455.inf';     Fw = $true  },
    @{ Name = 'cyw43455sdio'; Sys = 'cyw43455sdio.sys'; Inf = 'cyw43455sdio.inf'; Fw = $false },
    @{ Name = 'cyw43455null'; Sys = $null;              Inf = 'cyw43455null.inf'; Fw = $false }
)
foreach ($p in $packages) {
    $stage = Join-Path $work ('pkg-' + $p.Name)
    New-Item $stage -ItemType Directory -Force | Out-Null
    Copy-Item (Join-Path $Source ('inf\' + $p.Inf)) $stage
    if ($p.Sys) {
        Copy-Item (Join-Path $work $p.Sys) $stage
        if ($CertificateThumbprint) {
            & $sign sign /fd SHA256 /s My /sha1 $CertificateThumbprint (Join-Path $stage $p.Sys)
            if ($LASTEXITCODE) { throw "$($p.Sys) signing failed" }
        }
    }
    if ($p.Fw) {
        New-Item (Join-Path $stage 'fw') -ItemType Directory -Force | Out-Null
        Copy-Item (Join-Path $Source 'fw\*') (Join-Path $stage 'fw')
    }
    Set-PackageIdentity $stage
    & $inf2cat "/driver:$stage" /os:10_GE_ARM64
    if ($LASTEXITCODE) { throw "$($p.Name) catalog generation failed" }
    $cat = Join-Path $stage ([IO.Path]::GetFileNameWithoutExtension($p.Inf) + '.cat')
    if ($CertificateThumbprint) {
        & $sign sign /fd SHA256 /s My /sha1 $CertificateThumbprint $cat
        if ($LASTEXITCODE) { throw "$($p.Name) catalog signing failed" }
    }
    $dest = Join-Path $Output $p.Name
    if (Test-Path $dest) { Remove-Item $dest -Recurse -Force }
    New-Item $dest -ItemType Directory -Force | Out-Null
    Copy-Item "$stage\*" $dest -Recurse -Force
    if ($p.Sys) { Copy-Item (Join-Path $work ([IO.Path]::ChangeExtension($p.Sys, '.pdb'))) $dest -Force }
}

Write-Host ''
Write-Host "Packages in $Output"
foreach ($f in Get-ChildItem $Output -Recurse -File | Where-Object { $_.FullName -notlike '*\.work\*' }) {
    $machine = if ($f.Extension -eq '.sys') { ' machine=' + (Get-PeMachine $f.FullName) } else { '' }
    Write-Host ('  {0,-48} {1,10:N0} bytes{2}' -f $f.FullName.Substring($Output.Length + 1), $f.Length, $machine)
}
if (!$KeepWork) { Remove-Item (Join-Path $Output '.work') -Recurse -Force -ErrorAction SilentlyContinue }
