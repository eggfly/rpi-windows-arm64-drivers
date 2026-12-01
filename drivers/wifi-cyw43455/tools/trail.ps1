# SPDX-License-Identifier: GPL-3.0-or-later
# Dump the cyw43455 service-key diagnostics (HKLM\...\Services\cyw43455):
# named Diag* values, then the 64-entry OID trail (DiagOid00..63) in ring order
# starting at DiagTrailNext. Each entry: OID, kind (q = query, s = set,
# m = method) and the NDIS status returned. Run elevated; read-only apart from
# deleting a stale DiagOidNext value.
$p = 'HKLM:\SYSTEM\CurrentControlSet\Services\cyw43455'
Remove-ItemProperty $p -Name DiagOidNext -EA 0
$k = Get-ItemProperty $p
$k.PSObject.Properties | ? { $_.Name -like 'Diag*' -and $_.Name -notmatch '^DiagOid[0-9]+$' -and $_.Name -notlike 'DiagSvc*' } |
  % { '{0} = {1} (0x{2:X8})' -f $_.Name, $_.Value, ([uint32]([int64]$_.Value -band 0xFFFFFFFF)) } 2>$null
$next = [int]$k.DiagTrailNext
$names = 0..63 | % { 'DiagOid{0:D2}' -f (($next + $_) % 64) }
foreach ($n in $names) {
  $v = $k.$n
  if ($v -is [byte[]] -and $v.Length -ge 12) {
    '{0} oid=0x{1:X8} kind={2} status=0x{3:X8}' -f $n, [BitConverter]::ToUInt32($v,0), ('q','s','m')[[BitConverter]::ToUInt32($v,4)], [BitConverter]::ToUInt32($v,8)
  }
}
