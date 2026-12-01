# SPDX-License-Identifier: MIT
# Read the BCM2712 pinctrl/GPIO state that the Pi5BcmGpio driver of the Windows
# image publishes once a second as the BcmGpioDiagnostics registry value under
# ACPI\RPI1020\<uid>\Device Parameters (no extra driver needed). Prints the
# mux / pull / level / direction of GPIO28-35 (WL_ON, BT_ON, SDIO2 CMD/CLK/D0-3).
# Expected on D0 with the UEFI patch: gpio28/29 out=1, gpio30-35 mux=1.
# D0 layout (bcm2712-gpio/layout.c): pin index i in [1,2,3,4,10..15,18..35]; mux nibble at bit i*4;
# pull at word 4+(i+5)/15, bit ((i+5)%15)*2 (0 none, 1 down, 2 up).
$main=@(1,2,3,4,10,11,12,13,14,15,18,19,20,21,22,23,24,25,26,27,28,29,30,31,32,33,34,35)
foreach($u in 0,1){
 $b=(Get-ItemProperty "HKLM:\SYSTEM\CurrentControlSet\Enum\ACPI\RPI1020\$u\Device Parameters" -EA 0).BcmGpioDiagnostics
 if(!$b){ "uid ${u}: no BcmGpioDiagnostics"; continue }
 $w=@(0..11 | % { [BitConverter]::ToUInt32($b,88+$_*4) })
 "uid=$u rev=$([BitConverter]::ToUInt32($b,8)) data=0x{0:x} dir=0x{1:x} ioOwned=0x{2:x} fnOwned=0x{3:x}" -f [BitConverter]::ToUInt64($b,24),[BitConverter]::ToUInt64($b,32),[BitConverter]::ToUInt64($b,40),[BitConverter]::ToUInt64($b,56)
 "muxpull " + (($w | % { "{0:x8}" -f $_ }) -join ' ')
 if($u -eq 0){ foreach($p in 28,29,30,31,32,33,34,35){ $i=$main.IndexOf($p); $mux=($w[[int][math]::Floor($i/8)] -shr (($i%8)*4)) -band 15; $pl=$i+5; $pull=($w[4+[int][math]::Floor($pl/15)] -shr (($pl%15)*2)) -band 3
   "  gpio$p mux=$mux pull=$(@('none','down','up','?')[$pull]) level=$(([BitConverter]::ToUInt64($b,24) -shr $p) -band 1) dir=$(if(([BitConverter]::ToUInt64($b,32) -shr $p) -band 1){'in'}else{'out'})" } }
}
