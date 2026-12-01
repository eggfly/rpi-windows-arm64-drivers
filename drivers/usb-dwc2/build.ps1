# SPDX-License-Identifier: MIT
# Build the DWC2 USB host controller driver package (ARM64, KMDF 1.33 + UCX).
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File drivers\usb-dwc2\build.ps1 -Output C:\build\usb-dwc2
#
# Output: <Output>\dwc2hcd\ with dwc2hcd.sys, dwc2hcd.inf, dwc2hcd.cat, dwc2hcd.pdb.
# -Output is mandatory (Windows PowerShell 5.1 has no $PSScriptRoot in param defaults).
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$Output,
    [string]$WdkRoot = "${env:ProgramFiles(x86)}\Windows Kits\10",
    [string]$SdkVersion = '10.0.26100.0',
    [string]$WdkVersion = '10.0.26100.0',
    [string]$KmdfVersion = '1.33',
    # UCX headers/stub. The stub binds only to a UCX with the same major and an
    # equal or higher minor version; 1.4 is the oldest WDK set whose function
    # table matches 1.6 (checked by diffing ucxfuncenum.h).
    [string]$UcxVersion = '1.4',
    [ValidateSet('Debug', 'Release')]
    [string]$Configuration = 'Release',
    [switch]$Analyze,
    [switch]$KeepWork,
    [string]$CertificateThumbprint = ''
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$Output = [IO.Path]::GetFullPath($Output)

$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
if (!(Test-Path $vswhere)) { throw 'vswhere.exe not found: install Visual Studio 2022 with the ARM64 C++ tools.' }
$vs = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.ARM64 -property installationPath
if (!$vs) { throw 'Visual Studio ARM64 C++ tools not found.' }
$vcvars = 'call "' + $vs + '\VC\Auxiliary\Build\vcvarsall.bat" amd64_arm64 ' + $SdkVersion + ' >nul'

$inc = @{
    km     = "$WdkRoot\Include\$WdkVersion\km"
    shared = "$WdkRoot\Include\$WdkVersion\shared"
    kmdf   = "$WdkRoot\Include\wdf\kmdf\$KmdfVersion"
    ucx    = "$WdkRoot\Include\$WdkVersion\km\ucx\$UcxVersion"
}
$lib = @{
    km   = "$WdkRoot\Lib\$WdkVersion\km\arm64"
    kmdf = "$WdkRoot\Lib\wdf\kmdf\arm64\$KmdfVersion"
    ucx  = "$WdkRoot\Lib\$WdkVersion\km\arm64\ucx\$UcxVersion"
}
$inf2cat = "$WdkRoot\bin\$WdkVersion\x86\Inf2Cat.exe"
$signtool = "$WdkRoot\bin\$SdkVersion\x64\signtool.exe"

foreach ($f in @("$($inc.km)\ntddk.h", "$($inc.kmdf)\wdf.h", "$($inc.ucx)\ucxclass.h",
                 "$($lib.km)\ntoskrnl.lib", "$($lib.km)\BufferOverflowFastFailK.lib",
                 "$($lib.kmdf)\WdfDriverEntry.lib", "$($lib.kmdf)\WdfLdr.lib",
                 "$($lib.ucx)\ucxstub.lib", $inf2cat)) {
    if (!(Test-Path -LiteralPath $f -PathType Leaf)) { throw "Missing build prerequisite: $f" }
}
if ($CertificateThumbprint) {
    if ($CertificateThumbprint -notmatch '^[0-9A-Fa-f]{40}$') { throw '-CertificateThumbprint must be a SHA-1 thumbprint.' }
    if (!(Test-Path -LiteralPath $signtool)) { throw "Missing $signtool" }
}

function Invoke-Tool([string]$Command, [string]$Step) {
    & cmd.exe /d /s /c ($vcvars + ' && ' + $Command)
    if ($LASTEXITCODE) { throw "$Step failed (exit $LASTEXITCODE)" }
}

