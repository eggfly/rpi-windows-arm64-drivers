# Licence policy

This repository is a collection. The top-level [`LICENSE`](LICENSE) is the
**MIT** licence and covers everything that is not in a directory with its own
licence file. **A subdirectory that carries its own licence file (`LICENSE`,
`COPYING`, ...) is governed by that file instead**, together with any
exceptions its README or NOTICE lists. Source files state their licence in an
`SPDX-License-Identifier` header.

## Rules

1. Every directory under `drivers/` contains its own licence text (e.g.
   `COPYING`, `LICENSE`) and states the licence near the top of its
   `README.md`. That licence covers the directory, except for parts the
   driver's own README or NOTICE lists separately (such as firmware blobs).
2. A driver derived from existing code keeps the licence of that code (and its
   notices). A driver written from scratch is licensed under **MIT** by
   default (put a copy of the MIT text in the driver directory as `LICENSE`).
   Choosing a different OSI licence, such as **BSD-2-Clause-Patent** (the
   licence of edk2/Tianocore), is possible but must be stated in the pull
   request and in the driver README.
3. Source files carry an `SPDX-License-Identifier` line.
4. Shared files outside `drivers/` must not depend on a driver's licence to be
   usable by other drivers: shared tools and documentation are MIT, firmware
   patches and scripts in `uefi/` are BSD-2-Clause-Patent (like edk2).
5. Contributions are accepted under the licence of the directory they touch.

## Current state

| Path | Licence | Licence text |
|---|---|---|
| `drivers/wifi-cyw43455/` (source, INFs, build and diagnostic scripts, docs) | GPL-3.0-or-later (derived from GPL-3.0-or-later code; ported brcmfmac logic keeps its ISC notice) | [`drivers/wifi-cyw43455/COPYING`](drivers/wifi-cyw43455/COPYING), [`LICENSE.brcmfmac-ISC`](drivers/wifi-cyw43455/LICENSE.brcmfmac-ISC), details in [`NOTICE.md`](drivers/wifi-cyw43455/NOTICE.md) |
| `drivers/wifi-cyw43455/fw/` | Broadcom / Cypress redistribution terms, one file GPL-2.0-or-later; **not** covered by the driver's licence | [`drivers/wifi-cyw43455/fw/WHENCE`](drivers/wifi-cyw43455/fw/WHENCE) |
| `drivers/usb-dwc2/` | MIT; `src/dwc2_regs.h`, `src/hcd.c`, `src/iso.c` BSD-2-Clause (derived from FreeBSD `dwc_otgreg.h` / `dwc_otg.c`, notices kept); `pi5mailbox-power/pi5-mailbox-power-control.patch` BSD-2-Clause-Patent (licence of the patched project) | [`drivers/usb-dwc2/LICENSE`](drivers/usb-dwc2/LICENSE), details in [`NOTICE.md`](drivers/usb-dwc2/NOTICE.md) |
| `drivers/touch-gt911/` | MIT | [`drivers/touch-gt911/LICENSE`](drivers/touch-gt911/LICENSE) |
| `uefi/` (`*.py`, `*.sh`, `README.md`) | BSD-2-Clause-Patent (same as edk2) | [`uefi/LICENSE`](uefi/LICENSE) |
| `uefi/*.patch` | modifications to edk2-platforms files (`RpiPlatformDxe/Peripherals.c`, `ConfigTable.c`, `RpiFirmwareDxe.c`, `RpiFirmware.h`, `RPi5.dsc`, `AcpiTables/Rp1Peripherals.asi`), which are BSD-2-Clause-Patent; our changes are offered under the same licence, upstream notices in the patched file are unchanged | [`uefi/LICENSE`](uefi/LICENSE), see [`uefi/README.md`](uefi/README.md) |
| `tools/` (`new_test_cert.ps1`, `win_pin_dump.ps1`) | MIT | [`LICENSE`](LICENSE) |
| Top-level `README*.md`, `LICENSE-POLICY.md`, `docs/`, `.gitattributes`, `.gitignore` | MIT | [`LICENSE`](LICENSE) |

Only the Wi-Fi driver directory is under the GPL. Running the shared tools or
the UEFI patch places no licence obligation on a driver, and their code may be
copied into a driver under any licence that is compatible with MIT or
BSD-2-Clause-Patent respectively (keep the notice).

If you distribute binaries of a GPL driver, you must also make the
corresponding source available under the GPL (a link to this repository at the
matching revision is the simplest way).
