# Roadmap / help wanted

Status legend: **verified** on hardware, **untested**, **missing**, **planned**
(nobody has started), **community wanted** (no one on the project plans to
do it; help welcome).

## Drivers

| Function | Directory | Status | Notes |
|---|---|---|---|
| Wi-Fi: CYW43455 (SDIO) | [`drivers/wifi-cyw43455`](../drivers/wifi-cyw43455/README.md) | **verified** on CM5 (WPA2-PSK, 2.4 and 5 GHz) | details below |
| USB 2.0 host: Synopsys DWC2 (UCX) | [`drivers/usb-dwc2`](../drivers/usb-dwc2/README.md) | **experimental**: at full speed on CM5, control/bulk/interrupt/isochronous transfers work at packet level (hub, HID, CDC, UAC2); keyboard and mouse input confirmed by a person; audible output not verified by a person ([BRINGUP_RESULTS.md](../drivers/usb-dwc2/docs/BRINGUP_RESULTS.md)) | missing: high speed with split transactions (M4 untested), HS isochronous (M6b), suspend/resume (M5); the USB power domain needs the Pi5Mailbox extension or the UEFI patch (untested) |
| Bluetooth: CYW43455 UART HCI | - | **planned** | same chip as the Wi-Fi; the Pi wires BT to a UART, so this is a separate driver (UART HCI transport for the Windows Bluetooth stack) |
| Display: RP1 DPI | - | **planned** | a UEFI GOP patch exists but is untested on hardware; it is not in this repository yet |
| Touch: GT911 (I2C) | - | moved | the TypixDeck-specific GT911 driver (and its ACPI patch) lives in [TypixNode/TypixDeck-windows-drivers](https://github.com/TypixNode/TypixDeck-windows-drivers); a generic ACPI/SPB GT911 driver for other boards would be welcome here |
| On-board SD / eMMC | - | not started, **community wanted** | |
| GPU (V3D) | - | not started, **community wanted** | |
| NVMe SSD boot | - | not working, help wanted | Booting Windows from NVMe on CM5 blue-screens (0x7B / 0xED) even with the community-patched `stornvme`; root cause not found yet. TF card boot is the only verified path |

How to add one: [ADDING_A_DRIVER.md](ADDING_A_DRIVER.md).

## Tooling

| Item | Status |
|---|---|
| `tools/new_test_cert.ps1`, `drivers/wifi-cyw43455/tools/install.ps1` | syntax-checked only in their published form; a clean end-to-end run still to be reported |
| `uefi/` patch files | not rebuilt into a UEFI image from the published files |
| `drivers/wifi-cyw43455/linux-ref/` build recipe | out-of-tree recipe not replayed verbatim |
| Production (non-test) signing | **missing** for every driver |

## Wi-Fi: CYW43455

### Boards

| Board | SoC / SD host | Status |
|---|---|---|
| Compute Module 5 (Lite) + CM5 IO Board | BCM2712 D0, SDIO2 via Microsoft sdbus | **verified** |
| Raspberry Pi 5 (D0 stepping) | same path as CM5 | **untested** - same code path as CM5; the optional `--antenna` UEFI part only acts on CM5 revision codes |
| Raspberry Pi 5 (C1 stepping) | BCM2712 C1 | **untested** - the pin-mux part of the UEFI patch is a no-op there; the SDIO2 config part is probably still needed |
| Raspberry Pi 4 / CM4 / Pi 400 | BCM2711, different SD host (Arasan / emmc2) and UEFI | **untested** - needs a UEFI/ACPI that exposes the Wi-Fi SDIO host to sdbus |
| Raspberry Pi 3B+ | BCM2837B0 | **untested** |
| Raspberry Pi 3B / Zero W (BCM43430) | BCM2837 / BCM2835 | **untested**; 43430 firmware is shipped and in the INF |

Test reports for any of these are the most useful contribution right now
(see [CONTRIBUTING.md](CONTRIBUTING.md)).

### Features

| Item | Status | Notes |
|---|---|---|
| WPA2-PSK (AES) on 2.4 GHz | **verified** | |
| WPA2-PSK (AES) on 5 GHz | **verified** (2 APs, 433 Mbps link) | throughput not measured; PHY type is always reported to Windows as 802.11n; country setting may matter (`CountryCode`) |
| WPA3-SAE | **untested** | firmware has SAE offload; ExtSTA attributes currently advertise open + WPA/WPA2-PSK only |
| Open networks, WPA2-Enterprise | **untested** | |
| Disconnect / roaming / reconnect | **untested** | |
| Auto-connect at boot | **untested** | |
| Sleep / resume, modern standby | **untested** | |
| Real WLAN MAC | **missing** | the chip OTP has the Broadcom placeholder; on Pi the MAC comes from the Pi firmware (device tree). Today: generated MAC or registry `MacAddress`. Reading it from the Pi firmware mailbox/ACPI would fix this. |
| Interrupt-driven I/O | **missing** | F1 card interrupt count is 0; everything runs on a 10 ms poll |
| F2 block-mode transfers | **missing** | F2 data uses byte mode in <= 512-byte chunks |
| Host-side TX glomming | **missing** | |
| WL_REG_ON power cycle before card re-init | **missing** | UEFI/ACPI `_RST`/power resource, or a filter, so sdbus re-initialisation no longer loses the chip ([DESIGN.md](../drivers/wifi-cyw43455/docs/DESIGN.md) section 3) |
| Multicast list to firmware | **missing** | recorded only |
| Firmware console / trap dump | **missing** | |
| KSO sleep / save-restore deep sleep | **missing** | chip never sleeps |
| Production signing | **missing** | test-signed only |
| WiFiCx port | idea | Native 802.11 is legacy; a WiFiCx (KMDF) driver would be the long-term path |
| Bluetooth | not in this driver | the Pi uses UART for BT; planned as a separate driver (see above) |

### Throughput

Measured 30 Mbps down / 15 Mbps up on 2.4 GHz (Linux: 40-50 Mbps on the same
chip). Interrupts, F2 block mode and TX glomming are the expected wins.
