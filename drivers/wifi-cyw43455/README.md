# wifi-cyw43455: CYW43455 SDIO Wi-Fi driver for Windows 11 ARM64

[繁體中文](README.zh-TW.md) · [Back to the collection](../../README.md)

An open-source **NDIS 6.30 Native 802.11 (ExtSTA) miniport** for the on-board
Wi-Fi of the Raspberry Pi family - the Infineon/Cypress **CYW43455** on SDIO -
running on **Windows 11 ARM64** through Microsoft's inbox SD bus driver
(`sdbus.sys`). Windows' own WLAN service (`wlansvc`) does scanning, profiles
and the WPA2 handshake, so the adapter shows up and behaves like any other
Wi-Fi adapter in Windows.

> **Unofficial.** This driver is not affiliated with or endorsed by Raspberry
> Pi Ltd, Infineon/Cypress, Broadcom or Microsoft. It is experimental,
> test-signed kernel code: use it on machines you can afford to reinstall.

**Licence of this directory: GPL-3.0-or-later** (see [Licence and credits](#licence-and-credits)).

All paths below are relative to this directory (`drivers/wifi-cyw43455/`)
unless they start with `../../`, which is the repository root.

## Status

Version **1.0.3.8**, verified 2026-11-30 on **Compute Module 5 Lite (BCM2712
D0) + official CM5 IO Board**, Windows 11 ARM64 build **26200**:

| | |
|---|---|
| Firmware 7.45.229 download, CLM, NVRAM | works |
| Scan (Windows UI / `netsh wlan`) | works |
| **WPA2-PSK / AES on 2.4 GHz** (4-way handshake by Windows' wlansvc) | **works** |
| DHCP, normal IP traffic | works |
| Throughput (LAN, 2.4 GHz, 72 Mbps link) | ~30 Mbps down / ~15 Mbps up |
| Stability | 86 MB transferred with 0 errors / 0 discards / 0 SDIO errors |
| **WPA2-PSK / AES on 5 GHz** (2 access points, 433 Mbps link rate) | **works**; throughput not measured |
| Switching between saved networks by hand (2.4 GHz <-> 5 GHz) | works |
| WPA3, auto-connect at boot, sleep/resume | not tested yet |
| Raspberry Pi 5, Pi 4 / CM4, Pi 3B+ | not tested yet |
| Bluetooth | not part of this driver (UART on the Pi; planned as a separate driver) |

See [../../docs/ROADMAP.md](../../docs/ROADMAP.md) for the full matrix.

## Requirements

* A **BCM2712** board (CM5 / Raspberry Pi 5) running Windows 11 ARM64 with
  [rpi5-uefi](https://github.com/damian5466/rpi5-uefi) **patched** as
  described in [`../../uefi/`](../../uefi/README.md). Without that patch the
  Wi-Fi chip is never enumerated on D0 silicon (wrong SDIO2 pin function,
  SDIO2 host not configured).
* **Test signing** enabled (`bcdedit /set testsigning on`, Secure Boot off)
  and a test certificate ([`../../tools/new_test_cert.ps1`](../../tools/new_test_cert.ps1)).
  There is no production-signed build.
* To build: Visual Studio 2022 with ARM64 C++ tools and **WDK 10.0.26100**
  ([../../docs/BUILD.md](../../docs/BUILD.md), driver specifics in
  [docs/BUILD.md](docs/BUILD.md)).

## Quick start

On the build machine, from the repository root:

```bat
powershell -NoProfile -ExecutionPolicy Bypass -File drivers\wifi-cyw43455\build.ps1 -Output C:\build\wifi-cyw43455
```

On the target (elevated), after booting the patched UEFI with test signing
on, again from the repository root:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File tools\new_test_cert.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File drivers\wifi-cyw43455\tools\install.ps1 -Dir C:\build\wifi-cyw43455
powershell -NoProfile -ExecutionPolicy Bypass -File drivers\wifi-cyw43455\tools\read_diag.ps1
```

This installs **`cyw43455.inf` on SDIO function 1** and the null driver
**`cyw43455null.inf` on function 3**, and nothing on function 2. Then connect
from the taskbar, or `netsh wlan connect name=MyAP`.
Full instructions, registry settings and firmware lookup:
[docs/INSTALL.md](docs/INSTALL.md) (the generic test-signing flow is in
[../../docs/INSTALL.md](../../docs/INSTALL.md)).

## How it works (short version)

* `sdbus.sys` exposes the chip as three PDOs, `SD\VID_02D0&PID_4345&FN_1/2/3`.
  The miniport binds **only FN_1** and talks to F0/F1/F2 itself with CMD52 /
  CMD53 (F2 in byte mode, <= 512-byte chunks).
* **FN_2 must never get a driver**: sdbus would enable F2 at PDO start and
  poll for ~96 s for a ready bit that only appears once the firmware runs; the
  failed start makes sdbus re-initialise the card at 3.3 V, and because
  Windows never toggles WL_REG_ON the chip (already at 1.8 V) is gone until the
  next cold boot. (An earlier helper driver for FN_2, `cyw43455sdio`, was
  removed for this reason; FN_3 gets only a null driver.)
* Odd-length byte-mode CMD53 writes time out in sdbus; they are padded to a
  multiple of 4, as brcmfmac does.
* Real Windows `nwifi.sys` needs `NDIS_MINIPORT_ADAPTER_NATIVE_802_11_ATTRIBUTES`,
  `OID_DOT11_RESET_REQUEST` as a METHOD, a set of ExtSTA OIDs, a BSS list
  that survives reset/scan, and a CONNECT_REQUEST that completes immediately
  followed by the connection indications in order.

The long version, with the evidence and a full comparison against Linux
brcmfmac, is in **[docs/DESIGN.md](docs/DESIGN.md)**; the Linux ground-truth
trace is in [docs/LINUX_REFERENCE.md](docs/LINUX_REFERENCE.md); the bring-up
history in [docs/DEVLOG.md](docs/DEVLOG.md).

## Known limitations

* Tested on CM5 + CM5 IO Board only. Pi 5 should take the same path but is
  untested; Pi 4 / CM4 / Pi 3B+ use different SD hosts and are untested.
* Untested: WPA3, 5 GHz throughput, auto-connect at boot, sleep/resume.
* The PHY type is always reported to Windows as 802.11n, also on 5 GHz
  (cosmetic).
* Polling every 10 ms (the F1 card interrupt never fires), F2 byte mode, no
  host TX glomming: throughput is below Linux (40-50 Mbps on the same chip).
* The MAC address is generated by the driver (stable, locally administered):
  the chip OTP holds only the Broadcom placeholder. Set the registry value
  `MacAddress` to use the board's real WLAN MAC.
* Restarting / replacing the driver of a running SDIO function can make the
  chip disappear until a cold boot (no WL_REG_ON reset on Windows).
* Test-signed only.
* Bluetooth is not part of this driver.

## Debugging

* `tools\read_diag.ps1` - SDIO function states, the driver's staged
  diagnostics (`DiagSvcStage` 10 ... 140) and error details.
* `tools\trail.ps1` - the last 64 OIDs Windows sent and their status, and the
  connection state machine.
* `tools\wifi_diag.ps1` - layered check from UEFI to IP (is the chip powered,
  is the SD host started, are the SDIO functions enumerated, is a driver
  bound, is there an adapter).
* `../../tools/win_pin_dump.ps1` - GPIO28-35 (WL_ON, BT_ON, SDIO2) mux state.
* `DbgPrintEx` output with prefix `cyw43455:` (DebugView, kernel capture).
* ETW: `Microsoft-Windows-SDBus` and `Microsoft-Windows-NDIS`.
* [`linux-ref/`](linux-ref/README.md) - record what Linux does on the same
  board, as ground truth.

The meaning of every stage and value is in
[docs/DESIGN.md section 8](docs/DESIGN.md#8-diagnostics).

## Contributing

Test reports from other boards, and work on interrupts, WL_REG_ON,
WPA3 or a WiFiCx port are very welcome. Please read
[../../docs/CONTRIBUTING.md](../../docs/CONTRIBUTING.md) for what to include
in a report (and what to redact).

## Licence and credits

* This driver (everything in this directory except `fw/`): **GPL-3.0-or-later**
  ([COPYING](COPYING)). Based on the `cyw43455` / `cyw43455sdio` drivers of
  [CalamityNT/Calamity](https://github.com/CalamityNT/Calamity) (ReactOS fork,
  commit `29c38746bce6b544929976d10eb09592aab123df`, by Ahmed ARIF), ported to
  the Windows WDK and completed against Linux **brcmfmac** (ISC-licensed files
  only; notice in [LICENSE.brcmfmac-ISC](LICENSE.brcmfmac-ISC)).
* Firmware in `fw/`: Broadcom / Cypress (Infineon) redistributable firmware
  from linux-firmware and the Raspberry Pi firmware, under their own licences
  ([fw/WHENCE](fw/WHENCE)).
* It relies on the UEFI patch in [`../../uefi/`](../../uefi/README.md) for
  [damian5466/rpi5-uefi](https://github.com/damian5466/rpi5-uefi).

Details: [NOTICE.md](NOTICE.md). Licensing of the rest of the repository:
[../../LICENSE-POLICY.md](../../LICENSE-POLICY.md).

**Disclaimer**: provided "as is", without warranty of any kind (see the GPL).
Kernel drivers can crash or hang your system and Wi-Fi drivers transmit
radio signals: you are responsible for using them in accordance with your
local regulations.
