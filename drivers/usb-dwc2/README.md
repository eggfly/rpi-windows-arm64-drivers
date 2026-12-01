# usb-dwc2: DWC2 USB 2.0 host controller (UCX client)

[繁體中文](README.zh-TW.md)

Licence: **MIT** ([LICENSE](LICENSE)); `src/dwc2_regs.h`, `src/hcd.c` and
`src/iso.c` are BSD-2-Clause (derived from FreeBSD `dwc_otg`);
`pi5mailbox-power/pi5-mailbox-power-control.patch` is BSD-2-Clause-Patent
(the licence of the project it patches). Details in [NOTICE.md](NOTICE.md).

A Windows 11 ARM64 driver for the Synopsys DesignWare HS OTG core ("DWC2")
in the Raspberry Pi SoCs, as a **USB 2.0 host** under the Microsoft USB stack
(KMDF + UCX, so the inbox hub and class drivers work on top of it).

> **Experimental. First hardware success 2026-12-01 (0.6, CM5 TypixDeck):**
> with the root port forced to full speed, the FE2.1 hub, the built-in QMK
> keyboard (HID keyboard + consumer/system control), the ESP32-S3 composite
> (UAC + CDC COM port) and a Lenovo USB receiver (HID mouse) all enumerate
> and start in Windows; zero transaction errors. Since 0.7 full-speed
> isochronous streaming works at the packet level (ESP32-S3 UAC2 speaker +
> feedback, 0 packet errors). Keyboard and mouse input have been confirmed by a person at the device
> (0.8). **Not yet confirmed by a person:** whether the speaker actually
> makes sound.
> Version 0.1 (the skeleton) **bugchecked a CM5 at load and then at every
> boot** (2026-12-01; minidump analysis pending). Since 0.4 the driver has a
> **boot gate**: it refuses the device unless it was explicitly armed for the
> current boot session, so a crashing build cannot boot-loop the machine
> again. Read "Boot gate" and "Recovery" before installing.

## Status

Test system: CM5 on the TypixDeck carrier, Windows 11 26100, firmware
c693e2f0 line (no firmware USB power), Pi5Mailbox 0.1.0.17 with the power
extension, `PowerOnViaMailbox=1`, `MailboxIgnoreState=1`, `ForceFullSpeed=1`.
Built with WDK
10.0.26100, KMDF 1.33, UCX 1.4 stub.

| Feature | Status |
|---|---|
| Build (ARM64, `/W4 /WX`, `-Analyze` clean) | **works** (build only) |
| Load with the device refused by the boot gate | **works** (CM5) |
| Load, resource parsing (MMIO + interrupt) | **works** in 0.4+ (0.1 crashed, root hub request context) |
| Core reset, `GSNPSID` (0x4F54280A) / `GHWCFG1-4`, force host mode, FIFO sizing | **works** (CM5) |
| Root hub (1 port, status from `HPRT`, power, reset, enable) | **works** (CM5) |
| Host channels, slave-mode (PIO) engine ported from FreeBSD (M2) | **works** at full speed (CM5) |
| Control transfers, SET_ADDRESS by the driver, EP0 max packet update (M2) | **works** (CM5, 4 devices) |
| Interrupt transfers (HID) | **works** as far as Windows starting the HID stacks shows; key events not yet observed |
| Bulk transfers (CDC) | **works** (CM5: ESP32 CDC statistics read with DTR) |
| **Full-speed root port policy** (`ForceFullSpeed`, default 1): HS hub runs as FS hub, no split transactions (as Linux `maximum-speed = "full-speed"` on the TypixDeck carrier) | **works** (CM5: HPRT speed = FS, HFIR 60000) |
| Split transactions for FS/LS behind a HS hub, FreeBSD TT scheduling (M4, only with `ForceFullSpeed = 0`) | **untested** |
| Power-on of the "USB" firmware domain through Pi5Mailbox (`PowerOnViaMailbox = 1`, needs `pi5mailbox-power/`) | **works with `MailboxIgnoreState = 1`**: BCM2712 firmware accepts SET_POWER_STATE(3, on) but GET_POWER_STATE(3) keeps answering 0; the core reads back fine. Whether the domain was already on before the SET is not known |
| URB cancellation, endpoint abort/purge/reset, URB timeouts | **untested** |
| Registry diagnostics, trace ring dump, boot gate, safety switches | **untested** |
| Isochronous, full-speed devices without split transactions (`ForceFullSpeed = 1`), e.g. USB Audio on the TypixDeck ESP32-S3 (M6a, `src/iso.c`, [ISO_INTEGRATION.md](ISO_INTEGRATION.md)) | **works** (CM5: 48 kHz stereo OUT + feedback IN, 0 packet errors; audible output not verified) |
| Isochronous for high-speed devices and FS-behind-TT splits (M6b) | **missing** (URBs are refused) |
| Suspend/resume, D3, real controller reset, CLEAR_TT_BUFFER | **missing** (M5) |

