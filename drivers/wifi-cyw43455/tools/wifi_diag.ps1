# SPDX-License-Identifier: GPL-3.0-or-later
# Layered Wi-Fi bring-up diagnostics for the CYW43455 on Raspberry Pi 5 / CM5
# under Windows 11 ARM64 (rpi5-uefi). Run elevated; can also run at boot as
# SYSTEM from a scheduled task. Answers, in order:
#   L0 firmware   : which RPI_EFI.fd is booted (code-region hash; compare with your build)
#   L1 power      : CYW43455 alive? (Bluetooth on the same chip enumerates)
#   L2 SD host    : \_SB.SDC1 (ACPI\BRCM5D12\1) started by sdbus?
#   L3 SDIO card  : did sdbus enumerate SD\VID_02D0&PID_A9BF/4345&FN_x children?
#   L4 driver     : is a function driver bound to FN_1/FN_2 (Wi-Fi), status/problem code
#   L5 network    : Wi-Fi adapter in NDIS / wlansvc, SSID, IP
# Plus (only with -Trace) an sdbus ETW capture while restarting SDC1, decoded to
# text (why L3 fails).
# WARNING: the trace restarts the Wi-Fi SD host. Only use it while the card is
# NOT enumerated; restarting it under a running driver re-initialises the card
# and the chip can drop off the bus until the next cold boot (drivers/wifi-cyw43455/docs/DESIGN.md).
param([switch]$Trace, [string]$OutDir = "$env:ProgramData\cyw43455\wifi_diag")
$ErrorActionPreference = 'SilentlyContinue'
$dir = $OutDir; New-Item $dir -ItemType Directory -Force | Out-Null
$ts = Get-Date -Format 'yyyyMMdd_HHmmss'; $f = "$dir\$ts.txt"
function W([string]$s){ $s | Out-File $f -Append -Encoding utf8 }
function H([string]$s){ W ""; W "==== $s" }
$sum = [ordered]@{ time = (Get-Date -Format s); boot = (Get-CimInstance Win32_OperatingSystem).LastBootUpTime.ToString('s') }

H 'L0 firmware'
$bootVol = Get-Partition -DiskNumber (Get-Partition -DriveLetter C).DiskNumber -PartitionNumber 1
$fd = ($bootVol.AccessPaths | ? { $_ -like '\\?\Volume*' } | select -First 1) + 'RPI_EFI.fd'
$h = try { $s=[IO.File]::OpenRead($fd); try { ([BitConverter]::ToString([Security.Cryptography.SHA256]::Create().ComputeHash((New-Object IO.BinaryReader($s)).ReadBytes(0x1D0000))) -replace '-','') } finally { $s.Close() } } catch { "ERR $($_.Exception.Message)" }; W "RPI_EFI.fd code-region(0..0x1D0000) sha256 $h  (the variable store after 0x1D0000 changes every boot)"
$sum.uefi = if ($h -like 'FB9C6886*') { 'stock rpi5-uefi v0.3-8 (no Wi-Fi patch)' } else { "code-region sha256 $($h.Substring(0, [Math]::Min(16, $h.Length)))" }
W "SMBIOS BIOS: $((Get-CimInstance Win32_BIOS).SMBIOSBIOSVersion)"

H 'L1 chip power (Bluetooth on same die)'
$bt = Get-PnpDevice -InstanceId 'CYWBTSERIALBUS\*' ; $bt | Format-Table Status,FriendlyName,InstanceId -AutoSize | Out-String -Width 200 | W
$sum.bt = if ($bt | ? Status -eq 'OK') {'OK'} else {'missing'}
Get-PnpDevice -InstanceId 'ACPI\RPI1025\0','ACPI\RPI1024\0','ACPI\RPI1017\0' | Format-Table Status,Problem,FriendlyName,InstanceId -AutoSize | Out-String -Width 200 | W

H 'L2/L3 SD hosts and children'
foreach ($i in 'ACPI\BRCM5D12\0','ACPI\BRCM5D12\1') {
  $d = Get-PnpDevice -InstanceId $i
  $c = (Get-PnpDeviceProperty -InstanceId $i -KeyName DEVPKEY_Device_Children).Data
  W ("{0} status={1} problem={2} children={3}" -f $i,$d.Status,$d.Problem,($c -join ';'))
}
$sum.sdc1 = (Get-PnpDevice -InstanceId 'ACPI\BRCM5D12\1').Status
$sd = Get-PnpDevice | ? { $_.InstanceId -like 'SD\*' }
$sd | Format-Table Status,Present,Problem,Class,FriendlyName,InstanceId -AutoSize | Out-String -Width 250 | W
$wifiFn = $sd | ? { $_.InstanceId -match 'VID_02D0' }
$sum.sdio_functions = if ($wifiFn) { ($wifiFn | % { ($_.InstanceId -split '\\')[1] }) -join ',' } else { 'NONE' }

