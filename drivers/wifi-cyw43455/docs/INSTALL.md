# Installing wifi-cyw43455

> Read [DESIGN.md](DESIGN.md) section 3 first. The single most important
> rule: **never install a driver on `FN_2`**. If the Wi-Fi functions
> disappear from Device Manager, the cure is a cold boot (remove power).

The generic steps (Fast Startup off, Secure Boot off, test signing on, test
certificate) are in [`../../../docs/INSTALL.md`](../../../docs/INSTALL.md); do
those first. Commands below are run from the repository root.

## 0. Prerequisites on the target

1. Windows 11 ARM64 booting with **rpi5-uefi** patched as described in
   [`uefi/README.md`](../../../uefi/README.md). Check that the chip is enumerated:

   ```powershell
   Get-PnpDevice | ? InstanceId -like 'SD\VID_02D0*' | ft Status,Problem,InstanceId
   ```

   You need `SD\VID_02D0&PID_4345&FN_1`, `FN_2` and `FN_3`. If they are
   missing, run `drivers\wifi-cyw43455\tools\wifi_diag.ps1` - the driver cannot
   help yet.
2. **Fast Startup off**, so that a "shutdown" really powers the chip down and
   a boot starts from a clean card (see the generic guide).
3. **Secure Boot off, test signing on**, and the test certificate from
   `tools\new_test_cert.ps1` trusted on the target (see the generic guide). It
   creates `CN=CYW43455 Test Driver Signing`, which is the subject
   `install.ps1` looks for by default (`-CertSubject` to override).

## 1. Install