## Hardware IDs

| ID | Platform | Status |
|---|---|---|
| `ACPI\RPI101A` | BCM2712: CM5 / Pi 5 with damian5466/rpi5-uefi (`Device (USB0)` in `Bcm2712Peripherals.asi`) | **works** (CM5); Pi 5 untested |
| `ACPI\BCM2848` | BCM2711 (Pi 4 / CM4) and BCM2837 (Pi 3) with the edk2 Raspberry Pi UEFI | **untested** |
| `ACPI\DWC_OTG` | `_CID` of the Pi 3 UEFI (`RPI_MODEL == 3` only) | **untested** |

## Requirements

* **CM5 / Pi 5:** the VideoCore "USB" power domain (mailbox
  `SetPowerState`, device id 3) must be on before the driver touches the
  core. Stock rpi5-uefi does not switch it on. Two ways: the Pi5Mailbox
  extension in [pi5mailbox-power/](pi5mailbox-power/) with
  `PowerOnViaMailbox = 1` (the path used for the results above), or the
  firmware patch
  [`uefi/edk2-platforms-bcm2712-usb-hcd-power.patch`](../../uefi/README.md)
  (built, untested on hardware). Without either the driver will most likely
  read garbage (and refuse to start the core) or hang the bus; see "Safety"
  below.
* Test signing on the target (see [../../docs/INSTALL.md](../../docs/INSTALL.md)).

## Build

```bat
powershell -NoProfile -ExecutionPolicy Bypass -File drivers\usb-dwc2\build.ps1 -Output C:\build\usb-dwc2
```

