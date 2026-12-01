# SPDX-License-Identifier: MIT
# Write the DWC2 driver state to -Out (default C:\pi5setup\usb\status.txt) and
# print a short summary. Read-only; safe to run at any time.
#   powershell -NoProfile -ExecutionPolicy Bypass -File status.ps1 [-Full]
[CmdletBinding()]
param([string]$Out = 'C:\pi5setup\usb\status.txt', [switch]$Full)
New-Item (Split-Path $Out) -ItemType Directory -Force | Out-Null
$k = 'HKLM:\SYSTEM\CurrentControlSet\Services\dwc2hcd\Parameters'
$lines = @("# $(Get-Date -Format s)")
foreach ($d in Get-PnpDevice -ErrorAction SilentlyContinue | Where-Object { $_.InstanceId -like 'ACPI\RPI101A\*' }) {
    $p = (Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName DEVPKEY_Device_ProblemCode -ErrorAction SilentlyContinue).Data
    $svc = (Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName DEVPKEY_Device_Service -ErrorAction SilentlyContinue).Data
    $lines += "device $($d.InstanceId) status=$($d.Status) problem=$p service=$svc"
}
if (Test-Path $k) {
    $item = Get-Item $k
    foreach ($n in ($item.GetValueNames() | Sort-Object)) {
        $v = $item.GetValue($n)
        if ($v -is [int]) { $lines += ('{0} = 0x{1:X8} ({2})' -f $n, $v, $v) }
        elseif ($v -is [byte[]]) { $lines += ('{0} = <{1} bytes>' -f $n, $v.Length) }
        else { $lines += "$n = $v" }
    }
} else { $lines += 'no Parameters key (driver never installed)' }
if ($Full) {
    $lines += '# USB devices'
    $lines += Get-PnpDevice -ErrorAction SilentlyContinue | Where-Object { $_.InstanceId -like 'USB\*' } |
        ForEach-Object { "$($_.Status) $($_.Class) $($_.InstanceId) $($_.FriendlyName)" }
}
$lines | Out-File $Out -Encoding utf8
$lines | Where-Object { $_ -match '^(device|DiagStage|DiagFailStage|DiagStatus|DiagSnpsId|DiagHprt|DisableHardwareAccess|EnableAtBoot|HwAttempt|DiagDriverVersion|DiagCntXferOk|DiagCntXferError|DiagCntAddressOk|DiagCntUsbDeviceAdd) ' }
$sess = 'HKLM:\SYSTEM\CurrentControlSet\Services\dwc2hcd\Parameters\Session'
$armed = if (Test-Path $sess) { (Get-ItemProperty $sess -ErrorAction SilentlyContinue).Enable } else { 0 }
"armed this session: $armed"