Copy the `-Output` directory produced by `build.ps1` (or a release archive
with the same layout) and a checkout of this repository (at least `tools\` and
`drivers\wifi-cyw43455\tools\`) to the target, then elevated:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File drivers\wifi-cyw43455\tools\install.ps1 -Dir C:\path\to\Build
```

The script signs `cyw43455.sys`, regenerates and signs the catalogs, and runs
`pnputil /add-driver <inf> /install` for **`cyw43455null.inf`** (FN_3) and
**`cyw43455.inf`** (FN_1, miniport + firmware to
`%SystemRoot%\System32\drivers\brcm\`). It does **not** install
`cyw43455sdio.inf`.

Manual equivalent:

```bat
pnputil /add-driver C:\path\to\Build\cyw43455null\cyw43455null.inf /install
pnputil /add-driver C:\path\to\Build\cyw43455\cyw43455.inf /install
```

No reboot is needed. After a few seconds:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File drivers\wifi-cyw43455\tools\read_diag.ps1
netsh wlan show interfaces
```

Expect `DiagSvcStage` = 120 (miniport ready) right after install and 130 once
Windows has scanned; a "Wi-Fi" adapter appears and networks show up in the
taskbar.

## 2. Connect

Use the Windows UI, or a profile:

```bat
netsh wlan add profile filename=MyAP.xml
netsh wlan connect name=MyAP
```

Tested: WPA2-Personal (AES-CCMP) on 2.4 GHz.

## 3. Things to avoid

| Don't | Why |
|---|---|
| Install any driver (including a null driver) on `FN_2` | sdbus polls F2 IORdy for ~96 s at START, fails, re-initialises the card at 3.3 V and loses the chip until a cold boot |
| `pnputil /restart-device`, disable/enable, or uninstall the running FN_1 adapter while experimenting | same re-initialisation path; `pnputil /add-driver ... /install` over the running driver has been fine since v1.0.2.2, but restarting is not |
| Run `drivers\wifi-cyw43455\tools\wifi_diag.ps1 -Trace` while the chip is enumerated | the trace restarts the SD host |
| Rely on warm reboots to recover | WL_REG_ON is never toggled on Windows; remove power |

## 4. Uninstall

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File drivers\wifi-cyw43455\tools\install.ps1 -Uninstall
```

Removes every package whose original name is `cyw43455*.inf`. Firmware files
under `drivers\brcm` are left in place. Afterwards you may want
`tools\new_test_cert.ps1 -Remove` and `bcdedit /set testsigning off`.

## 5. Registry settings

All optional, in the adapter's driver key
`HKLM\SYSTEM\CurrentControlSet\Control\Class\{4d36e972-e325-11ce-bfc1-08002be10318}\<nnnn>`.
The first five are on the Advanced tab in Device Manager. Disable/enable the
adapter (or reboot) for them to take effect - mind section 3.

| Value | Default | Meaning |
|---|---|---|
| `CountryCode` | empty | ISO 3166 alpha-2 (or Broadcom `XX`/`XZ`). Empty = no `country` iovar; the NVRAM/firmware worldwide default is kept. |
| `MacAddress` | empty | Permanent MAC (12 hex digits, `:` or `-` allowed), injected into NVRAM like a brcmfmac platform MAC. The chip OTP only holds the Broadcom placeholder; on Raspberry Pi the real WLAN MAC is supplied by the Pi firmware (under Linux: `cat /sys/class/net/wlan0/address`). Set this to use it. |
| `NetworkAddress` | empty | Standard NDIS override of the current address (`cur_etheraddr`). |
| `BoardType` | empty | NVRAM/firmware board suffix, e.g. `raspberrypi,5-model-b` -> tries `brcmfmac43455-sdio.raspberrypi,5-model-b.txt` first. |
| `InterruptMode` | 2 | 0 poll only (10 ms); 1 F2 callback + poll; 2 F1 + F2 callbacks + poll. |
| `PowerSave` | 0 | `BRCMF_C_SET_PM` after connect: 0 off (most robust on SDIO), 2 PM_FAST. |
| `CountryRev` | -1 | CLM regrev, -1 = firmware choice. |
| `Mpc` | 0 | Firmware minimum power consumption. |
| `FirmwareDirectory` | `\SystemRoot\System32\drivers\brcm` | Where firmware, NVRAM and CLM are loaded from. |
| `FirmwareBaseName` | empty | Override the chip-table base name. |
| `SdioBusWidth` | 0 | 0 = sdbus default, 1 or 4. |
| `SdioClockKHz` | 0 | 0 = sdbus default; e.g. 25000 to rule out signal integrity problems. |
| `SdioRetries` | 2 | Retries for register access (CMD52 / F1 CMD53); FIFO data is never retried. |
| `F2ReadyTimeoutMs` | 3000 | Like brcmfmac `BRCMF_WAIT_F2RDY`. |
| `ClockTimeoutMs` | 1000 | ALP/HT availability wait. |
| `VerifyDownload` | 1 | Read back firmware and NVRAM after download. |
| `UseF2Transport` | 0 | 1 = send F2 traffic through `cyw43455sdio` on FN_2 (experimental; see DESIGN.md). |
| `TransportWaitMs` | 10000 | How long to wait for the `cyw43455sdio` transport when it is used. |
| `DiagEnable` | 1 | Write `Diag*` values. |
| `GeneratedMacAddress` | (written by driver) | Stable generated locally administered MAC; delete to regenerate. |

## 6. Firmware

`cyw43455.inf` installs everything in `fw\` to
`%SystemRoot%\System32\drivers\brcm\`. Lookup order (as in brcmfmac):

1. `<FirmwareDirectory>\<base>.<BoardType>.{bin,txt,clm_blob}` (only if `BoardType` is set)
2. `<FirmwareDirectory>\<base>.{bin,txt,clm_blob}`

| Chip id | Rev | Base name |
|---|---|---|
| 0x4345 | 6-8, >= 10 (CM5 is rev 6, "BCM4345/6") | `brcmfmac43455-sdio` (Pi 5, CM5, Pi 4, CM4, Pi 3B+) |
| 0x4345 | 9 | `brcmfmac43456-sdio` (not shipped) |
| 43454 | 6 | `brcmfmac43455-sdio` |
| 43430 | 0 / 1 / >= 2 | `brcmfmac43430a0-sdio` / `brcmfmac43430-sdio` (Pi 3B, Zero W) / `brcmfmac43430b0-sdio` |
| 43439 | all | `brcmfmac43439-sdio` (not shipped) |

A missing CLM blob is not fatal (channels may be restricted); missing firmware
or NVRAM fails cleanly at stage 60 / 70. The files actually used are reported
in `DiagFirmware` / `DiagNvram` / `DiagClm`. To use a newer firmware, copy
`brcmfmac43455-sdio.*` from a current Raspberry Pi OS (`/lib/firmware/brcm`,
`/lib/firmware/cypress`) over `fw\` and rebuild (mind the licence terms in
`fw\WHENCE`).
