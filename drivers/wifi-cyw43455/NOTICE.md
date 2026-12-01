# Notices: origin and licences (wifi-cyw43455)

This file covers the `drivers/wifi-cyw43455/` directory only. Other parts of
the repository are described in [`../../LICENSE-POLICY.md`](../../LICENSE-POLICY.md).

## Driver source (`src/`, `inf/`, `build.ps1`, `tools/`, `linux-ref/`, `docs/`)

**Licence: GPL-3.0-or-later** (full text in [`COPYING`](COPYING)).

* **Base**: the `cyw43455` (NDIS miniport) and `cyw43455sdio` (SDIO function
  transport) drivers of **CalamityNT/Calamity**, a ReactOS fork, at commit
  `29c38746bce6b544929976d10eb09592aab123df` (2026-11-07):
  `drivers/network/dd/cyw43455`, `drivers/network/dd/cyw43455sdio`,
  `sdk/include/reactos/drivers/cyw43455sdio.h`. Those files carry
  `LICENSE: GPL-3.0-or-later` and `COPYRIGHT: Copyright 2026 Ahmed ARIF`;
  the headers are preserved in every derived file. The same code also exists
  in the LiberNT project (`oid.c` keeps its LiberNT project line).
* **Windows/WDK port and extensions** (Microsoft sdbus request format,
  single-function binding, ExtSTA OIDs for Windows nwifi, diagnostics, NVRAM /
  CLM / PMU / KSO / SR handling, build script, tools): 2026, contributors to
  this repository, same licence.
* **Logic ported from Linux brcmfmac** (raspberrypi/linux `rpi-6.12.y`,
  `drivers/net/wireless/broadcom/brcm80211/brcmfmac`). Only files whose SPDX
  identifier is **ISC** were used as a source: `sdio.c`, `bcmsdh.c`,
  `chip.c`, `firmware.c`, `common.c`, `chipcommon.h`, `sdio.h`. Ported
  sections are marked with the brcmfmac function name and "(ISC)" in the
  source, and the ISC notice is kept in [`LICENSE.brcmfmac-ISC`](LICENSE.brcmfmac-ISC)
  (Copyright (c) 2010-2016 Broadcom Corporation, 2016-2017 Broadcom Ltd. and
  contributors). No code was taken from the GPL-2.0-only Linux mmc core or
  cfg80211.
* `linux-ref/brcmfmac-sdiolog.patch` is a patch against the ISC-licensed
  brcmfmac files `bcmsdh.c` and `sdio.h`.
* The UEFI patch this driver depends on lives in [`../../uefi/`](../../uefi/README.md)
  at the repository root; its licensing is described there and in
  [`../../LICENSE-POLICY.md`](../../LICENSE-POLICY.md).

If you distribute binaries built from this directory, you must also make
the corresponding source available under the GPL (a link to this repository
at the matching revision is the simplest way).

## Firmware (`fw/`)

The firmware files are **not** covered by the GPL. They are redistributed
unmodified (except the NVRAM MAC placeholder noted below) under their own
terms, described in [`fw/WHENCE`](fw/WHENCE):

| File | Origin | Terms |
|---|---|---|
| `brcmfmac43455-sdio.bin`, `brcmfmac43455-sdio.clm_blob` | linux-firmware `brcm/` (version 7.45.229) | [`fw/LICENCE.broadcom_bcm43xx`](fw/LICENCE.broadcom_bcm43xx): binary redistribution without modification |
| `brcmfmac43455-sdio.txt` | Raspberry Pi firmware (board NVRAM) | redistributable for use with Raspberry Pi hardware; `macaddr` reset to the Broadcom placeholder |
| `brcmfmac43430-sdio.bin`, `brcmfmac43430-sdio.clm_blob` | linux-firmware `cypress/cyfmac43430-sdio.*` | [`fw/LICENCE.cypress`](fw/LICENCE.cypress): binary redistribution solely for use with Cypress (Infineon) ICs |
| `brcmfmac43430-sdio.txt` | linux-firmware `brcm/` | GPL-2.0-or-later |

SHA256:

```
cf79e8e8727d103a94cd243f1d98770fa29f5da25df251d0d31b3696f3b4ac6a  brcmfmac43455-sdio.bin
2dbd7d22fc9af0eb560ceab45b19646d211bc7b34a1dd00c6bfac5dd6ba25e8a  brcmfmac43455-sdio.clm_blob
678dee3d0c59fd1dd23857ee6ef2d6f1be395b4d731d2d9dbe3cb5d3eac30622  brcmfmac43455-sdio.txt
93f3c40c94340c29a40714cb04e3e89974870fcae42a844b8a4544750159f40d  brcmfmac43430-sdio.bin
3376b9c9b32d16bf762e21c7fafb665365070ae240d092498d0d1987c22022aa  brcmfmac43430-sdio.clm_blob
858429acc23998d54ea8f3804d0f5701c0f334fce3284e283d654e402fb4ac13  brcmfmac43430-sdio.txt
```

## Trademarks

Raspberry Pi is a trademark of Raspberry Pi Ltd. Infineon, Cypress and
AIROC are trademarks of Infineon Technologies AG. Broadcom is a trademark of
Broadcom Inc. Microsoft and Windows are trademarks of Microsoft Corporation.
This project is not affiliated with, endorsed by, or supported by any of
them.
