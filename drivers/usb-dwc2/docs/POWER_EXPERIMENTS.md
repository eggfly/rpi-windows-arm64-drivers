# Powering the BCM2712 DWC2: what happened with usb1 and what to try next

Written 2026-12-01. Nothing here has run on hardware yet except where it
says "observed".

## 1. Observed with firmware usb1 (`21c5034-cm5wifi-dpi1-bl100-usb1`)

Three cold boots after replacing `RPI_EFI.fd`: boots 1 and 2 black screen
(backlight on, no UEFI logo, no Windows, no Wi-Fi; boot 1 the hub/ESP32 saw a
USB host for the first time, boot 2 not), boot 3 normal. Boot 3
`UsbHcdPowerStatus` (patch 0004 layout):

| Word | Field | Value | Meaning |
|---|---|---|---|
| 0 | Version | 1 | |
| 1 | Final | 0 | domain not on |
| 2 | LegacySetStatus | 7 | `EFI_DEVICE_ERROR` (0x8000000000000007, low 32 bits) from `RpiFirmwareSetPowerState(3, on, wait)` |
| 3 | LegacyGetStatus | 0 | `GET_POWER_STATE(3)` succeeded... |
| 4 | LegacyGetState | 0 | ...and says: present (bit1 = 0), **off** (bit0 = 0) |
| 5 | DomainSetStatus | 7 | `SET_DOMAIN_STATE(7,1)`: `EFI_DEVICE_ERROR` from our `Property()`, which only returns that when the firmware's buffer response word is not 0x80000000; a mailbox timeout would have returned `EFI_TIMEOUT` (0x12). So the firmware **refused** the new-interface request |
| 6 | DomainGetStatus | 0 | `GET_DOMAIN_STATE(7)` answered (an unknown tag would give `EFI_UNSUPPORTED`)... |
| 7 | DomainGetState | 0 | ...off |

`RpiFirmwareSetPowerState` folds three cases into `EFI_DEVICE_ERROR`: a
mailbox timeout (MailboxTransaction gives up only after 0x8000000 status
polls, i.e. seconds), a firmware error response, or a correct response whose
state bit 0 is clear ("did not turn on"). Since the GET right after it
worked, a timeout is unlikely; it was a refusal or "still off". It was not
"called too late": ReadyToBoot is before ExitBootServices and the following
GETs were served normally. Patch 0005 logs the raw response word to tell the
cases apart.

