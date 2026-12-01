# SPDX-License-Identifier: GPL-3.0-or-later
# Dump the CYW43455 driver's staged diagnostics (Diag* values) and the state of
# the three SDIO function devices. Read-only; safe to run any time.
#   powershell -NoProfile -ExecutionPolicy Bypass -File read_diag.ps1
[Console]::OutputEncoding = [Text.Encoding]::UTF8
$ErrorActionPreference = 'Continue'

$stages = @{
    10 = 'DriverEntry / MiniportInitialize'; 20 = 'sdbus interface'; 30 = 'F1 enable'
    40 = 'chip id'; 50 = 'ALP clock / cores / PMU / RAM size'; 60 = 'firmware download'
    70 = 'NVRAM download'; 80 = 'HT clock + F2 ready'; 90 = 'CLM'; 100 = 'firmware version'
    110 = 'MAC address'; 120 = 'miniport ready'; 130 = 'scan results'; 140 = 'connected'
}

Write-Host '== SDIO function devices (SD\VID_02D0*) =='
Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue |
    Where-Object { $_.InstanceId -like 'SD\VID_02D0*' } |
    Format-Table -AutoSize Status, Problem, FriendlyName, InstanceId | Out-String -Width 220 | Write-Host

function Show-Key([string]$Path, [string]$Title) {
    $p = Get-ItemProperty -Path $Path -ErrorAction SilentlyContinue
    if (!$p) { return }
    $names = $p.PSObject.Properties.Name | Where-Object { $_ -like 'Diag*' -or $_ -eq 'GeneratedMacAddress' }
    if (!$names) { return }
    Write-Host "== $Title ($Path) =="
    foreach ($n in $names | Sort-Object) {
        $v = $p.$n
        if ($v -is [int] -or $v -is [uint32] -or $v -is [long]) {
            $u = [uint32]([int64]$v -band 0xFFFFFFFF)
            $extra = ''
            if ($n -in 'DiagStage', 'DiagFailStage', 'DiagF1Stage' -and $stages.ContainsKey([int]$u)) { $extra = '  ' + $stages[[int]$u] }
            if ($n -eq 'DiagChipId') { $extra = ('  (expect 0x4345 for CYW43455)') }
            Write-Host ('  {0,-20} 0x{1:X8} ({2}){3}' -f $n, $u, $u, $extra)
        } else {
            Write-Host ('  {0,-20} {1}' -f $n, $v)
        }
    }
}

$classes = @{
    'HKLM:\SYSTEM\CurrentControlSet\Control\Class\{4d36e972-e325-11ce-bfc1-08002be10318}' = 'Net (miniport)'
    'HKLM:\SYSTEM\CurrentControlSet\Control\Class\{4d36e97d-e325-11ce-bfc1-08002be10318}' = 'System (optional cyw43455sdio transport)'
}
foreach ($c in $classes.Keys) {
    Get-ChildItem $c -ErrorAction SilentlyContinue | ForEach-Object {
        $p = Get-ItemProperty $_.PSPath -ErrorAction SilentlyContinue
        if ($p -and ($p.PSObject.Properties.Name -contains 'MatchingDeviceId') -and $p.MatchingDeviceId -like 'sd\vid_02d0*') {
            Show-Key $_.PSPath ($classes[$c] + ' ' + $p.MatchingDeviceId)
        }
    }
}
Show-Key 'HKLM:\SYSTEM\CurrentControlSet\Services\cyw43455' 'service'
Write-Host '== firmware directory =='
Get-ChildItem "$env:SystemRoot\System32\drivers\brcm" -ErrorAction SilentlyContinue | Format-Table -AutoSize Name, Length | Out-String | Write-Host
