# usb-dwc2: DWC2 USB 2.0 host controller (UCX client)

[繁體中文](README.zh-TW.md)

Licence: **MIT** ([LICENSE](LICENSE)); `src/dwc2_regs.h` is BSD-2-Clause
(derived from FreeBSD). Details in [NOTICE.md](NOTICE.md).

A Windows 11 ARM64 driver for the Synopsys DesignWare HS OTG core ("DWC2")
in the Raspberry Pi SoCs, as a **USB 2.0 host** under the Microsoft USB stack
(KMDF + UCX, so the inbox hub and class drivers work on top of it).

> **Skeleton only. Not functional. Never loaded on hardware.**
> It builds with zero warnings, identifies the core, forces host mode and
> reports the root port to Windows. It cannot transfer USB data: every device
> plugged in will show up as "Device Failed Enumeration". The plan to get from
> here to working keyboards behind a hub is in [docs/DESIGN.md](docs/DESIGN.md)
> and is several weeks of work.

## Status

Test system: none yet. Built with WDK 10.0.26100, KMDF 1.33, UCX 1.4 stub.

| Feature | Status |
|---|---|
| Build (ARM64, `/W4 /WX`, `-Analyze` clean) | **works** (build only) |
| Load, resource parsing (MMIO + interrupt) | **untested** |
| Core reset, `GSNPSID`/`GHWCFG1-4`, force host mode | **untested** |
| Root hub (1 port, status from `HPRT`, power, reset, enable) | **untested** |
| Connect/disconnect interrupt to the hub driver | **untested** |
| Diagnostics mirror in the registry, boot-loop guard | **untested** |
| Control / bulk / interrupt transfers | **missing** (M2, M3) |
| Split transactions (FS/LS behind a HS hub) | **missing** (M4) |
| Isochronous | **missing** (M6) |
| Suspend/resume, D3, controller reset | **missing** (M5) |

## Hardware IDs

| ID | Platform | Status |
|---|---|---|
| `ACPI\RPI101A` | BCM2712: CM5 / Pi 5 with damian5466/rpi5-uefi (`Device (USB0)` in `Bcm2712Peripherals.asi`) | **untested** |
| `ACPI\BCM2848` | BCM2711 (Pi 4 / CM4) and BCM2837 (Pi 3) with the edk2 Raspberry Pi UEFI | **untested** |
| `ACPI\DWC_OTG` | `_CID` of the Pi 3 UEFI (`RPI_MODEL == 3` only) | **untested** |

## Requirements

* **CM5 / Pi 5:** a UEFI build that switches on the VideoCore "USB" power
  domain (mailbox `SetPowerState`, device id 3) before booting Windows. The
  current rpi5-uefi does not; the proposed change is in
  [docs/DESIGN.md](docs/DESIGN.md#38-platform-glue). Without it the driver
  will most likely read garbage (and refuse to start the core) or hang the
  bus; see "Safety" below.
* Test signing on the target (see [../../docs/INSTALL.md](../../docs/INSTALL.md)).

## Build

```bat
powershell -NoProfile -ExecutionPolicy Bypass -File drivers\usb-dwc2\build.ps1 -Output C:\build\usb-dwc2
```

Options: `-Configuration Debug`, `-Analyze`, `-UcxVersion 1.4`,
`-CertificateThumbprint <sha1>`. Output: `C:\build\usb-dwc2\dwc2hcd\`
(`dwc2hcd.sys`, `.inf`, `.cat`, `.pdb`).

## Install (for M1 bring-up only)

```powershell
# optional first step: start the device without touching its registers
pnputil /enum-devices /deviceid "ACPI\RPI101A" /drivers
reg add HKLM\SYSTEM\CurrentControlSet\Services\dwc2hcd\Parameters /v DisableHardwareAccess /t REG_DWORD /d 1 /f
pnputil /add-driver dwc2hcd.inf /install
reg query HKLM\SYSTEM\CurrentControlSet\Services\dwc2hcd\Parameters
# then allow register access and restart the device (instance ID from the first command)
reg add HKLM\SYSTEM\CurrentControlSet\Services\dwc2hcd\Parameters /v DisableHardwareAccess /t REG_DWORD /d 0 /f
pnputil /restart-device "<instance ID>"
```

## Diagnostics

All values are under
`HKLM\SYSTEM\CurrentControlSet\Services\dwc2hcd\Parameters` (list in
[src/diag.c](src/diag.c)). Key ones: `DiagStage` (9 = core in host mode with
interrupts on, 10 = something connected to the port), `DiagFailStage` /
`DiagStatus`, `DiagSnpsId` (expect `0x4F54xxxx`), `DiagHwCfg1..4`,
`DiagHprt`, `DiagIsrCount`, `DiagUsbDeviceAddCalls`.

## Safety

* `DisableHardwareAccess = 1`: the device starts but MMIO is never touched.
* Boot-loop guard: `HwAttempt` is set to 1 and flushed before the first
  register access and cleared afterwards. If the machine dies in between,
  the next start sees `HwAttempt = 1` and skips the hardware
  (`DiagFailStage = 0x80`). Delete `HwAttempt` to try again.

## Known limitations

Everything in the status table marked missing. The root port is the only
port; root port suspend/resume is refused. Frame numbers wrap every 2048
frames at high speed.
