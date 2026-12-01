# Contributing

Contributions of every size are welcome: a one-line test report on a board
nobody has tried is as valuable as a patch.

This repository is a collection of drivers. General rules are below; each
driver may add its own (see its README). To add a new driver, read
[ADDING_A_DRIVER.md](ADDING_A_DRIVER.md).

## Most wanted

* New drivers from the [ROADMAP](ROADMAP.md): Bluetooth (CYW43455 UART HCI),
  RP1 DPI display, GT911 touch; on-board SD / eMMC and the V3D GPU are open
  for anyone who wants them.

For the Wi-Fi driver ([`drivers/wifi-cyw43455`](../drivers/wifi-cyw43455/README.md)):

1. **Test reports** on Raspberry Pi 5, Pi 4 / CM4 / Pi 400, Pi 3B+ (see the
   board table in [ROADMAP.md](ROADMAP.md)), and on CM5 with other carrier
   boards.
2. **5 GHz, WPA3-SAE, reconnect after disconnect / sleep, auto-connect at
   boot** on any supported board.
3. **WL_REG_ON reset** before sdbus re-initialises the card (UEFI/ACPI or a
   driver), so that a failed function START or a driver restart no longer
   loses the chip until a cold boot.
4. **SDIO card interrupts** (F1 interrupt count is 0 today; the driver polls
   every 10 ms), **F2 block-mode transfers** and **host-side TX glomming** for
   throughput.
5. **Real MAC address** from the Raspberry Pi firmware instead of a generated one.
6. A **WiFiCx** port, longer term.

## Reporting a bug or a test result

For every driver, include the board and revision, SoC stepping if known,
Windows build, UEFI version and patches, driver name and version, and what
you did right before it broke. Redact personal data (see below).

### Wi-Fi driver (wifi-cyw43455)

Please include (scripts are under `drivers/wifi-cyw43455/tools/`):

* Board and revision (e.g. CM5 Lite + IO Board, Pi 5 8 GB), SoC stepping if
  known (C1 / D0), and how Windows boots (TF / USB / NVMe).
* Windows build (`winver`), UEFI build (which rpi5-uefi version and whether
  the patch in `uefi/` is applied, and with `--antenna` or not), driver
  version (`DriverVer` in `cyw43455.inf`, e.g. 1.0.3.8).
* Output of `tools\read_diag.ps1` and `tools\trail.ps1` (elevated).
* Output of `tools\wifi_diag.ps1` (without `-Trace` unless asked; it writes a
  text report under `%ProgramData%\cyw43455\wifi_diag`).
* `Get-PnpDevice | ? InstanceId -like 'SD\VID_02D0*' | ft Status,Problem,InstanceId`.
* For connection problems: `netsh wlan show wlanreport` summary, or the
  relevant entries from Event Viewer ->
  `Microsoft-Windows-WLAN-AutoConfig/Operational` (event ids 8000-8003,
  11000-11010).
* What you did right before it broke (install, restart, sleep, ...), and
  whether a cold boot (power removed) fixes it.

**Redact before posting.** Diagnostic outputs (the Wi-Fi ones in particular) contain your SSID and nearby SSIDs
(`DiagBss00..15`), BSSIDs, MAC addresses and IP addresses. Replace them with
placeholders such as `MyAP` and `02:00:00:00:00:01`. Never post Wi-Fi
passwords or profile XML with `keyMaterial`.

## Code

* Builds must stay warning-free under `/W4 /WX` (each driver's `build.ps1`);
  run `-Analyze` for new code paths where the driver offers it.
* Keep the per-file licence headers (`SPDX-License-Identifier`, COPYRIGHT)
  and add yourself to the COPYRIGHT line of files you change substantially.
* Kernel rules (all drivers): no unbounded waits, no spinning at
  `DISPATCH_LEVEL`, every failure recorded with a diagnostic stage and
  returned as an NDIS/NT status (never a bug check), no physical-address
  assumptions.
* Do not copy code from GPL-2.0-only sources (most of the Linux kernel) or
  from repositories without a licence. Porting logic from permissively
  licensed code is fine; say where it came from.
* Wi-Fi driver specifics: C style follows the surrounding code
  (ReactOS/Calamity style, 4-space indent, `Cyw` prefix); if you port logic
  from Linux, use only ISC-licensed brcmfmac/brcmutil files and name the
  function it came from (`/* brcmf_xxx */`); mmc core and cfg80211 are
  GPL-2.0-only and off limits.
* Bump `DriverVer` in the INFs you change.
* Describe in the pull request how you tested (board, what worked, diag
  values). Untested changes are fine - just say so.

By contributing you agree that your contribution is licensed under the
licence of the directory it goes into ([LICENSE-POLICY.md](../LICENSE-POLICY.md)):
MIT ([`../LICENSE`](../LICENSE)) for shared tools, documentation and new
from-scratch drivers; BSD-2-Clause-Patent ([`../uefi/LICENSE`](../uefi/LICENSE))
for `uefi/`; GPL-3.0-or-later for the Wi-Fi driver in `drivers/wifi-cyw43455/`
(code derived from brcmfmac keeps the ISC notice).
