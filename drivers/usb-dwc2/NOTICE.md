# NOTICE: origin of code and licence review

The driver in this directory is **MIT** ([LICENSE](LICENSE)) except for the
files listed under "Derived files", which keep the licence and copyright
notice of the code they came from (all permissive). Nothing here is derived
from GPL-only code.

## Derived files

| File | Derived from | Licence | What was taken |
|---|---|---|---|
| `src/dwc2_regs.h` | FreeBSD `sys/dev/usb/controller/dwc_otgreg.h` (freebsd-src `main`, fetched 2026-11-30), Copyright (c) 2010,2011 Aleksandr Rybalko | BSD-2-Clause (notice kept in the file) | register offsets and bit definitions, host-mode subset, renamed; one bit (`GHWCFG4_DESCDMA`) not in that file is the databook position |

## Referenced, not copied

| File | Reference | Licence of the reference |
|---|---|---|
| `src/hw.c` | init order of FreeBSD `dwc_otg_init()` (soft reset, force host mode, clocks, FIFO, interrupts) | BSD-2-Clause |
| `docs/DESIGN.md` | behaviour of FreeBSD `dwc_otg.c`, Linux `drivers/usb/dwc2`, edk2 `DwUsbHostDxe`, Microsoft Learn UCX pages | various; descriptions only |

## Planned ports (not in the tree yet)

| Future part | Source | Licence | Note |
|---|---|---|---|
| host channel state machine, split transactions, software TT scheduler, FIFO sizing | FreeBSD `dwc_otg.c`, `dwc_otg.h` (Copyright (c) 2015 Daisuke Aoyama, (c) 2012-2015 Hans Petter Selasky) | BSD-2-Clause | primary base; keep both notices in every file that takes code from them |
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
