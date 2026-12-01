# UEFI patch: make the CYW43455 visible to Windows on BCM2712 D0

Shared firmware patches for the drivers in this collection. The main one is
needed by the Wi-Fi driver
[`drivers/wifi-cyw43455`](../drivers/wifi-cyw43455/README.md); the others are
listed under [Files](#files) (DWC2 USB power domain for
[`drivers/usb-dwc2`](../drivers/usb-dwc2/docs/DESIGN.md), GT911 touch ACPI node).

That driver is a *function* driver. It only loads if
Microsoft's inbox `sdbus.sys` enumerates the Wi-Fi chip as
`SD\VID_02D0&PID_4345&FN_1/2/3`. With the stock
[damian5466/rpi5-uefi](https://github.com/damian5466/rpi5-uefi) v0.3-8
firmware that does **not** happen on BCM2712 **D0** silicon (Compute Module 5,
newer Raspberry Pi 5 boards), for two reasons:

| # | Problem | Symptom | Fix (this patch) |
|---|---|---|---|
| 1 | `GIO_PIN30..35_ALT_SD2` (4 / 3) are the **C0** function numbers. On **D0** the SD2 function on GPIO30-35 is **fsel 1** (Linux `pinctrl-bcm2712.c`, D0 table). | The SD host sees a card but every CMD5 fails with end-bit / index / CRC errors. | `GpioSetFunction(..., IsD0 ? 1 : GIO_PINxx_ALT_SD2)` |
| 2 | SDIO2 (the Wi-Fi host, config block at `BCM2712_BRCMSTB_SDIO2_CFG_BASE`) is never handed to `BrcmStbSdhciDxe`, so its config block stays at reset values. | `ACPI\BRCM5D12\1` (the Wi-Fi SD host) starts, but no `SD\...` child ever appears. | Program it like Linux `sdhci-brcmstb` leaves it: `SDIO_CFG_CTRL` force card-detect (`BIT31`=1, `BIT30`=0), `SDIO_CFG_CQ_CAPABILITY = 0x30C8`, `SDIO_CFG_SD_PIN_SEL = SD (2)`. |

Do **not** set the `SDIO_CFG_MAX_50MHZ_MODE` strap override (offset `0x1AC`):
Linux only does that for SDR50/SDR104 hosts, and with it set every SDIO
response failed.

Reference values read from a CM5 Lite running Linux with Wi-Fi working:
`SDIO_CFG_CTRL=0x80003c03`, `SD_PIN_SEL=2`, `CQ_CAPABILITY=0x30c8`,
`MAX_50MHZ=0`; host control 2 `0x800c` (1.8 V signalling, DDR50), clock
50 MHz, 4-bit bus.

The upstream bug for (1) dates back to the original Raspberry Pi 5 UEFI port
(written for C0 silicon) and was carried over unchanged.

## Optional: CM5 antenna and TF card-detect (`--antenna`)

On Raspberry Pi 5, AON GPIO5 is `SD_CDET_N` and AON GPIO6 is `SD_FLG_N`. On
Compute Module 5 they drive the **antenna switch** (Linux DT gpio-hogs:
`ant1` output-high, `ant2` output-low = on-board PCB antenna), and the TF slot
has no card-detect wire (Linux uses `broken-cd`). The stock UEFI routes AON5 to
SD card-detect on every board. The optional patch, applied only when the board
revision code says CM5 / CM5 Lite, drives AON5 high and AON6 low and marks the
TF slot non-removable.

This part has been built but is less tested than the base patch; the Wi-Fi
results in the [Wi-Fi driver README](../drivers/wifi-cyw43455/README.md) were
obtained with the base patch.

## Files

| File | What |
|---|---|
| `apply_cm5_wifi_patch.py` | Idempotent patcher for `edk2-platforms/.../RpiPlatformDxe/Peripherals.c` (`--antenna` for the optional part). |
| `edk2-platforms-cm5-wifi-base.patch` | The same base change as a unified diff (`cd edk2-platforms && patch -p1 < ...`), against the `edk2-platforms` commit pinned by rpi5-uefi `21c5034` (`313a8915`). |
| `edk2-platforms-cm5-antenna.patch` | The optional antenna change, to apply on top of the base patch. |
| `edk2-platforms-typixdeck-gt911-acpi.patch` | **Board-specific, untested on hardware.** For the GT911 touch driver [`drivers/touch-gt911`](../drivers/touch-gt911/README.md) on the TypixDeck CM5 carrier: moves I2C1's `PinFunction` from GPIO2/3 to GPIO10/11 and adds `\_SB.RP1B.TPD0` (`TPDK0911`, `I2cSerialBusV2` 0x5D on I2C1 + `GpioInt` GPIO27). Only for boards where GPIO10/11 carry the touch I2C; it removes I2C1 from header pins 3/5. Touches only `AcpiTables/Rp1Peripherals.asi`, so it applies on top of the base patch. |
| `edk2-platforms-bcm2712-usb-hcd-power.patch` | **Built, untested on hardware.** For [`drivers/usb-dwc2`](../drivers/usb-dwc2/docs/DESIGN.md): at ReadyToBoot (ACPI mode) switches on the firmware power domain of the BCM2712 DWC2 (`USB0`, `RPI101A`), which nothing else in the Windows boot path does. Uses `SET_POWER_STATE` device 3 like Linux `raspberrypi-power.c` does for USB on every SoC, reads it back with `GET_POWER_STATE`, and only falls back to `SET_DOMAIN_STATE` domain 7 if that does not report "on". Adds a boot-time `Property()` member at the end of `RASPBERRY_PI_FIRMWARE_PROTOCOL`. Result in the volatile variable `UsbHcdPowerStatus` (`gRpiPlatformFormSetGuid`). Build switch `-D RPI_USB_HCD_POWER_ON=0/1` (default 1). Applies on pristine `313a8915` and on top of the base patch; no ASL change. |
| `build_rpi5_uefi.sh` | Clone rpi5-uefi `21c5034` with its pinned submodules, apply the patch, build `RPI_EFI.fd` on aarch64 Linux. |

## Verifying on Windows

After booting the patched `RPI_EFI.fd`:

```powershell
Get-PnpDevice | ? InstanceId -like 'SD\VID_02D0*' | ft Status,Problem,InstanceId
```

You should see `FN_1`, `FN_2` and `FN_3` (before any driver is installed they
show up as "Generic SDIO Device" with a missing-driver problem code).
[`drivers/wifi-cyw43455/tools/wifi_diag.ps1`](../drivers/wifi-cyw43455/tools/wifi_diag.ps1)
checks this and the layers below it;
[`tools/win_pin_dump.ps1`](../tools/win_pin_dump.ps1) shows the GPIO28-35 mux state if the GPIO driver of
your Windows image publishes `BcmGpioDiagnostics`. Expected on D0:
GPIO28 (WL_ON) output high, GPIO29 (BT_ON) output high, GPIO30-35 mux 1 with
pull-ups on CMD/D0-D3.

## Licence

Everything in this directory (the scripts `apply_cm5_wifi_patch.py` and
`build_rpi5_uefi.sh`, this README and the `.patch` files) is
**BSD-2-Clause-Patent**, the licence of edk2 / edk2-platforms; full text in
[`LICENSE`](LICENSE). The scripts carry
`SPDX-License-Identifier: BSD-2-Clause-Patent`. The `.patch` files modify
edk2-platforms files (`RpiPlatformDxe/Peripherals.c` and `ConfigTable.c`,
`RpiFirmwareDxe.c`, `Protocol/RpiFirmware.h`, `RPi5.dsc`, `Rp1Peripherals.asi`),
which are themselves BSD-2-Clause-Patent; our changes are offered under the same
licence, and the upstream copyright and licence headers are left
unchanged. The power-domain patch only uses Linux sources as hardware
documentation (tag numbers and device ids); no Linux code is copied. This directory is not covered by the GPL of the Wi-Fi driver. See
[`../LICENSE-POLICY.md`](../LICENSE-POLICY.md).

Not verified: the patched UEFI was not rebuilt from these exact files after
they were extracted for publication.
