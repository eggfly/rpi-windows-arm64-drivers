# SPDX-License-Identifier: MIT
# Install the Pi5Mailbox power-control build (0.1.0.17) next to the original package, with an
# offline rollback record. Run elevated on the CM5. Does NOT reboot.
#
#   install_pi5mailbox_power.ps1 -Dir <dir with Pi5Mailbox.sys + pi5mailbox.inf> -Boot P:\ [-WhatIf]
#   install_pi5mailbox_power.ps1 -Rollback            # online rollback (ImagePath back to the old folder), then reboot
#
# Pi5Mailbox is a BOOT-START driver (StartType 0, run from the driver store). Safety:
#  * refuses unless the running binary is the known 0.1.0.16 (SHA256 8398C7E7...2EC25E) and test signing is on;
#  * embeds a test signature in Pi5Mailbox.sys (boot drivers are checked by winload through the
#    EMBEDDED signature, a catalog alone is not enough) and verifies it before touching PnP;
#  * pnputil /add-driver keeps the original package (and its folder) in the driver store;
#  * writes PI5MBX_RB.TXT (old/new driver-store folder, hashes, file sizes) to the PI5BOOT FAT volume
#    and to C:\pi5setup\usb, so a machine that no longer boots can be rolled back offline with
#    offline_rollback_imagepath.py (one 32-byte in-place write in the SYSTEM hive).
[CmdletBinding()]
param(
    [string]$Dir = '',
    [string]$Boot = '',
    [switch]$Rollback,
    [switch]$WhatIf,
    [string[]]$CertSubject = @('CN=CM5 Test Driver Signing', 'CN=CYW43455 Test Driver Signing'),
    [string]$LogDir = 'C:\pi5setup\usb'
)
$ErrorActionPreference = 'Stop'
$OrigSha = '8398C7E7E90415A8A1FDC852C7D8C4B3AE5620B7B9DD60ED9D9388816D2EC25E'
$Svc = 'HKLM:\SYSTEM\CurrentControlSet\Services\Pi5Mailbox'
New-Item $LogDir -ItemType Directory -Force | Out-Null
$log = Join-Path $LogDir 'pi5mbx_install.log'
function L([string]$m) { "$(Get-Date -Format s) $m" | Out-File $log -Append -Encoding utf8; $m }
function Resolve-ImagePath([string]$p) {
    $p = $p -replace '^\\SystemRoot', $env:SystemRoot -replace '^\\\?\?\\', ''
    if ($p -match '^(?i)system32\\') { $p = Join-Path $env:SystemRoot $p }
    $p
}
function Folder-Hash([string]$p) {
    if ($p -match '(?i)pi5mailbox\.inf_arm64_([0-9a-f]{16})\\') { $Matches[1].ToLower() } else { $null }
}

$img = (Get-ItemProperty $Svc).ImagePath
$cur = Resolve-ImagePath $img
L "ImagePath now: $img"

if ($Rollback) {
    $rb = Join-Path $LogDir 'PI5MBX_RB.TXT'
    if (!(Test-Path $rb)) { throw "no $rb" }
    $old = ((Get-Content $rb) | Where-Object { $_ -like 'OLD_IMAGEPATH=*' }) -replace '^OLD_IMAGEPATH=', ''
    if (!$old) { throw 'OLD_IMAGEPATH missing in record' }
    if ((Get-FileHash (Resolve-ImagePath $old) -Algorithm SHA256).Hash -ne $OrigSha) { throw "old binary not found intact at $old" }
    Set-ItemProperty $Svc -Name ImagePath -Value $old -Type ExpandString
    L "ImagePath set back to $old; reboot to load the original Pi5Mailbox"
    exit 0
}

