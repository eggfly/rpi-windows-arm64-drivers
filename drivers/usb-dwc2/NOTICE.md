# NOTICE: origin of code and licence review

The driver in this directory is **MIT** ([LICENSE](LICENSE)) except for the
files listed under "Derived files", which keep the licence and copyright
notice of the code they came from (all permissive). Nothing here is derived
from GPL-only code.

## Derived files

| File | Derived from | Licence | What was taken |
|---|---|---|---|
| `src/dwc2_regs.h` | FreeBSD `sys/dev/usb/controller/dwc_otgreg.h` (freebsd-src `main`, fetched 2026-11-30 and 2026-12-01), Copyright (c) 2010,2011 Aleksandr Rybalko | BSD-2-Clause (notice kept in the file) | register offsets and bit definitions (incl. host channel HCCHAR/HCSPLT/HCINT/HCTSIZ and GRXSTS), host-mode subset, renamed; one bit (`GHWCFG4_DESCDMA`) not in that file is the databook position |
| `src/hcd.c` | FreeBSD `sys/dev/usb/controller/dwc_otg.c` (freebsd-src `main`, fetched 2026-12-01), Copyright (c) 2015 Daisuke Aoyama, (c) 2012-2015 Hans Petter Selasky, (c) 2010-2011 Aleksandr Rybalko | BSD-2-Clause (all three notices kept in the file) | host-mode FIFO sizing, FIFO access, channel allocation/release, SETUP/IN/OUT channel state machines including split transactions, rate checks, transfer schedule and interrupt poll loop; adaptations marked `[port]` in the file |
| `src/iso.c` | FreeBSD `sys/dev/usb/controller/dwc_otg.c` (same version and authors as `src/hcd.c`) | BSD-2-Clause (all three notices kept in the file) | isochronous host channel rules only: frame parity (`HCCHAR.ODDFRM`) for IN (current frame) and OUT (next frame), DATA0 at full speed, no retries, completion on any done bit, periodic TX FIFO use, one packet per frame; marked `[port]`. URB/UCX handling, start frames, per-packet status, bandwidth and cancellation are new |

## Patch for another project

| File | Applies to | Licence |
|---|---|---|
| `pi5mailbox-power/pi5-mailbox-power-control.patch` | damian5466/rpi5-windows-drivers `pi5-mailbox` (af8e989) | BSD-2-Clause-Patent (that project's licence) |

## Referenced, not copied

| File | Reference | Licence of the reference |
|---|---|---|
| `src/hw.c` | init order of FreeBSD `dwc_otg_init()` (soft reset, force host mode, clocks, FIFO, interrupts); the ISR structure follows `dwc_otg_filter_interrupt` | BSD-2-Clause |
| `docs/DESIGN.md` | behaviour of FreeBSD `dwc_otg.c`, Linux `drivers/usb/dwc2`, edk2 `DwUsbHostDxe`, Microsoft Learn UCX pages | various; descriptions only |

## Read, not used (licence unclear)

`nta/dwusb` and its fork `Googulator/dwusb` (UCX-based DWC2 driver for the
Pi 3) have **no licence file**; the README says parts derive from the WDK
USBXHCI sample and the GPL RaspberryPiPkg driver, and it ships Synopsys's
`dwc_otg_regs.h`. It was read (2026-12-01) only to learn how a non-xHCI
UCX client behaves (address assignment, TT port indexing, root hub
interrupt transfer). **No code from it is in this directory.**

## Planned ports (not in the tree yet)

| Future part | Source | Licence | Note |
|---|---|---|---|
| isochronous scheduling (M6) | FreeBSD `dwc_otg.c` | BSD-2-Clause | same notices as `src/hcd.c` |
| simple polling reference | edk2-platforms `Platform/RaspberryPi/Drivers/DwUsbHostDxe` (ARM, Andrey Warkentin, Linaro) | BSD-2-Clause-Patent | permissive; keep notices if code is taken |
| simple reference (no splits) | Chadderz121/csud `source/hcd/dwc/designware20.c` (Alex Chadwick) | MIT (repository `LICENSE`) | the file itself has no licence header; the repository `LICENSE` is MIT |

## Licence review of the candidate sources (2026-11-30)

| Source | Licence found | Usable here? |
|---|---|---|
| FreeBSD `dwc_otg.c`, `dwc_otg.h`, `dwc_otgreg.h`, `dwc_otg_acpi.c` | `SPDX-License-Identifier: BSD-2-Clause` in each file | **yes**, preferred base |
| edk2 `DwUsbHostDxe.c` | `SPDX-License-Identifier: BSD-2-Clause-Patent` | yes |
| Chadderz121/csud | MIT (repository `LICENSE`, Copyright (c) 2012 Alex Chadwick) | yes |
| Linux `drivers/usb/dwc2/hcd.c`, `hcd_queue.c`, `core.c`, `hw.h`, `params.c` | `SPDX-License-Identifier: (GPL-2.0+ OR BSD-3-Clause)`, Copyright (C) 2004-2013 Synopsys, Inc. | legally yes under BSD-3-Clause, per file, **only** for files that carry that dual SPDX line; check each file and each later commit. BSD-3-Clause adds the non-endorsement clause; keep the Synopsys notice. Not planned as a base: FreeBSD covers the same ground. |
| NetBSD `sys/external/bsd/dwc2/dist/dwc2_hcd.c` | Synopsys text: BSD-style 3 clauses + "ALTERNATIVELY ... GPL", i.e. the BSD option is real | yes under its BSD terms; NetBSD's own glue `dwc2.c` is NetBSD Foundation BSD-2-Clause |
| OpenBSD `sys/dev/usb/dwc2/dwc2_hcd.c` | same Synopsys dual text (derived from NetBSD) | as NetBSD |
| Linux files that are GPL-only, U-Boot `drivers/usb/host/dwc2.c` (GPL-2.0+) | GPL | **no** |
| MCCI `mcci_dwchsotg_hcd.sys` | proprietary, non-commercial | **no** (not even for reverse engineering) |
| Raspberry Pi device trees (`bcm2712.dtsi` etc.) | `(GPL-2.0 OR MIT)` | facts (addresses, interrupts) only |
| Microsoft WDK headers / `ucxstub.lib` | WDK licence | linked, not redistributed in source form |