Differences to Linux (`drivers/pmdomain/bcm/raspberrypi-power.c`, rpi-6.12.y):
Linux always uses the legacy tag for USB with **state = 1, without the
"wait" bit** (UEFI's `SetPowerState(..., Wait=TRUE)` sends 3), does not check
the returned state, and does it late (genpd attach when the dwc2 driver
probes, only if `usb@480000` is enabled by an overlay). The VPU bootloader
does not power it for Linux (the node is `disabled` by default).

## 2. Why boots 1 and 2 may have failed (candidates, most likely first)

1. **NVRAM reset by the file swap, not USB.** With `FILE_NVRAM = FALSE`, the
   UEFI variables (Windows Boot Manager `Boot####`, `BootOrder`, settings)
   are stored inside `RPI_EFI.fd` (0x1d0000-0x1f0000) and written back to
   the SD card. The board's file (c693e2f0) is therefore c9fd2d32 plus
   variables; the new file started from defaults. A missing Windows boot
   entry sends BDS to its fallbacks (removable media, network, setup UI on a
   console that may not be the panel) and can look exactly like a black
   screen with backlight. Check: copy the board's `RPI_EFI_usb1_flaky.fd`
   and the restored file to the host; `nvram_transplant.py --reference`
   proves whether they differ from the build outputs only in the NV region,
   and comparing their variable stores shows what boots 1-2 changed.
   The "no UEFI logo" detail points the same way: the logo is drawn before
   ReadyToBoot, i.e. before the usb1 code runs at all.
2. **Domain power-on succeeded (boot 1: the hub saw a host) and broke
   something later.** Candidates: (a) the firmware's power-up is slow when
   "wait" is set, so a reply arrives after `MailboxTransaction` stopped
   polling; the late reply sits in the mailbox FIFO and the next owner
   (UEFI's next call, or `Pi5Mailbox.sys`, which treats a foreign reply as a
   fatal fault) desynchronises; (b) powering the block changes clocks or
   resets shared logic the VPU/DPI/RP1 path depends on; (c) the core comes up
   in device/OTG mode and drives the bus (would explain the ESP32 reacting).
   An interrupt storm on GSI 105 is unlikely: after reset `GAHBCFG.GLBLINTRMSK`
   is 0 and Windows never enables the SPI without a driver (dwc2hcd was
   refused by its gate).
3. **Windows touching `ACPI\RPI101A`**: ruled out for these boots (gate
   closed: problem 31, no register access).

Separating 1 from 2 needs the NVRAM transplant **and** a firmware that only
powers the domain when explicitly armed. 0005 provides both.

## 3. Path A: firmware 0005 ("usb2arm"), recommended first

`RPI_EFI_dpi_auto_usb2arm.fd` (`eb175147…8684` before transplant) = c9fd2d32
sources + 0004 + 0005. Not armed, it does nothing (same behaviour as
c9fd2d32). Armed by `USBPWR.ARM` on PI5BOOT, it deletes the file and flushes
the FAT before any mailbox call, then logs every step to `USBPWR.LOG`.
Tools: TypixDeck `scripts/cm5_windows/dpi/` (`nvram_transplant.py`,
`usbpwr_arm.ps1`).

| Step | Do | Readback | Rollback |
|---|---|---|---|
| A0 | On the host: `nvram_transplant.py RPI_EFI_dpi_auto_usb2arm.fd <board RPI_EFI.fd> usb2arm_nv.fd --reference RPI_EFI_dpi_auto.fd` | "0 bytes differ outside the NV region" | - |
| A1 | Copy `usb2arm_nv.fd` to PI5BOOT as `RPI_EFI.fd` (keep the old file as `.bak`), create an empty `USBPWR.LOG` (`usbpwr_arm.ps1 -LogEveryBoot`), power-cycle **3 times** | Windows boots each time; `USBPWR.LOG` has one `mode 0` line per boot; version string `...-usb2arm` | copy `.bak` back |
| A2 | `usbpwr_arm.ps1 -Mode 4` (read-only), power-cycle | log: two GETs with response `0x80000000`, states; Windows boots | nothing to undo (one shot) |
| A3 | `usbpwr_arm.ps1 -Mode 1` (Linux-style on), power-cycle | log: SET response/state, GET polls until state 1 or 50 polls; then "ACPI tables installed"; does Windows boot? | if it hangs: power-cycle, the next boot is unarmed |
| A4 | Only if A3 reached Windows with `final 1`: `arm.ps1 -Hardware` of dwc2hcd (ForceFullSpeed default 1) | dwc2hcd `status.ps1 -Full`: `DiagSnpsId 0x4F54xxxx`, stage >= 9 | `arm.ps1 -Disarm` or reboot |
| A5 | If A3 hangs: repeat with `-Mode 2` and compare the logs | | |

Before A3: `bcdedit /set {current} bootlog yes` makes Windows write
`C:\Windows\ntbtlog.txt`, so a hang after "ACPI tables installed" can be
placed in Windows (last driver loaded) or before it.

## 4. Path B: power-on from Windows through Pi5Mailbox (no firmware change)

Pi5Mailbox owns the mailbox until reboot and exposes no power operation and no
raw tag path; touching the mailbox registers from another driver would inject
or steal replies (Pi5Mailbox then faults itself, killing RTC/EDID until
reboot). So B is: a small Pi5Mailbox extension (`../pi5mailbox-power/`,
whitelisted to device id 3) plus dwc2hcd `PowerOnViaMailbox = 1`, which
switches the domain on in D0Entry before the first register access, Linux
style (on, no wait bit, then polls GET every 50 ms up to 1 s), and never
touches MMIO if anything fails. It runs only when dwc2hcd is armed for the
session (volatile gate), so a hang is cleared by a reboot. A hang inside the
mailbox call cannot freeze dwc2hcd forever: it waits at most 15 s, then
gives up (DiagFailStage 0x40).

Works with the current firmware (c9fd2d32 + NVRAM), no reboot needed except
for rollback.

| Step | Do | Readback | Rollback |
|---|---|---|---|
| B1 | Install patched Pi5Mailbox 0.1.0.17 (re-sign with the test cert as for the other drivers; `pnputil /add-driver pi5mailbox.inf /install`); Pi5Mailbox does not allow a live restart ("RejectedRestarts"), so this takes effect at the **next reboot** | after the reboot: Pi5Mailbox started, `MailboxProbeFault` = 0, RTC time correct, display still works | reinstall 0.1.0.16 and reboot |
| B2 | dwc2hcd 0.5 installed (gate closed); `reg add ...\dwc2hcd\Parameters /v PowerOnViaMailbox /t REG_DWORD /d 1 /f`; `arm.ps1 -Hardware` | `DiagMboxPower 0`, `DiagMboxState 1`, `DiagMboxPolls`, then `DiagSnpsId 0x4F54xxxx`, `DiagStage` >= 9 | `arm.ps1 -Disarm`; reboot powers the domain off again (firmware default) |

## 5. Recommended order

1. A0-A2 (cheap, proves the NVRAM theory and that the GETs are harmless).
2. B1 can be staged at the same reboot as A1 (independent).
3. A3 (firmware power-on, logged). If it hangs at boot, B2 instead: power-on
   late, from Windows, like Linux.
4. Whichever powers the domain without a hang: dwc2hcd M1 with
   ForceFullSpeed = 1 (default), then M2 (hub enumerates as a full-speed
   hub, keyboard and ESP32 as plain FS devices).