Options: `-Configuration Debug`, `-Analyze`, `-UcxVersion 1.4`,
`-CertificateThumbprint <sha1>`. Output: `C:\build\usb-dwc2\dwc2hcd\`
(`dwc2hcd.sys`, `.inf`, `.cat`, `.pdb`).

Results with evidence: [docs/BRINGUP_RESULTS.md](docs/BRINGUP_RESULTS.md).

## Boot gate

`EvtDeviceAdd` refuses the device (Device Manager: problem code 31) unless

* the **volatile** registry key
  `HKLM\SYSTEM\CurrentControlSet\Services\dwc2hcd\Parameters\Session` has
  `Enable = 1` (created by [`tools/arm.ps1`](tools/arm.ps1); volatile keys are
  never written to disk, so they are gone after any reboot or crash), or
* `Parameters\EnableAtBoot = 1` (persistent; only for a build that has been
  stable for a while; never set it during bring-up). Since 0.8 a boot start
  is guarded by a crash-loop counter: `BootAttempts` is incremented (flushed)
  before anything runs and cleared after `BootStableSeconds` (default 120)
  with the controller up; after `BootGuardMax` (default 2) consecutive
  boot starts that did not get that far the gate stays closed
  (`DiagBootGuardTripped = 1`) until `BootAttempts` is set to 0.

Proposed boot-start configuration (NOT enabled; operator's decision):
`EnableAtBoot = 1`, `DisableHardwareAccess = 0`, `PowerOnViaMailbox = 1`,
`MailboxIgnoreState = 1`, `MailboxOpenWaitMs = 10000` (Pi5Mailbox may
start after dwc2hcd), `ForceFullSpeed = 1`. If the installed Pi5Mailbox
lacks the power extension, the power call fails with
`STATUS_INVALID_DEVICE_REQUEST`, the driver records `DiagFailStage = 0x40`
and never touches the controller (no USB, no crash). Caveat: the guard
relies on `ZwFlushKey` working when the device starts during boot; if the
SYSTEM hive cannot be flushed that early, a crash loop is only broken by
the HwAttempt guard (D0Entry) or by the offline recovery below.

`DriverEntry` does nothing but `WdfDriverCreate`. Nothing else of the driver
runs while the gate is closed.

## Safety switches (once the gate is open)

`Parameters\DisableHardwareAccess` (REG_DWORD):

| Value | Meaning |
|---|---|
| 1 (INF default) | inert: no register access, interrupt not connected; the root port looks powered and empty |
| 2 | arm once: the next start may touch the controller; the driver writes 1 back (flushed) before its first register access |
| 0 | normal |

`HwAttempt` is set to 1 (flushed) before the first register access and
cleared when `D0Entry` returns; a leftover 1 blocks register access until it
is deleted.

## Speed policy and power

`Parameters\ForceFullSpeed` (REG_DWORD, INF default 1): the core is
configured with `HCFG.FSLSSUPP`, so the root port never performs the
high-speed chirp. A high-speed hub (FE2.1 on TypixDeck) then runs as a
full-speed hub and all devices behind it (the FS keyboard, the ESP32-S3) are
reached with ordinary FS control/bulk/interrupt transactions: **no split
transactions, M4 not needed for the main goal**. Cost: 12 Mbit/s for the
whole bus. Caveat: a low-speed device (some mice) behind a FS hub needs
PRE-preamble packets; the core is told with `HCCHAR.LSPDDEV` (FreeBSD sets it
the same way and has no other LS-behind-FS handling) and Linux's dwc2 failed
in that case on this carrier; untested here. `ForceFullSpeed = 0` selects
high speed with the FreeBSD split-transaction scheduler. `ProgramHfir`
(default 1) sets the frame interval after the port is enabled (1 ms at FS).

`Parameters\MailboxIgnoreState = 1` proceeds after an accepted SET even if
the firmware's GET says "off" (needed on BCM2712, see the status table); the
first register read is GSNPSID and nothing else is touched unless it reads
0x4F54xxxx. `Parameters\ProbeOnly = 1` stops right after reading the IDs.

`Parameters\PowerOnViaMailbox = 1` (default 0) switches the BCM2712 "USB"
power domain on from Windows before the first register access, through the
Pi5Mailbox extension in [pi5mailbox-power/](pi5mailbox-power/). Both power
paths (firmware and Windows) and the usb1 firmware results are in
[docs/POWER_EXPERIMENTS.md](docs/POWER_EXPERIMENTS.md).

## Install and bring-up (M1..M4)

Elevated PowerShell on the target, with the package and `tools\*.ps1` copied
to `C:\pi5setup\usb\`:

```powershell
# 1. install (re-signs with the local test certificate); the device stays refused (problem 31)
powershell -NoProfile -ExecutionPolicy Bypass -File install.ps1 -Dir C:\pi5setup\usb\pkg
# 2. start it inert for this boot only: proves binding, KMDF/UCX load, root hub creation
powershell -NoProfile -ExecutionPolicy Bypass -File arm.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File status.ps1      # DiagFailStage 0x81, problem 0
# 3. only with a firmware that powers the USB domain: one start with register access
powershell -NoProfile -ExecutionPolicy Bypass -File arm.ps1 -Hardware
powershell -NoProfile -ExecutionPolicy Bypass -File status.ps1 -Full
# 4. stop using the device (or just reboot)
powershell -NoProfile -ExecutionPolicy Bypass -File arm.ps1 -Disarm
```

Expected readbacks for step 3 (M1, ForceFullSpeed = 1): `DiagSnpsId =
0x4F54xxxx`, `DiagStage` >= 9 (10 with the hub connected, 11 once the hub
driver reset the port), `DiagHprt` bit 0 = 1 and, once enabled, port speed
bits 17-18 = 01 (full speed; 00 would mean HS and the policy did not take),
`DiagHcfg` bit 2 (FSLSSUPP) = 1, `DiagHfirAfter` low 16 bits = 60000 (or
30000 with a 16-bit UTMI interface), `DiagForceFullSpeed 1`. M2:
`DiagCntUsbDeviceAdd` >= 1, `DiagCntAddressOk` >= 1, `DiagStage` 13, the hub's
VID/PID in `status.ps1 -Full` (as a full-speed hub), then the keyboard and the
ESP32-S3 behind it with `DiagCntSsplit = 0` (no splits). M3: bulk to the
ESP32 CDC. M4 (only with `ForceFullSpeed = 0`): `DiagCntSsplit/Csplit`
growing, `DiagCntSplitMissed` small.

Trace ring: `reg add HKLM\SYSTEM\CurrentControlSet\Services\dwc2hcd\Parameters /v DumpTrace /t REG_DWORD /d 1 /f`,
wait 2 s, read `C:\pi5setup\usb\dwc2trace.txt` (columns: 125 us tick, code,
a0, a1, a2; codes are the `Tr*` enum in `src/dwc2hcd.h`;
`DiagTraceDumpStatus` holds the NTSTATUS of the write).

## Recovery

If the machine crashes after the driver was armed:

1. Power-cycle. The volatile `Session` key is gone, the gate is closed, the
   device is refused (problem 31): Windows boots normally.
2. Collect `C:\Windows\Minidump\*.dmp` and `status.ps1` output before arming again.

If a build from **before 0.4** (no gate) was installed and the machine
boot-loops (Automatic Repair screen), disable it offline on another machine:
load the `Windows\System32\config\SYSTEM` hive of the target disk and set
`ControlSet001\Services\dwc2hcd\Start = 4` (disabled), or rename
`Windows\System32\drivers\dwc2hcd.sys`. The driver is not boot-critical;
Windows boots without it. Then install 0.4+ (which replaces the service
binary) and set `Start` back to 3.

To remove the driver: `install.ps1 -Uninstall`.

## Diagnostics

All values are under
`HKLM\SYSTEM\CurrentControlSet\Services\dwc2hcd\Parameters` (full list in
[src/diag.c](src/diag.c)), refreshed every 2 s and on port events:
`DiagStage` (see `DWC2_STAGE` in `src/dwc2hcd.h`), `DiagFailStage` /
`DiagStatus`, core identity (`DiagSnpsId`, `DiagHwCfg1..4`), live registers,
`DiagCnt*` counters (ISR/DPC/SOF, NAK/ACK/NYET/STALL/XACTERR/BBLERR/
FRMOVRUN/DATATGLERR/CHHLTD, SSPLIT/CSPLIT/CSPLIT-NYET/missed windows,
transfers started/ok/error/stall/cancelled/timeout, addresses), per channel
`DiagCh<n>HcInt/HcChar/HcSplt/State`, `DiagPortHist0..15` (HPRT history),
`DiagLastPortPath` / `DiagLastTtInfo` (UCX port path and the split
addressing derived from it), `DiagLastError*`, `DiagLastXfer*`.

## Known limitations

Everything in the status table marked missing or untested. Slave mode only:
every packet is moved by the CPU and costs an interrupt (throughput
unmeasured). Interrupt endpoints are polled at most every 10 ms (FreeBSD's
software timer), so a 1 ms mouse is read at 100 Hz. One URB per endpoint in
flight. Root port suspend/resume is refused. HS high-bandwidth endpoints
(more than one transaction per microframe) use one transaction.
