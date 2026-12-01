#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Patch rpi5-uefi (damian5466/rpi5-uefi, edk2-platforms RpiPlatformDxe) so that
Windows' inbox sdbus.sys can enumerate the on-board CYW43455 on BCM2712 D0
(Compute Module 5, newer Raspberry Pi 5 boards).

usage:
    apply_cm5_wifi_patch.py <path/to/Peripherals.c> [--antenna]

<path/to/Peripherals.c> is
    edk2-platforms/Platform/RaspberryPi/RPi5/Drivers/RpiPlatformDxe/Peripherals.c

Base patch (always applied; see uefi/README.md):
  1. SDIO2 pin mux: on D0 silicon the SD2 function on GPIO30..35 is fsel 1.
     GIO_PINxx_ALT_SD2 (4/3) are the C0 function numbers; with them every
     SDIO command fails (CRC / end-bit / index errors).
  2. SDIO2 config block: stock firmware never hands SDIO2 (the Wi-Fi host) to
     BrcmStbSdhciDxe, so its config block stays at reset values and a generic
     SDHCI driver never sees the (non-removable) card. Program it the way
     Linux sdhci-brcmstb leaves it: force card-detect, CQ capability, SD pin
     select.

Optional --antenna (Compute Module 5 only):
  AON GPIO5/6 are SD card-detect / SD_FLG on Raspberry Pi 5, but on CM5 they
  drive the antenna switch (Linux DT gpio-hogs: ant1 high, ant2 low = PCB
  antenna). The CM5 TF slot has no card-detect wire (Linux `broken-cd`).

The script is idempotent (it checks for its markers).
"""
import sys

MARK = "CYW43455-WIFI-PATCH"


def patch_base(t: str) -> str:
    if MARK + " base" in t:
        return t
    old = """  // wl_on_reg
  GpioWrite (BCM2712_GIO, 28, TRUE);
  GpioSetDirection (BCM2712_GIO, 28, BCM2712_GPIO_PIN_OUTPUT);
"""
    new = old + """
  // """ + MARK + """ base: the Wi-Fi SDIO host (SDIO2) is never handed to BrcmStbSdhciDxe,
  // so its config block is left at reset and Windows sdbus (a generic SDHCI driver)
  // never sees the fixed CYW43455. Program it the way Linux sdhci-brcmstb leaves it.
  // Reference values read from a CM5 Lite running Linux:
  //   CTRL=0x80003c03 PIN_SEL=2 CQ_CAP=0x30c8 MAX_50MHZ=0.
  MmioAndThenOr32 (BCM2712_BRCMSTB_SDIO2_CFG_BASE + 0x0 /* SDIO_CFG_CTRL */,
                   ~(UINT32)BIT30 /* SDCD_N_TEST_LEV */, BIT31 /* SDCD_N_TEST_EN: force card present */);
  // Do NOT set the SDIO_CFG_MAX_50MHZ_MODE strap override (0x1AC): Linux only does that
  // for SDR50/SDR104 hosts; with it set every SDIO response failed.
  MmioWrite32 (BCM2712_BRCMSTB_SDIO2_CFG_BASE + 0x4C /* SDIO_CFG_CQ_CAPABILITY */, (3 << 12) | 200);
  MmioAndThenOr32 (BCM2712_BRCMSTB_SDIO2_CFG_BASE + 0x44 /* SDIO_CFG_SD_PIN_SEL */,
                   ~(UINT32)(BIT1 | BIT0), BIT1 /* SD */);
"""
    assert old in t, "wl_on_reg block not found (unexpected rpi5-uefi version)"
    t = t.replace(old, new, 1)
    # GIO_PINxx_ALT_SD2 (4/3) are BCM2712 C0 function numbers. On D0 silicon sd2 is
    # fsel 1 on GPIO30..35 (Linux drivers/pinctrl/bcm/pinctrl-bcm2712.c, D0 table).
    for pin in range(30, 36):
        o = "GpioSetFunction (BCM2712_GIO, %d, GIO_PIN%d_ALT_SD2);" % (pin, pin)
        assert o in t, o
        t = t.replace(o, "GpioSetFunction (BCM2712_GIO, %d, IsD0 ? 1 : GIO_PIN%d_ALT_SD2);" % (pin, pin))
    if "#include <Library/IoLib.h>" not in t:
        t = t.replace('#include "Peripherals.h"', '#include <Library/IoLib.h>\n#include "Peripherals.h"', 1)
    return t


def patch_antenna(t: str) -> str:
    if MARK + " antenna" in t:
        return t
    old = """  // SD card detect
  GpioSetFunction (BCM2712_GIO_AON, 5, GIO_AON_PIN5_ALT_SD_CARD_G);
  GpioSetPull (BCM2712_GIO_AON, 5, BCM2712_GPIO_PIN_PULL_UP);
"""
    new = """  // """ + MARK + """ antenna: board type from the revision code (bits 4..11):
  // 0x18 CM5, 0x1A CM5 Lite.
  if ((((mBoardRevisionCode >> 4) & 0xFF) == 0x18) || (((mBoardRevisionCode >> 4) & 0xFF) == 0x1A)) {
    // CM5: AON5/6 drive the antenna switch (Linux ant1-hog high, ant2-hog low = PCB antenna).
    GpioWrite (BCM2712_GIO_AON, 5, TRUE);
    GpioSetDirection (BCM2712_GIO_AON, 5, BCM2712_GPIO_PIN_OUTPUT);
    GpioWrite (BCM2712_GIO_AON, 6, FALSE);
    GpioSetDirection (BCM2712_GIO_AON, 6, BCM2712_GPIO_PIN_OUTPUT);
    // No card-detect wire on CM5: treat the TF slot like Linux `broken-cd` (force presence).
    mSdController.IsSlotRemovable = FALSE;
  } else {
    // SD card detect
    GpioSetFunction (BCM2712_GIO_AON, 5, GIO_AON_PIN5_ALT_SD_CARD_G);
    GpioSetPull (BCM2712_GIO_AON, 5, BCM2712_GPIO_PIN_PULL_UP);
  }
"""
    assert old in t, "card-detect block not found (unexpected rpi5-uefi version)"
    t = t.replace(old, new, 1)
    if '#include "RpiPlatformDxe.h"' not in t:
        t = t.replace('#include "Peripherals.h"', '#include "Peripherals.h"\n#include "RpiPlatformDxe.h"', 1)
    return t


def main() -> int:
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    if len(args) != 1:
        print(__doc__)
        return 2
    path = args[0]
    with open(path, encoding="utf-8", newline="") as f:
        t = f.read()
    t = patch_base(t)
    if "--antenna" in sys.argv[1:]:
        t = patch_antenna(t)
    with open(path, "w", encoding="utf-8", newline="") as f:
        f.write(t)
    print("patched", path)
    return 0


if __name__ == "__main__":
    sys.exit(main())
