# Hardware bring-up results

Board: Raspberry Pi CM5 (BCM2712) on the TypixDeck carrier. The DWC2 root
port is wired to an FE2.1 USB 2.0 multi-TT hub; behind it: the built-in
QMK keyboard (C182:6B11), an ESP32-S3 USB Audio 2.0 + CDC composite device
(303A:80C3), and an external receiver (17EF:6216).
OS: Windows 11 ARM64 26100. Firmware: rpi5-uefi line without any USB power
change. Pi5Mailbox 0.1.0.17 with the power extension
(`../pi5mailbox-power/`). Remote access only (no keyboard, no debugger).
Dates: 2026-12-01.

## Power

* `SET_POWER_STATE(3, on)` through Pi5Mailbox is accepted; the following
  `GET_POWER_STATE(3)` keeps answering 0 (also seen from UEFI), so the state
  read-back is not usable on BCM2712. With `MailboxIgnoreState = 1` the
  driver proceeds and reads `GSNPSID = 0x4F54280A` (core 2.80a): the block
  is powered and clocked.
* `GUSBCFG` already had `FORCEHOSTMODE` set before the driver touched it.
  Whether the domain was already on before the SET is not known.
* Core: 8 host channels, 4080-word data FIFO, UTMI+ 8-bit (60 MHz), internal
  DMA capable (unused: slave mode).

## Enumeration (`ForceFullSpeed = 1`)

| Check | Result |
|---|---|
| Root port | `HPRT = 0x21405`: connected, enabled, powered, speed FS; `HFIR = 60000` |
| Speeds (hub IOCTL) | hub FS (address 1), keyboard FS (2), ESP32-S3 FS (3), receiver FS (4) |
| Device Manager | Generic USB Hub, HID Keyboard Device + consumer/system control, ESP32 "usb uac" (MEDIA) + "USB Serial Device", HID mouse; all OK |
| Split transactions | none (`DiagCntSsplit = 0`) |
| Errors | `XferError`, `XactErr`, `BblErr`, `DataTglErr`, `XferTimeout`: 0 throughout |

## Transfers

| Type | Evidence |
|---|---|
| Control | hundreds of control transfers, only class-request STALLs (expected HID behaviour) |
| Interrupt IN | NAK polling every 8 frames per HID endpoint; hub status-change pipe completes with data after a port reset |
| Bulk | ESP32 CDC: COM port opens; with DTR the device's 1 Hz statistics arrive (bulk IN) |
| Isochronous OUT (speaker, 196 B/frame) | 20 s 1 kHz tone: ~20,000 packets, ~3.85 MB (~192 kB/s), 0 errors (0.7.2) |
| Isochronous IN (feedback, 3 B/frame) | ~20,000 packets / 60 kB per 20 s, 0 errors (0.7.2; 0.7.0 lost every IN packet to FRMOVRUN because IN was armed for the current frame) |
| Device side | ESP32 statistics per 20 s play: 20,033-20,039 packets, ~3.85 MB, no new >1.5 ms gaps |

Audible output was **not verified** (nobody at the device during the run).
Keyboard and mouse input were confirmed by a person afterwards (0.8).
A play with the CDC port held open (DTR) was also counted by the device
(20,039 packets, 3,848,376 B).

## Robustness

* Driver stop/start (disarm/arm, 4 cycles): every request accounted for
  (`XferStarted` + driver SET_ADDRESS = `XferOk` + `XferStall` +
  `XferCancelled`; `IsoUrbs` = ok + failed + cancelled), no hang.
* `pnputil /restart-device`: receiver x3, ESP32 x2, hub x2: all children
  back, address assignment 17/17 OK.
* Idle soak 31 min: ~1400 interrupts/s (SOF 1 kHz while interrupt endpoints
  are polled), all error counters 0, interrupt + DPC time ~0.1 % CPU.
* Not tested: low-speed devices behind the FS hub (none present),
  `ForceFullSpeed = 0` (high speed + splits), surprise removal, D3, Driver
  Verifier.

## Nested hubs and a high-speed-only webcam (0.8.1)

* Up to 0.8 the root port reported `ROOTHUB_20PORT_INFO.HubDepth = 1`. The
  field is the hub depth *limit*, so USBHUB3 refused any hub behind the
  first one ("Too many USB hubs", Code 10). 0.8.1 reports 5 (USB 2.0).
* With 0.8.1 a webcam with a built-in hub (1A86:8091 hub, 0C45:636F camera,
  separate UAC function) enumerates behind the FE2.1: hub, camera node and
  the camera's speaker/microphone endpoints all OK, audio regression clean.
* At full speed this camera's configuration has **only the VideoControl
  interface** (no VideoStreaming interface, no formats): no video is
  possible with `ForceFullSpeed = 1`; Windows lists no video capture
  source. Video needs the high-speed root port (camera through HS hubs,
  no split for the camera itself) plus HS isochronous; the FS devices on
  the same bus (keyboard, ESP32 audio) then need split transactions,
  including split isochronous for the audio (not implemented).