$work = Join-Path $Output ('.work\' + [Guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Force $work | Out-Null
Copy-Item "$here\src\*" $work

$opt = if ($Configuration -eq 'Debug') { '/Od /DDBG=1' } else { '/O2 /DDBG=0' }
$cl = 'cl /nologo /TC /W4 /WX /kernel /Zi /Gy /GS /external:anglebrackets /external:W0 ' + $opt +
      ' /D_ARM64_ /DARM64 /DWINNT=1 /D_ARM64_WINAPI_PARTITION_DESKTOP_SDK_AVAILABLE=1' +
      ' /DNTDDI_VERSION=0x0A000008 /D_WIN32_WINNT=0x0A00 /DNTSTRSAFE_LIB' +
      ' /DKMDF_VERSION_MAJOR=1 /DKMDF_VERSION_MINOR=' + $KmdfVersion.Split('.')[1] +
      ' /I"' + $inc.km + '" /I"' + $inc.shared + '" /I"' + $inc.kmdf + '" /I"' + $inc.ucx + '" /I"' + $work + '"'
if ($Analyze) { $cl = $cl.Replace(' /WX', '') + ' /analyze /analyze:external-' }
$sources = 'driver.c hw.c hcd.c iso.c xfer.c usbdevice.c controller.c roothub.c diag.c power.c'
$objects = $sources.Replace('.c', '.obj')
$link = 'link /nologo /DRIVER /SUBSYSTEM:NATIVE,10.00 /ENTRY:FxDriverEntry /MACHINE:ARM64 /DEBUG' +
        ' /INCREMENTAL:NO /OPT:REF /OPT:ICF /OUT:dwc2hcd.sys /PDB:dwc2hcd.pdb ' + $objects + ' dwc2hcd.res' +
        ' /LIBPATH:"' + $lib.kmdf + '" /LIBPATH:"' + $lib.ucx + '" /LIBPATH:"' + $lib.km + '"' +
        ' WdfDriverEntry.lib WdfLdr.lib ucxstub.lib ntoskrnl.lib hal.lib ntstrsafe.lib BufferOverflowFastFailK.lib'

Push-Location $work
try {
    Invoke-Tool ($cl + ' /Fddwc2hcd.pdb /c ' + $sources) 'compile'
    Invoke-Tool ('rc /nologo /i"' + $inc.shared + '" /fo dwc2hcd.res dwc2hcd.rc') 'resources'
    Invoke-Tool $link 'link'
} finally {
    Pop-Location
}

$stage = Join-Path $work 'pkg'
New-Item -ItemType Directory -Force $stage | Out-Null
Copy-Item "$work\dwc2hcd.sys" $stage
Copy-Item "$here\inf\dwc2hcd.inf" $stage
if ($CertificateThumbprint) {
    & $signtool sign /fd SHA256 /s My /sha1 $CertificateThumbprint "$stage\dwc2hcd.sys"
    if ($LASTEXITCODE) { throw 'signing dwc2hcd.sys failed' }
}
# Windows deduplicates driver packages by INF content: record the binary hash
# so every rebuild is a distinct package.
$hash = (Get-FileHash "$stage\dwc2hcd.sys" -Algorithm SHA256).Hash
$infText = [IO.File]::ReadAllText("$stage\dwc2hcd.inf").TrimEnd() +
           "`r`n; Build: $Configuration, UCX $UcxVersion, KMDF $KmdfVersion`r`n; dwc2hcd.sys SHA256: $hash`r`n"
[IO.File]::WriteAllText("$stage\dwc2hcd.inf", $infText, [Text.Encoding]::Unicode)

& $inf2cat "/driver:$stage" /os:10_GE_ARM64
if ($LASTEXITCODE) { throw 'Inf2Cat failed' }
if ($CertificateThumbprint) {
    & $signtool sign /fd SHA256 /s My /sha1 $CertificateThumbprint "$stage\dwc2hcd.cat"
    if ($LASTEXITCODE) { throw 'signing dwc2hcd.cat failed' }
}

$dest = Join-Path $Output 'dwc2hcd'
if (Test-Path $dest) { Remove-Item $dest -Recurse -Force }
New-Item -ItemType Directory -Force $dest | Out-Null
Copy-Item "$stage\*" $dest
Copy-Item "$work\dwc2hcd.pdb" $dest

Write-Host ''
Write-Host "Package in $dest"
foreach ($f in Get-ChildItem $dest -File) {
    $extra = ''
    if ($f.Extension -eq '.sys') {
        $b = [IO.File]::ReadAllBytes($f.FullName)
        $pe = [BitConverter]::ToInt32($b, 0x3C)
        $extra = ' machine=0x{0:X4} sha256={1}' -f [BitConverter]::ToUInt16($b, $pe + 4),
                 (Get-FileHash $f.FullName -Algorithm SHA256).Hash
    }
    Write-Host ('  {0,-16} {1,9:N0} bytes{2}' -f $f.Name, $f.Length, $extra)
}
if (!$KeepWork) { Remove-Item (Join-Path $Output '.work') -Recurse -Force -ErrorAction SilentlyContinue }