# ---------- preflight ----------
if (!$Dir) { throw 'Specify -Dir.' }
$Dir = (Resolve-Path $Dir).Path
$sys = Join-Path $Dir 'Pi5Mailbox.sys'; $inf = Join-Path $Dir 'pi5mailbox.inf'
foreach ($f in $sys, $inf) { if (!(Test-Path $f)) { throw "missing $f" } }
if ((Get-Content $inf -Raw) -notmatch 'DriverVer\s*=\s*[0-9/]+,\s*0\.1\.0\.17') { throw 'INF is not 0.1.0.17' }
if ((bcdedit /enum '{current}' | Out-String) -notmatch 'testsigning\s+Yes') { throw 'Test signing is off.' }
if (!(Test-Path $cur)) { throw "running binary not found: $cur" }
$curSha = (Get-FileHash $cur -Algorithm SHA256).Hash
L "running binary $cur sha256 $curSha size $((Get-Item $cur).Length)"
if ($curSha -ne $OrigSha) { throw 'running Pi5Mailbox.sys is not the known 0.1.0.16 release: stop' }
$oldHash = Folder-Hash $img
if (!$oldHash) { throw 'ImagePath does not point into a pi5mailbox.inf_arm64_<16 hex> driver-store folder' }
$cert = $null
foreach ($s in $CertSubject) { if (!$cert) { $cert = Get-ChildItem Cert:\LocalMachine\My | Where-Object Subject -eq $s | Select-Object -First 1 } }
if (!$cert) { throw 'No test certificate in LocalMachine\My' }
foreach ($store in 'Root', 'TrustedPublisher') {
    if (!(Get-ChildItem "Cert:\LocalMachine\$store" | Where-Object Thumbprint -eq $cert.Thumbprint)) { throw "test cert not in LocalMachine\$store" }
}
if ($Boot -and !(Test-Path (Join-Path $Boot 'RPI_EFI.fd'))) { throw "$Boot is not PI5BOOT (no RPI_EFI.fd)" }
$st = (Get-ItemProperty (Join-Path $Svc 'Parameters') -ErrorAction SilentlyContinue)
L ("Pi5Mailbox diag before: " + (($st.PSObject.Properties | Where-Object Name -like 'Mailbox*' | ForEach-Object { "$($_.Name)=$($_.Value)" }) -join ' '))
if ($WhatIf) { L 'preflight OK (-WhatIf: nothing changed)'; exit 0 }

# ---------- sign (embedded + catalog) ----------
$r = Set-AuthenticodeSignature $sys -Certificate $cert -HashAlgorithm SHA256
L "embed-sign sys: $($r.Status)"
$v = Get-AuthenticodeSignature $sys
if ($v.Status -ne 'Valid' -or $v.SignatureType -ne 'Authenticode') { throw "embedded signature not valid: $($v.Status) $($v.SignatureType)" }
Remove-Item (Join-Path $Dir 'pi5mailbox.cat'), (Join-Path $Dir '*.pdb') -ErrorAction SilentlyContinue
$tmp = Join-Path $env:TEMP 'pi5mailbox.cat'
New-FileCatalog -Path $Dir -CatalogFilePath $tmp -CatalogVersion 2.0 | Out-Null
Move-Item $tmp (Join-Path $Dir 'pi5mailbox.cat') -Force
$r = Set-AuthenticodeSignature (Join-Path $Dir 'pi5mailbox.cat') -Certificate $cert -HashAlgorithm SHA256
L "sign cat: $($r.Status)"
$newSha = (Get-FileHash $sys -Algorithm SHA256).Hash

# ---------- install (original package stays in the store) ----------
L "pnputil /add-driver $inf /install"
pnputil /add-driver $inf /install | Out-String | ForEach-Object { L $_ } | Out-Null
$img2 = (Get-ItemProperty $Svc).ImagePath
$new = Resolve-ImagePath $img2
$newHash = Folder-Hash $img2
L "ImagePath after: $img2"
if (!$newHash -or $newHash -eq $oldHash) { throw 'ImagePath did not move to a new driver-store folder: check pnputil output (nothing will change at reboot)' }
if ((Get-FileHash $new -Algorithm SHA256).Hash -ne $newSha) { throw "new folder binary differs from the signed file" }
if ((Get-FileHash $cur -Algorithm SHA256).Hash -ne $OrigSha) { throw "original binary vanished from $cur" }
$v = Get-AuthenticodeSignature $new
if ($v.Status -ne 'Valid') { throw "installed binary signature: $($v.Status)" }

$rec = @(
    "# Pi5Mailbox 0.1.0.17 install record $(Get-Date -Format s)"
    "OLD_IMAGEPATH=$img"
    "NEW_IMAGEPATH=$img2"
    "OLDHASH=$oldHash"
    "NEWHASH=$newHash"
    "OLD_SHA256=$OrigSha"
    "NEW_SHA256=$newSha"
    "# offline rollback (host): copy \Windows\System32\config\SYSTEM read-only, then"
    "#   python3 offline_rollback_imagepath.py SYSTEM_copy $oldHash $newHash --write SYSTEM_patched"
    "# and write the printed 32 bytes in place at the printed offset of the SYSTEM file on the NTFS volume."
)
$rec | Out-File (Join-Path $LogDir 'PI5MBX_RB.TXT') -Encoding ascii
if ($Boot) { $rec | Out-File (Join-Path $Boot 'PI5MBX_RB.TXT') -Encoding ascii; L "record written to $Boot\PI5MBX_RB.TXT" }
pnputil /enum-drivers | Out-String | ForEach-Object { L $_ } | Out-Null
L 'installed; takes effect at the next (cold) boot. Pi5Mailbox rejects a live restart.'
