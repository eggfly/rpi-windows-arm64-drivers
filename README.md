# rpi-windows-arm64-drivers

[繁體中文](README.zh-TW.md)

A collection of open-source **Windows 11 ARM64 drivers** (and the firmware
patches they need) for **Raspberry Pi** boards. Each driver lives in its own
directory under [`drivers/`](drivers/), with its own README, build script,
INF files and licence.

> **Unofficial.** This is a community project. It is not official Raspberry Pi
> or Microsoft software and is not affiliated with or endorsed by Raspberry Pi
> Ltd, Microsoft, Broadcom or Infineon/Cypress. Everything here is
> experimental, test-signed kernel code: use it on machines you can afford to
> reinstall.

## Supported boards

| Board | SoC | Status |
|---|---|---|
| Compute Module 5 (Lite) | BCM2712 D0 | **primary target**; Wi-Fi verified on the CM5 IO Board, usb-dwc2 on a CM5 carrier with an on-board USB 2.0 hub |
| Raspberry Pi 5 | BCM2712 | primary target; same SoC and code path as CM5, but the Wi-Fi driver has not been tested on it yet |
| Raspberry Pi 4 / CM4 / Pi 400 | BCM2711 | **untested** (different SD host and UEFI) |

Getting Windows 11 ARM64 to boot on the board is out of scope here; this
repository assumes a working [rpi5-uefi](https://github.com/damian5466/rpi5-uefi)
setup and adds drivers on top of it.

## Drivers

| Function | Directory | Status | Licence |
|---|---|---|---|
| Wi-Fi: CYW43455 over SDIO (NDIS 6.30 Native 802.11 miniport) | [`drivers/wifi-cyw43455`](drivers/wifi-cyw43455/README.md) | **works on CM5**: WPA2-PSK verified on 2.4 GHz and 5 GHz (433 Mbps link), DHCP, ~30/15 Mbps on 2.4 GHz (5 GHz throughput not measured); WPA3, sleep/resume untested | GPL-3.0-or-later |
| USB 2.0 host: Synopsys DWC2 (UCX client, for the CM5/CM4 USB 2.0 OTG pins) | [`drivers/usb-dwc2`](drivers/usb-dwc2/README.md) | **experimental**: on a CM5 carrier with the root port forced to full speed, a USB hub, HID keyboard/mouse, CDC serial and a UAC2 audio device enumerate and start; control, bulk, interrupt and full-speed isochronous transfers run with 0 transaction errors. Keyboard and mouse input confirmed by a person. **Not verified by a person:** audible output. High speed / split transactions untested. Needs the USB power domain switched on (next two rows) | MIT (+ BSD-2-Clause files from FreeBSD) |
| Pi5Mailbox power-control extension | [`drivers/usb-dwc2/pi5mailbox-power`](drivers/usb-dwc2/pi5mailbox-power/README.md) | patch for damian5466/rpi5-windows-drivers `Pi5Mailbox`: kernel-only IOCTL that switches the firmware "USB" power domain; **used for the usb-dwc2 results above** | BSD-2-Clause-Patent |
| UEFI patches (rpi5-uefi / edk2-platforms) | [`uefi/`](uefi/README.md) | CM5 Wi-Fi base patch (SDIO2 pin mux + host config on BCM2712 D0): **required and verified** for the Wi-Fi driver; CM5 antenna / TF card-detect: optional, built, less tested; DWC2 USB power domain at boot: **built, untested on hardware** | BSD-2-Clause-Patent |
| Bluetooth: CYW43455 UART HCI | - | planned | - |
| Display: RP1 DPI | - | a UEFI GOP patch exists but is untested on hardware; not in this repository yet | - |
| Touch: Goodix GT911 (I2C, HID touch screen) | - | moved: board-specific (TypixDeck carrier), now in [TypixNode/TypixDeck-windows-drivers](https://github.com/TypixNode/TypixDeck-windows-drivers) | - |
| On-board SD / eMMC | - | not started, community wanted | - |
| GPU (V3D) | - | not started, community wanted | - |
| NVMe SSD (M.2 / PCIe) boot | - | **not working here**: booting Windows from NVMe on CM5 blue-screens (0x7B / 0xED) even with the community-patched `stornvme`; TF card is the only boot path verified so far. Help wanted | - |

Only drivers that exist have a directory. Plans and help-wanted items are in
[docs/ROADMAP.md](docs/ROADMAP.md).

## Repository layout

```
drivers/<class>-<chip>/   one driver per directory: README, src/, inf/, build.ps1, licence
uefi/                     firmware (rpi5-uefi / edk2-platforms) patches shared by drivers
tools/                    shared helpers: test certificate, GPIO/pin-mux dump
docs/                     build and install guides, contributing, roadmap, adding a driver
```

## Quick start

1. **Firmware.** Build and boot rpi5-uefi with the patch in [`uefi/`](uefi/README.md)
   (needed for the Wi-Fi chip on BCM2712 D0).
2. **Build machine.** Install Visual Studio 2022 ARM64 C++ tools and WDK
   10.0.26100 ([docs/BUILD.md](docs/BUILD.md)), then run the driver's
   `build.ps1`, for example:

   ```bat
   powershell -NoProfile -ExecutionPolicy Bypass -File drivers\wifi-cyw43455\build.ps1 -Output C:\build\wifi-cyw43455
   ```

3. **Target.** Turn on test signing and create the test certificate
   ([docs/INSTALL.md](docs/INSTALL.md)):

   ```powershell
   powershell -NoProfile -ExecutionPolicy Bypass -File tools\new_test_cert.ps1
   ```

4. Install the driver as described in its README, e.g.
   [drivers/wifi-cyw43455](drivers/wifi-cyw43455/README.md#quick-start).

## Licensing

The repository as a whole is **MIT** ([LICENSE](LICENSE)), except for
directories that carry their own licence file, which are governed by that
file:

* [`drivers/wifi-cyw43455/`](drivers/wifi-cyw43455/README.md):
  GPL-3.0-or-later, because it is derived from GPL code; its firmware blobs in
  `fw/` keep their vendors' redistribution terms.
* [`drivers/usb-dwc2/`](drivers/usb-dwc2/README.md): MIT, except the files
  derived from FreeBSD `dwc_otg` (BSD-2-Clause, notices kept) and the
  Pi5Mailbox patch (BSD-2-Clause-Patent); see its `NOTICE.md`.
* [`uefi/`](uefi/README.md): BSD-2-Clause-Patent ([uefi/LICENSE](uefi/LICENSE)),
  the licence of edk2.

Shared tools in `tools/` and the documentation are MIT. New drivers written
from scratch are MIT by default. Details:
[LICENSE-POLICY.md](LICENSE-POLICY.md).

## Contributing

Test reports from boards nobody has tried yet are as welcome as code. See
[docs/CONTRIBUTING.md](docs/CONTRIBUTING.md), and
[docs/ADDING_A_DRIVER.md](docs/ADDING_A_DRIVER.md) if you want to add a new
driver.

## Credits

* [damian5466/rpi5-uefi](https://github.com/damian5466/rpi5-uefi) - the UEFI
  firmware this work runs on.
* [CalamityNT/Calamity](https://github.com/CalamityNT/Calamity) (ReactOS fork,
  by Ahmed ARIF) - origin of the CYW43455 driver code.
* [damian5466/rpi5-windows-drivers](https://github.com/damian5466/rpi5-windows-drivers) -
  `Pi5Mailbox`, extended by the patch in `drivers/usb-dwc2/pi5mailbox-power/`.
* FreeBSD `dwc_otg` (Hans Petter Selasky, Daisuke Aoyama, Aleksandr Rybalko) -
  origin of the DWC2 host channel engine.
* Linux `brcmfmac` (ISC-licensed parts) and the Raspberry Pi Linux kernel -
  reference behaviour.

Trademarks: Raspberry Pi is a trademark of Raspberry Pi Ltd; Microsoft and
Windows are trademarks of Microsoft Corporation; other names belong to their
owners. Their use here is descriptive only.