H 'L4 function drivers'
foreach ($w in $wifiFn) {
  W "-- $($w.InstanceId)"
  Get-PnpDeviceProperty -InstanceId $w.InstanceId | ? KeyName -match 'HardwareIds|CompatibleIds|Service|DriverInfPath|ProblemCode|ProblemStatus|DriverVersion' | % { W ("   {0} = {1}" -f $_.KeyName, ($_.Data -join ', ')) }
}
pnputil /enum-drivers | Select-String -Context 0,6 -Pattern 'cyw|43455|bcm43|brcm|wifi' | % { W $_.ToString() }

H 'L4b driver bring-up stages (DiagStage etc., written by the CYW43455 driver)'
Get-ChildItem 'HKLM:\SYSTEM\CurrentControlSet\Control\Class\{4d36e972-e325-11ce-bfc1-08002be10318}' -EA 0 | % {
  $p = Get-ItemProperty $_.PSPath -EA 0
  if ($p.DriverDesc -match 'CYW|43455|Broadcom|Cypress|Infineon' -or $p.PSObject.Properties.Name -contains 'DiagChipId') {
    W ("{0}  {1}" -f $_.PSChildName, $p.DriverDesc)
    $p.PSObject.Properties | ? Name -like 'Diag*' | % { $v=$_.Value; W ("   {0} = {1}" -f $_.Name, $(if ($v -is [int] -or $v -is [long]) { '0x{0:x8} ({0})' -f [uint32]$v } else { $v })) }
    if ($p.DiagStage) { $sum.diag_stage = $p.DiagStage; $sum.diag_status = ('0x{0:x8}' -f [uint32]$p.DiagStatus) }
  }
}
H 'L5 network'
Get-NetAdapter | Format-Table Name,InterfaceDescription,Status,LinkSpeed,MacAddress -AutoSize | Out-String -Width 220 | W
W (netsh wlan show drivers | Out-String); W (netsh wlan show interfaces | Out-String)
$wl = Get-NetAdapter | ? { $_.InterfaceDescription -match 'CYW|43455|Broadcom|Wi-?Fi|802\.11|Wireless' }
$sum.wifi_adapter = if ($wl) { "$($wl.Name) $($wl.Status)" } else { 'NONE' }
ipconfig | Out-String | W

H 'PnP/kernel events for SD / Wi-Fi (last boot)'
Get-WinEvent -LogName 'Microsoft-Windows-Kernel-PnP/Configuration' -MaxEvents 3000 |
  ? { $_.TimeCreated -ge (Get-CimInstance Win32_OperatingSystem).LastBootUpTime -and $_.Message -match 'BRCM5D12|VID_02D0|SD\\|cyw|43455' } |
  % { W ("{0:s} {1} {2}" -f $_.TimeCreated, $_.Id, ($_.Message -replace '\s+',' ')) }
Get-WinEvent -FilterHashtable @{LogName='System'; StartTime=(Get-CimInstance Win32_OperatingSystem).LastBootUpTime} |
  ? { $_.ProviderName -match 'sdbus|sdstor|SD|cyw|wlan|Pi5Board' } | % { W ("{0:s} {1} {2} {3}" -f $_.TimeCreated,$_.Id,$_.ProviderName,($_.Message -replace '\s+',' ')) }

if ($Trace) {
  H 'sdbus ETW while restarting SDC1 (decoded, SDC1-related lines)'
  $etl = "$dir\$ts.sdbus.etl"
  logman start cywsdbus -p Microsoft-Windows-SDBus 0xFFFFFFFFFFFFFFFF 0xFF -o $etl -ets | Out-Null
  pnputil /restart-device 'ACPI\BRCM5D12\1' | Out-Null
  Start-Sleep 6
  logman stop cywsdbus -ets | Out-Null
  $ev = Get-WinEvent -Path $etl -Oldest
  W "events: $($ev.Count)"
  # keep only events not about the TF card host (SDC0 = BRCM5D12\0) when the payload says which host
  $ev | % { "{0:HH:mm:ss.fff} id={1} {2}" -f $_.TimeCreated, $_.Id, (($_.Message, ($_.Properties | % Value) -join ' ') -replace '\s+',' ') } |
    ? { $_ -match '0x1001100000' -or $_ -notmatch 'SD Host Physical Address' } | Select-Object -First 300 | Out-File $f -Append -Encoding utf8
  $sum.sdbus_events = $ev.Count
  $c = (Get-PnpDeviceProperty -InstanceId 'ACPI\BRCM5D12\1' -KeyName DEVPKEY_Device_Children).Data
  $sum.sdc1_children_after_restart = if ($c) { $c -join ';' } else { 'NONE' }
}

$line = ($sum.GetEnumerator() | % { "$($_.Key)=$($_.Value)" }) -join ' | '
H 'SUMMARY'; W $line
$line | Out-File "$dir\latest_summary.txt" -Encoding utf8
Copy-Item $f "$dir\latest.txt" -Force
Get-ChildItem $dir -Filter '20*.txt' | Sort-Object Name -Descending | Select-Object -Skip 20 | Remove-Item -Force
Get-ChildItem $dir -Filter '*.etl' | Sort-Object Name -Descending | Select-Object -Skip 5 | Remove-Item -Force
$line
