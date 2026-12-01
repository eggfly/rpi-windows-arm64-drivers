# DWC2 USB 2.0 host controller driver: design

Status (2026-12-01): M2-M4 code written (slave-mode engine ported from
FreeBSD in `src/hcd.c`, UCX glue in `src/usbdevice.c` / `src/xfer.c`), builds
clean, **never run on hardware**. The 0.1 skeleton bugchecked a CM5 at load
(cause under investigation); 0.4 added the boot gate described in
`../README.md`. 0.5 (2026-12-01) adds the full-speed root port policy
(default: no split transactions on TypixDeck, so M4 is optional there) and an
optional power-on through Pi5Mailbox; see `POWER_EXPERIMENTS.md` for the
usb1 firmware results. Earlier text below describes the plan. Everything below marked *(verify)* is an assumption
that needs a measurement before code depends on it.

Written 2026-12-01.

## 1. Goal and scope

Drive the Synopsys DesignWare HS OTG core ("DWC2") of BCM2712 (CM5 / Pi 5)
and BCM2711 (CM4 / Pi 4) as a **USB 2.0 host** under Windows 11 ARM64, so
that a high-speed hub on that port works with:

1. low/full-speed HID (keyboard, mouse) **behind the high-speed hub**, which
   needs split transactions (the minimum useful result);
2. high-speed bulk (mass storage, CDC, the ESP32-S3 composite device);
3. later: isochronous (USB audio), including FS isochronous behind the hub.

Device (gadget) mode and OTG role switching are out of scope.

The only existing Windows driver for this core is MCCI's closed
`mcci_dwchsotg_hcd.sys` (2019, non-commercial licence, binds `ACPI\DWC_OTG`),
so there is nothing to reuse on the Windows side.

## 2. Windows side: UCX client (KMDF)

### 2.1 Options considered

| Option | Verdict |
|---|---|
| **UCX client** (KMDF driver + `Ucx01000.sys` class extension, `ucxstub.lib`) | **chosen**. The documented way to write a non-xHCI host controller driver since Windows 10. The inbox hub driver `USBHUB3.sys` then enumerates hubs and devices, all class drivers (HID, USBSTOR/UASP, usbaudio2, WinUSB, CDC) work unchanged. |
| USBPORT miniport (the model EHCI/OHCI drivers used) | The miniport interface (`USBPORT_REGISTRATION_PACKET`) is not in the public WDK. Not an option for an open driver. |
| UDE (`UdeCx`, USB device emulation) | Meant for emulated devices: the client would have to enumerate every real device (and every hub) itself and present a flattened tree. Re-implements what USBHUB3 already does, and hub/TT handling would be ours. Rejected. |
| Monolithic: own HID/storage drivers on top of a private bus | Only HID would ever work. Rejected. |

### 2.2 UCX version

* WDK 10.0.26100 ships UCX headers and `ucxstub.lib` for **1.1 to 1.6**
  (`Include\10.0.26100.0\km\ucx\1.x`, `Lib\10.0.26100.0\km\arm64\ucx\1.x`,
  listed on the build VM).
* `ucxfuncenum.h` is identical in 1.4, 1.5 and 1.6 (diffed); 1.4 to 1.6 only
  add `NTAPI` annotations and two `PARENT_HUB_FLAGS` bits.
