# SPDX-License-Identifier: MIT
# Arm / disarm the DWC2 driver for THIS boot session only (run elevated).
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File arm.ps1             # start inert (no register access)
#   powershell -NoProfile -ExecutionPolicy Bypass -File arm.ps1 -Hardware   # start once with register access
#   powershell -NoProfile -ExecutionPolicy Bypass -File arm.ps1 -Disarm     # stop using the device
#
# The driver refuses the device (problem code 31) unless the VOLATILE key
# Parameters\Session with Enable=1 exists. Volatile keys disappear at every
# reboot, so after a crash the next boot never starts the driver.
# -Hardware also sets DisableHardwareAccess=2 (arm once: the driver resets it
# to 1 before its first register access).
[CmdletBinding()]
param([switch]$Hardware, [switch]$Disarm, [string]$LogDir = 'C:\pi5setup\usb')
$ErrorActionPreference = 'Stop'
$id = 'ACPI\RPI101A\0'
New-Item $LogDir -ItemType Directory -Force | Out-Null
$log = Join-Path $LogDir 'arm.log'
function L([string]$m) { "$(Get-Date -Format s) $m" | Out-File $log -Append -Encoding utf8 }

$params = 'SYSTEM\CurrentControlSet\Services\dwc2hcd\Parameters'
$base = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey($params, $true)
if (!$base) { throw 'dwc2hcd is not installed (no Parameters key).' }
try {
    if ($Disarm) {
        if ($base.GetSubKeyNames() -contains 'Session') { $base.DeleteSubKeyTree('Session') }
        L 'disarmed'
    } else {
        if ($base.GetSubKeyNames() -contains 'Session') { $base.DeleteSubKeyTree('Session') }
        $s = $base.CreateSubKey('Session', [Microsoft.Win32.RegistryKeyPermissionCheck]::ReadWriteSubTree,
                                [Microsoft.Win32.RegistryOptions]::Volatile)
        $s.SetValue('Enable', 1, [Microsoft.Win32.RegistryValueKind]::DWord)
        $s.Close()
        if ($Hardware) {
            $base.SetValue('DisableHardwareAccess', 2, [Microsoft.Win32.RegistryValueKind]::DWord)
        }
        L "armed (hardware=$Hardware)"
    }
} finally { $base.Close() }

# re-run AddDevice: restart, falling back to disable + enable
pnputil /restart-device $id | Out-String | ForEach-Object { L $_ }
Start-Sleep 3
$p = (Get-PnpDeviceProperty -InstanceId $id -KeyName DEVPKEY_Device_ProblemCode -ErrorAction SilentlyContinue).Data
if ((!$Disarm -and $p -eq 31) -or ($Disarm -and $p -eq 0)) {
    L "problem=$p after restart, trying disable/enable"
    pnputil /disable-device $id | Out-String | ForEach-Object { L $_ }
    pnputil /enable-device $id | Out-String | ForEach-Object { L $_ }
    Start-Sleep 3
    $p = (Get-PnpDeviceProperty -InstanceId $id -KeyName DEVPKEY_Device_ProblemCode -ErrorAction SilentlyContinue).Data
}
$st = (Get-PnpDevice -InstanceId $id).Status
L "$id status=$st problem=$p"
"$id status=$st problem=$p (31 = refused by the boot gate)"