* The stub binds only to a runtime UCX with the same major and an equal or
  higher minor version (Microsoft Learn, "Developing Windows drivers for USB
  host controllers"). The build VM (Windows 11 26200 ARM64) has
  `ucx01000.sys` 10.0.26100.9818; the minor version it implements is not
  visible in the file version *(verify: the driver loading at M1 proves it)*.
* Decision: build against **UCX 1.4** (`build.ps1 -UcxVersion`), KMDF 1.33
  (same as the damian5466 Pi 5 driver set that targets 26200).

### 2.3 Objects and callbacks

Order in `EvtDriverDeviceAdd` (implemented in the skeleton):
`UcxInitializeDeviceInit` → PnP/power callbacks → `WdfDeviceCreate` →
default queue whose `EvtIoDeviceControl` forwards to `UcxIoDeviceControl` →
`WdfInterruptCreate` → `UcxControllerCreate` → `UcxRootHubCreate`.

| UCX object | Callbacks we implement | Notes |
|---|---|---|
| `UCXCONTROLLER` | `EvtControllerUsbDeviceAdd`, `EvtControllerReset`, `EvtControllerQueryUsbCapability`, `EvtControllerGetCurrentFrameNumber` | Frame number from `HFNUM` (microframes at HS, `>>3`), extended in software past the 14-bit wrap. Answer `GUID_USB_CAPABILITY_CLEAR_TT_BUFFER_ON_ASYNC_TRANSFER_CANCEL` with success at M4 so USBHUB3 sends CLEAR_TT_BUFFER after a cancelled FS/LS bulk/control split. Everything else `STATUS_NOT_SUPPORTED`. |
| `UCXROOTHUB` | `GetInfo` (`ControllerTypeSoftXhci`, 1 USB 2.0 port, 0 USB 3 ports), `Get20PortInfo`, `Get30PortInfo`, Get/Set/Clear port feature, Get/Set/Clear hub feature, `GetPortErrorCount` (USB 3 only, refused), `InterruptTx` | **Emulated hub**: port status is computed from `HPRT` on every request, change bits are kept in software because the ISR acknowledges `HPRT` change bits immediately. On a change: complete the parked `InterruptTx` with bitmap bit 1 and call `UcxRootHubPortChanged` (which makes UCX send `InterruptTx`). Port reset: hold `HPRT.PRTRST` for 60 ms (USB 2.0 7.1.7.5: ≥ 50 ms at a root port) with a WDF timer, then release; the core performs the chirp and sets `PRTENA`/`PRTSPD`. `ROOTHUB_INFO.ControllerType` only has `Xhci` and `SoftXhci`; Microsoft's own sample code uses `SoftXhci` for non-xHCI hardware. |
| `UCXUSBDEVICE` (M2) | `EndpointsConfigure`, `Enable`, `Disable`, `Reset`, `Address`, `Update`, `HubInfo`, `DefaultEndpointAdd`, `EndpointAdd`, `Suspend`, `Resume` | Created in `EvtControllerUsbDeviceAdd` with `UcxUsbDeviceCreate`. Context: speed, our USB address, TT hub, TT port, MTT flag, max packet size of EP0. |
| `UCXENDPOINT` (M2) | `Purge`, `Start`, `Abort`, `Reset`, `OkToCancelTransfers`, `DefaultEndpointUpdate` (EP0 only) | One WDF queue per endpoint, attached with `UcxEndpointSetWdfIoQueue`. URBs arrive as requests whose `Parameters.Others.Arg1` is the `URB`. Control endpoint queue: sequential. Bulk/interrupt: parallel with an internal per-endpoint list, so several URBs can be queued while one owns a channel. Isochronous (M6): manual queue fed by the scheduler. |

UCX is shaped after xHCI, and three xHCI "commands" become our job:

* **Address assignment.** In xHCI the controller sends SET_ADDRESS (Address
  Device command); USBHUB3 does not. `EvtUsbDeviceAddress` therefore issues
  `SET_ADDRESS` itself on the default pipe to address 0, using EP0 max packet
  8 (LS) / 64 (FS/HS); SET_ADDRESS has no data stage, so the real EP0 size is
  not needed yet. USB addresses 1..127 come from a bitmap in the controller
  context. Expected sequence (*verify by tracing at M2*): `Enable` → port
  reset by USBHUB3 → `Address` → GET_DESCRIPTOR(8) → `DefaultEndpointUpdate`
  (real `bMaxPacketSize0`) → GET_DESCRIPTOR(18) → configuration →
  `EndpointsConfigure` → SET_CONFIGURATION.
* **Address 0 ownership.** Only one device may be at the default address.
  A controller-wide "address-0 owner" (the `UCXUSBDEVICE` between `Enable`
  and the end of `Address`) serializes this; a second `Address` waits.
  USBHUB3 already serializes port resets per hub, but not across hubs *(verify)*.
* **Endpoint configuration.** `EndpointsConfigure` (xHCI Configure Endpoint)
  only updates our endpoint table: endpoints are bound to host channels per
  transfer, not permanently, because there are only 8-16 channels.

**Endpoint reset / abort / purge.** `Abort`: stop the endpoint queue, halt the
channel if one is assigned (`HCCHAR.CHDIS`, wait for `CHHLTD`), complete the
in-flight URB with `STATUS_CANCELLED`, call `UcxEndpointAbortComplete`.
`Purge`: complete everything still queued, `UcxEndpointPurgeComplete`.
`Reset`: set the data toggle back to DATA0 (after CLEAR_FEATURE(HALT)).
`OkToCancelTransfers`: UCX's signal after `UcxEndpointNeedToCancelTransfers`
that in-hardware URBs may be cancelled now.

### 2.4 USB 2.0 hubs and transaction translators in UCX

* `EvtControllerUsbDeviceAdd` gets `UCXUSBDEVICE_INFO` (from `ucxusbdevice.h`
  1.6): `DeviceSpeed`, **`TtHub`** (the `UCXUSBDEVICE` of the high-speed hub
  whose TT serves this device; `NULL` for HS devices and for FS/LS devices on
  a FS root port) and **`PortPath`** (`PortPath[]`, `PortPathDepth`,
  `TTHubDepth`).
* For `HCSPLT` we need the TT hub's **USB address** and the **port number on
  that hub**: the address is in our own context of `TtHub` (we assigned it in
  `EvtUsbDeviceAddress`); the port is `PortPath.PortPath[TTHubDepth]`
  *(verify the indexing at M4 by logging a device on a known port)*.
* `EvtUsbDeviceHubInfo` gives `NumberOfPorts`, **`NumberOfTTs`** (> 1 means a
  multi-TT hub; FE2.1 is MTT) and **`TTThinkTime`**. The software scheduler
  keeps one budget per TT (per port on an MTT hub, per hub otherwise).
* USBHUB3 itself talks to every hub's interrupt endpoint through us; for a
  HS hub that is a plain HS interrupt transfer, no split.

## 3. Controller side

### 3.1 Facts from the hardware description

| | BCM2712 (CM5, Pi 5) | BCM2711 (CM4, Pi 4) |
|---|---|---|
| Registers | `0x10_0048_0000`, 64 KB (ACPI `RPI101A` and Linux `bcm2712.dtsi` `usb@480000`) | `0xFE98_0000` (bus `0x7E98_0000`), 64 KB |
| Interrupt | GIC SPI 73 = GSI 105 (`Interrupt {105}` in `Bcm2712Peripherals.asi`) | GSI 105 (`BCM2836_USB_INTERRUPT 0x69` for Pi 4 in `AcpiTables.h`) |
| Power domain | firmware power domain "USB" (`RPI_POWER_DOMAIN_USB`, mailbox device id 3); Linux `bcm2712-rpi.dtsi`: `&usb { power-domains = <&power RPI_POWER_DOMAIN_USB>; }` | same id 3 (`RPI_MBOX_POWER_STATE_USB_HCD`) |
| ACPI DMA | `USB0` sits directly under `\_SB`, `_CCA 0`, no `_DMA` | `USB0` is inside `GDV0`, whose `_DMA` maps bus `0xC0000000-0xFFFFFFFF` to CPU `0x0-0x3FFFFFFF` (first 1 GB only), `_CCA 0` |
| Core ID | not measured (BCM2835 reads `0x4F54280A`) *(verify: `DiagSnpsId`)* | same |
| Host channels | from `GHWCFG2.NUMHSTCHNL`; 8 on BCM2835 *(verify)* | same |

### 3.2 Data path: slave (PIO) mode first, buffer DMA later

| Mode | For | Against |
|---|---|---|
| **Slave / PIO** (CPU moves data through the channel FIFOs) | No DMA addressing limits at all (no 1 GB / 32-bit problem, no bounce buffers, no cache maintenance on the `_CCA 0` bus). **FreeBSD `dwc_otg.c` is a complete, BSD-2-Clause slave-mode host driver including split transactions** and its software TT scheduler; that is the most valuable code to port. | CPU copies every byte through 32-bit MMIO reads/writes; needs SOF / RX-FIFO-level interrupts. Throughput ceiling unmeasured; a rough guess for BCM2712's legacy bus is 10-25 MB/s per direction *(verify at M3)*. |
| **Buffer DMA** (`GAHBCFG.DMAEN`, per-channel `HCDMA`) | Linux's default on BCM; fewer interrupts and no CPU copy for HS bulk. | `HCDMA` is 32-bit (Linux `platform.c` sets a 32-bit coherent mask); buffers must be 4-byte aligned (Raspberry Pi kernel issue #7475 was a bounce-buffer alignment regression); BCM2711 only reaches the first 1 GB. DMA mode is global, so mixing with slave mode is impossible. The FreeBSD state machine would need its FIFO paths replaced. |
| Descriptor (scatter/gather) DMA | Hardware periodic schedule. | Linux uses it only for HS and falls back for FS/LS splits; availability on BCM is unknown (`GHWCFG4` bit 30, logged as `DiagHwCfg4`). Not planned. |

**Decision:** M2-M6 in **slave mode**, porting FreeBSD's channel state machine
and scheduler. **Buffer DMA is an optional M7** for HS bulk throughput, using a
pool of physically contiguous, non-cached bounce buffers allocated below
`0x40000000` (works on both SoCs: on BCM2711 the bus address is
`phys | 0xC0000000` per the `GDV0` `_DMA`; on BCM2712 bus = phys is assumed
*(verify)*). We do not rely on Windows honouring `_DMA` for a WDF DMA
enabler *(not verified either way)*; the bounce pool makes that question moot.

### 3.3 Core bring-up (skeleton implements 1-6)

1. Read `GSNPSID` (`0x4F54xxxx` expected) and `GHWCFG1..4`; refuse anything
   else (a powered-off block reads 0 or all ones, or may not answer at all,
   see 3.8).
2. `GAHBCFG = 0`, `GINTMSK = 0`.
3. Soft reset: wait `GRSTCTL.AHBIDLE`, set `CSFTRST`, wait for it to clear,
   wait `AHBIDLE` again, 10 ms.
4. `GUSBCFG`: set `FORCEHOSTMODE`, clear `FORCEDEVMODE`/`HNPCAP`/`SRPCAP`,
   keep the PHY selection the boot firmware made; wait 25 ms, then poll
   `GINTSTS.CURMOD == 1` (≤ 200 ms).
5. `PCGCCTL = 0` (ungate clocks); `HCFG.FSLSPCLKSEL = 0` (30/60 MHz UTMI+ clock).
6. Clear `GINTSTS`, acknowledge `HPRT` change bits, unmask `PRTINT` and
   `DISCONNINT`, `GAHBCFG.GLBLINTRMSK`.
7. *(M2)* FIFO sizing: total `GHWCFG3.DFIFODEPTH` words; Linux uses an RX FIFO
   of 774 words on BCM (`dwc2_set_bcm_params`), FreeBSD splits the rest
   between the non-periodic and periodic TX FIFOs. Flush TX/RX FIFOs.
8. *(M2)* `HFIR` per port speed after reset (frame interval in PHY clocks).

`HPRT` is the classic trap: `PRTENA` is write-1-to-clear (writing it back
disables the port), as are the three change bits. Every RMW goes through
`Dwc2ModifyHprt`, which masks all W1C bits and is serialized with the ISR.

### 3.4 Host channels

Channels (`GHWCFG2.NUMHSTCHNL + 1`, expected 8) are a scarce, per-transfer
resource, not bound to endpoints. FreeBSD allocates a channel when a transfer
descriptor starts and frees it on completion or NAK; we keep that model:

* control/bulk: take a channel, run until ACK/STALL/error, or until NAK; on NAK
  release the channel and retry later (see 3.6);
* interrupt and split transactions: scheduled per (micro)frame by the
  software scheduler;
* reserve one channel for control transfers so enumeration never starves.

### 3.5 Periodic scheduling and split transactions

FreeBSD does not use the core's periodic queue for split interrupt transfers;
it runs its own scheduler from the SOF interrupt (`dwc_otg_update_host_transfer_schedule_locked`),
tracks per-TT slots (`tt_start_slot`, `tt_complete_slot`, `DWC_OTG_TT_SLOT_MAX = 8`)
and sends SSPLIT/CSPLIT itself. The Raspberry Pi kernel's fix for interrupt
splits behind hubs (PR #6936 "masquerade split-interrupt transfers", July
2025, and #7290) copied the same idea from FreeBSD (see
`TypixDeck/docs/cm5_usb_dwc2_regression_2026-08.md`). This is the part we port.

Rules the scheduler must keep (from the TypixDeck root-cause work,
`docs/dwc2_iso_out_split_uframe7_rootcause_2026-08.md`, and EHCI's 2013 fix
"No SSPLIT allowed in uframe 7"):

* never issue a start-split in H-microframe 7;
* a FS isochronous OUT payload > 188 bytes needs several SSPLITs that must all
  be in the same H-frame: only start such a sequence in microframes 0-5
  (EHCI never schedules FS isochronous starts at microframe ≥ 6);
* CSPLIT window: microframes Y+2..Y+4 after an SSPLIT in Y (interrupt IN
  up to 3 CSPLITs); NYET means "try the next microframe", a NYET on the last
  allowed CSPLIT is an error for interrupt (retry in the next period) and a
  lost packet for isochronous;
* the dwc2 core has the `HCCHAR.ODDFRM` bit: the channel must be armed for
  the right (micro)frame parity; arming late silently moves the packet to the
  next frame.

Interrupt load: while any periodic or split transfer is active the SOF
interrupt runs at **8000/s**. On Windows there is no FIQ (Linux's
`dwc_otg_fiq_fsm.c` exists precisely because normal IRQ latency broke
splits). Plan: do the per-microframe channel work **in the ISR** (DIRQL),
like FreeBSD's filter handler, and complete URBs in the DPC. Measure ISR time
and missed CSPLIT windows (counters in the diag mirror) before tuning.

### 3.6 NAK handling without interrupt storms

A bulk IN to a device with nothing to send NAKs every few microseconds; with
NAK interrupts enabled that is an interrupt storm. FreeBSD masks NAK and
re-tries NAKed non-periodic transfers from the scheduler at most once per
(micro)frame, releasing the channel in between. Same approach here; plus a
per-endpoint back-off for interrupt-like bulk endpoints (CDC notification).

### 3.7 Root port

* Connect/disconnect: `HPRT.PRTCONNDET` → `PRTINT`, `GINTSTS.DISCONNINT`.
* Reset: `PRTRST` for 60 ms; after release the core does the HS handshake;
  speed from `HPRT.PRTSPD` (0 HS, 1 FS, 2 LS).
* Enable change: `PRTENCHNG` (the port also disables itself on babble /
  over-current).
* Over-current: `PRTOVRCURRACT`/`PRTOVRCURRCHNG`; on the TypixDeck carrier
  VBUS of the on-board hub is not switched by `PRTPWR` *(verify on the
  schematic before relying on port power)*.
* Suspend/resume: M5 (`PRTSUSP`, `PRTRES` for 20 ms).

### 3.8 Platform glue

**ACPI IDs bound by the INF**

| ID | Where it comes from | Status |
|---|---|---|
| `ACPI\RPI101A` | `Bcm2712Peripherals.asi` in damian5466/rpi5-uefi: `Device (USB0) { Name (_HID, "RPI101A") ... }` | primary target, **untested** |
| `ACPI\BCM2848` | `Platform/RaspberryPi/AcpiTables/GpuDevs.asl`: `_HID "BCM2848"`; on Pi 4 the `_CID` is **also `BCM2848`**, not `DWC_OTG` | **untested** |
| `ACPI\DWC_OTG` | same file, `_CID "DWC_OTG"` only when `RPI_MODEL == 3`; this is the ID the MCCI driver binds | **untested** |

Note: the brief for this work said the Pi 4 ACPI uses `_CID "DWC_OTG"`; the
source says otherwise (Pi 3 only).

**Power domain.** Nothing in the Windows boot path powers the "USB" domain
on BCM2712: `RPi5.dsc` does not include `DwUsbHostDxe` (the only edk2 code
that calls `SetPowerState (RPI_MBOX_POWER_STATE_USB_HCD, TRUE, TRUE)`, in
`Drivers/DwUsbHostDxe/DriverBinding.c`). The damian5466 `Pi5Mailbox.sys`
exposes only a fixed set of queries and ARM/V3D clock control, **no
power-domain operation and no raw tag pass-through**
(`common/pi5-mailbox.h`), and it owns the mailbox until reboot.

Options:

1. **UEFI patch (chosen for M1).** In `RPi5/Drivers/RpiPlatformDxe/ConfigTable.c`,
   function `OnReadyToBoot`, before `InstallAcpiTables ()`:

   ```c
   RASPBERRY_PI_FIRMWARE_PROTOCOL  *Fw;

   if (!EFI_ERROR (gBS->LocateProtocol (&gRaspberryPiFirmwareProtocolGuid, NULL, (VOID **)&Fw))) {
     Status = Fw->SetPowerState (RPI_MBOX_POWER_STATE_USB_HCD, TRUE, TRUE); // id 3, on + wait
     DEBUG ((EFI_ERROR (Status) ? DEBUG_ERROR : DEBUG_INFO, "USB HCD power on: %r\n", Status));
   }
   ```

   `RpiPlatformDxe.inf` already lists `gRaspberryPiFirmwareProtocolGuid` and
   `RpiFirmwareDxe` is in `RPi5.dsc`; `RPI_MBOX_POWER_STATE_USB_HCD` (3) is in
   `Include/IndustryStandard/RpiMbox.h` (needs `#include` of that header if
   `ConfigTable.c` does not have it yet). The call happens before the
   mailbox is handed to Windows. Optionally gate it on a setup variable. This
   would live in the repository's `uefi/` directory as a patch
   (BSD-2-Clause-Patent). **Done as
   [`uefi/edk2-platforms-bcm2712-usb-hcd-power.patch`](../../../uefi/edk2-platforms-bcm2712-usb-hcd-power.patch):
   built, not flashed.** Id check (2026-12-01): Linux `rpi-6.12.y`
   `raspberrypi-power.c` registers USB with the *legacy* interface on every
   SoC (`SET_POWER_STATE` 0x00028001, `RPI_OLD_POWER_DOMAIN_USB` = 3), not the
   new `SET_DOMAIN_STATE` id (dt index 6 + 1 = 7); the patch uses 3, reads it
   back with `GET_POWER_STATE`, and tries 7 only if 3 is not reported on. The
   `usb@480000` node (`bcm2712-ds.dtsi`) needs nothing else: `clocks` is a
   480 MHz `fixed-clock`, `phys` a `usb-nop-xceiv`, no `resets`. Result in the
   volatile UEFI variable `UsbHcdPowerStatus`.
2. Later, for D3/runtime power management: add a narrow "USB domain on/off"
   operation to `Pi5Mailbox.sys` (BSD-2-Clause-Patent, a separate project).

No ASL change is needed for M1 on CM5: `USB0` already has `_HID`, `_STA 0x0F`,
MMIO and interrupt. Do **not** add `_CID "DWC_OTG"`: the MCCI driver would
start competing for the device. Later additions: `_PS0`/`_PS3` or a power
resource if the domain is moved into ACPI, `_S0W` for D3 (M5).

BCM2711: the Pi 4 DSDT includes `DwUsbHostDxe` (`RPi4.dsc`), which powers the
domain when it binds to the controller; whether the domain stays on after
`ExitBootServices` is not known *(verify on CM4)*.

### 3.9 Hard dependency risk: a powered-off block may hang the bus

Reading a register of a powered-down BCM27xx block may return garbage or may
stall the interconnect (SError / hard hang) *(unknown)*. Mitigations in the
skeleton:

* `DisableHardwareAccess` (service `Parameters`) starts the device without
  touching MMIO;
* boot-loop guard: `HwAttempt = 1` is written and flushed to disk before the
  first MMIO access and cleared after `D0Entry`; a leftover 1 at the next start
  means the previous attempt killed the machine, and MMIO is skipped until an
  operator deletes the value.

## 4. Alternatives outside this driver (worth knowing)

* **CM4: `otg_mode=1` + inbox `USBXHCI`.** BCM2711 has an xHCI that the VC
  firmware can mux onto the same USB 2.0 pins (`otg_mode=1`; TypixDeck used it
  under Linux to fix FS audio behind the hub, `docs/claude/usb.md` #17). In
  `bcm2711-rpi-ds.dtsi` it is `xhci@7e9c0000` (`generic-xhci`, SPI 176,
  `power-domains = <&power RPI_POWER_DOMAIN_USB>`) on the `scb` bus whose
  `dma-ranges` cover 16 GB, so no DMA restriction. An ACPI node with
  `_HID "PNP0D10"`, MMIO `0xFE9C0000`/`0x100000`, GSI 208, `_CCA 0`, plus the
  power domain switched on, might give CM4 full USB 2.0 with the inbox xHCI
  driver and **no new driver**. Untested; whether the mux applies under UEFI
  is unknown.
* **CM5: board change.** TypixDeck's notes already recommend routing the hub
  upstream to an RP1 USB 2.0 (xHCI) port on the next board revision. Whether
  Windows can drive RP1's xHCI on CM5 is a separate open question.

## 5. Milestones

Sizes are new lines of C, excluding comments; durations assume one engineer
with the hardware at hand and include debugging.

| | Content | Pass criteria (objective) | Evidence to capture | Size / time |
|---|---|---|---|---|
| **M1** | Load, core ID, host mode, root port connect detect (this skeleton + UEFI power patch + FIFO init) | Driver loads (`pnputil /enum-devices /deviceid ACPI\RPI101A` shows `dwc2hcd`, Started); `DiagSnpsId` = `0x4F54xxxx`; `DiagStage` ≥ 9; with the FE2.1 hub attached `DiagHprt` bit 0 = 1; after USBHUB3 resets the port, `PRTENA` = 1 and `PRTSPD` = 0 (HS); `DiagUsbDeviceAddCalls` ≥ 1 and Device Manager shows the hub as "Device Failed Enumeration" (expected at M1) | `reg query ...\dwc2hcd\Parameters` dump; `pnputil /enum-devices /connected /class USB`; UCX + USBHUB3 ETW (`Microsoft-Windows-USB-UCX`, `Microsoft-Windows-USB-USBHUB3`) via `logman ... -ets` | ~1.5 k (the skeleton is 1.7 k lines incl. comments and headers, roughly 1 k of code); 2-5 days |
| **M2** | `UCXUSBDEVICE`/`UCXENDPOINT`, channel allocator, slave-mode control transfers (SETUP/DATA/STATUS, toggles, STALL), address assignment, FIFO sizing | FE2.1 enumerates as a USB 2.0 hub (VID/PID visible), its ports appear under it | `usbview` (WDK Debuggers) or `Get-PnpDevice -Class USB` output with VID/PID, UCX ETW of the enumeration, diag counters (control transfers, STALLs, errors) | +2.5-3.5 k; 2-3 weeks |
| **M3** | HS bulk + HS interrupt, NAK handling, hub status-change pipe | Devices behind the hub at HS enumerate; HS USB stick: `Get-Disk`, 100 MB copy + hash match; throughput number | copy log with `Get-FileHash`, MB/s, ISR/DPC rate and CPU % | +1.5-2 k; 1-2 weeks |
| **M4** | Split transactions (FS/LS behind HS hub): SSPLIT/CSPLIT, TT scheduler, CLEAR_TT_BUFFER capability | Internal FS keyboard types (`Get-PnpDevice -Class Keyboard` Started, keystrokes reach a logger), LS mouse moves, ESP32-S3 composite (FS) enumerates with CDC working; 30 min with no lost keys/stuck keys | diag counters: SSPLIT/CSPLIT counts, NYET, missed windows, TT errors; HID input log | +1.5-2.5 k; **2-4 weeks (hardest part)** |
| **M5** | Robustness: hot-plug storms, abort/cancel, surprise removal, controller reset, port suspend/resume, D3/S3 if the platform supports it | 200× plug/unplug script without leak or hang; Driver Verifier (standard + IRQL + DMA) clean for 1 h of mixed traffic; `!wdfkd` clean on unload | Verifier logs, `pnputil /restart-device` loops, pool tag `DWC2` usage | +1-2 k; 2-3 weeks |
| **M6** | Isochronous (HS and FS-split), USB audio | ESP32-S3 UAC plays 48 kHz without dropouts for 10 min through the hub (the case Linux's dwc2 failed); recording round trip | device-side packet counters (the UAC firmware already has them), missed-microframe counters | +1.5-2.5 k; 2-4 weeks |
| M7 (optional) | Buffer-DMA data path with < 1 GB bounce pool | HS bulk ≥ 2× the slave-mode throughput, M3-M6 still pass | MB/s, CPU % | +1-1.5 k; 2 weeks |

Total: roughly 10-14 k lines and **3-4 months** to M6. FreeBSD's
`dwc_otg.c` alone is ~4,950 lines (host and device mode).

Tracing: the skeleton has `DbgPrintEx` and the registry mirror only. M2 adds a
TraceLogging provider (no WPP preprocessing in `build.ps1`) so traces can be
recorded with `logman`/`wpr` over SSH.

## 6. Risks and unknowns, stated plainly

1. **Split timing without FIQ.** Linux needed a FIQ state machine on the same
   core; Windows has no FIQ. Whether ISR-level scheduling on Windows ARM64
   keeps CSPLIT windows under load (graphics/Wi-Fi DPCs, interrupt affinity)
   is unknown until M4. If it does not, FS/LS behind the hub will be flaky,
   which is the main goal.
2. **UCX for non-xHCI hardware is thinly documented.** There is no public
   sample of a real non-xHCI UCX client. Callback order, address-0 handling,
   what `ControllerTypeSoftXhci` changes in USBHUB3, and port-path indexing
   all have to be learned by tracing.
3. **Power domain and hang risk** (3.8, 3.9). Needs a UEFI rebuild on CM5.
   On BCM2711 the state is unknown.
4. **Slave-mode throughput** is unknown and may be too low for storage use;
   M7 (buffer DMA) is a substantial rework of the data path.
5. **SOF interrupt cost**: 8000 interrupts/s whenever periodic traffic
   exists (keyboards are always periodic). CPU cost on Cortex-A76 unmeasured.
6. **Core version / errata** of the BCM2711/BCM2712 instance are unknown
   until `DiagSnpsId`/`DiagHwCfg*` are read.
7. **Debugging access.** On the TypixDeck carrier every USB device (keyboard
   included) sits behind this controller, and there is no kernel debugger
   transport; bring-up depends on SSH over Wi-Fi (the CYW43455 driver) or
   Ethernet on an IO board, the registry mirror, and crash dumps.
8. **Licence hygiene.** Only FreeBSD (BSD-2-Clause) and EDK2 (BSD-2-Clause-
   Patent) code may be ported freely; see `../NOTICE.md`.

## 7. Sources read for this document

Local:
* `rpi5-uefi/edk2-platforms/Platform/RaspberryPi/RPi5/AcpiTables/Bcm2712Peripherals.asi`, `RPi5/AcpiTables/Dsdt.asl` (SOCB `_DMA`), `AcpiTables/GpuDevs.asl`, `AcpiTables/Dsdt.asl` (GDV0 `_DMA`), `AcpiTables/AcpiTables.h`, `RPi5/RPi5.dsc`, `RPi4/RPi4.dsc`, `Drivers/DwUsbHostDxe/DriverBinding.c`, `Drivers/RpiFirmwareDxe/RpiFirmwareDxe.c`, `Include/IndustryStandard/RpiMbox.h`, `Include/Protocol/RpiFirmware.h`, `RPi5/Drivers/RpiPlatformDxe/ConfigTable.c` and `.inf` (rpi5-uefi commit `21c5034`).
* damian5466 Windows drivers: `pi5-mailbox/README.md`, `mailbox.h`, `driver.c`, `common/pi5-mailbox.h`, `pi5-pm/pi5pm.inf`, `build.ps1`.
* WDK 10.0.26100 UCX headers 1.4/1.5/1.6 (`ucxclass.h`, `ucxcontroller.h`, `ucxroothub.h`, `ucxusbdevice.h`, `ucxendpoint.h`, `ucxglobals.h`, `ucxfuncenum.h`).
* TypixDeck: `docs/claude/usb.md`, `docs/dwc2_iso_out_split_uframe7_rootcause_2026-08.md`, `docs/cm5_usb_dwc2_regression_2026-08.md`.

Online (fetched 2026-11-30/12-01):
* FreeBSD `sys/dev/usb/controller/dwc_otg.c`, `dwc_otg.h`, `dwc_otgreg.h`, `dwc_otg_acpi.c` (freebsd-src main).
* NetBSD `sys/external/bsd/dwc2/dwc2.c`, `dist/dwc2_hcd.c`; OpenBSD `sys/dev/usb/dwc2/dwc2_hcd.c`.
* Linux `drivers/usb/dwc2/hcd.c`, `hcd_queue.c`, `core.c`, `hw.h`, `params.c`, `platform.c` (torvalds master).
* edk2-platforms `Platform/RaspberryPi/Drivers/DwUsbHostDxe/DwUsbHostDxe.c`; Chadderz121/csud `designware20.c` and `LICENSE`.
* Device trees: raspberrypi/linux rpi-6.12.y `bcm2712.dtsi`, `bcm2712-rpi.dtsi`, `bcm2711.dtsi`, `bcm2711-rpi-ds.dtsi`; mainline `bcm2712.dtsi`.
* Microsoft Learn: "Developing Windows drivers for USB host controllers", `EVT_UCX_ROOTHUB_GET_INFO`, `EVT_UCX_ROOTHUB_INTERRUPT_TX`, `EVT_UCX_ROOTHUB_CONTROL_URB`, `UcxRootHubPortChanged`.
