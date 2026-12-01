# Isochronous transfers (M6a): integration note

Status: merged into the mainline driver in 0.7 and **tested on hardware
(CM5, 0.7.2): ESP32-S3 UAC2 speaker stream + feedback, 0 packet errors**
(see docs/BRINGUP_RESULTS.md). Change after the hardware test: isochronous
IN is armed for the NEXT frame like OUT (arming for the current frame, as
FreeBSD does, overran every IN packet on BCM2712).

Original status: builds clean (ARM64, `/W4 /WX`, `-Analyze` 0 warnings), never run
on hardware. Written 2026-12-01 in a separate copy of the tree (base =
`drivers/usb-dwc2` plus the uncommitted bring-up work of that moment)
because the bring-up work was editing `src/` at the same time, then merged
as a short patch series.

## Scope

* **Full-speed isochronous endpoints of a full-speed device reached without
  split transactions**, i.e. the root port runs at full speed. On the
  TypixDeck carrier that is the default `ForceFullSpeed = 1`: the FE2.1 hub is
  a FS hub, the ESP32-S3 (UAC2 speaker + mic + feedback, CDC) is a FS device.
* Refused with `USBD_STATUS_NOT_SUPPORTED` (counted in `DiagCntIsochRejected`):
  high-speed isochronous devices, FS devices behind a HS hub's TT (`UseSplit`).
  That is M6b; see "Not done".

## What usbaudio2.sys needs, and how it is met

| Need | Here |
|---|---|
| `URB_FUNCTION_ISOCH_TRANSFER` with per-packet `Offset`, `Length` (IN), `Status`, `ErrorCount`, `StartFrame` | `Dwc2IsoSubmit` validates offsets (ascending, inside the buffer, OUT packet ≤ wMaxPacketSize, 1..255 packets at FS), pre-sets every packet to `USBD_STATUS_ISO_NOT_ACCESSED_BY_HW`, fills the final status per packet. URB status `USBD_STATUS_ISOCH_REQUEST_FAILED` only if every packet failed (`STATUS_UNSUCCESSFUL`), else success; IN `TransferBufferLength` = sum of received bytes. |
| Several URBs in flight per pipe (the class driver keeps ~2+ URBs ahead) | Isochronous endpoints get a **parallel** WDF queue; up to 16 URBs per endpoint are queued in `DWC2_ISO_EP.Urbs` and complete in submission order. Non-isochronous endpoints keep the sequential queue. |
| `USBD_START_ISO_TRANSFER_ASAP` | Continues at `NextFrame` (the frame after the previous URB's last packet). If the pipe ran dry and `NextFrame` has passed, restarts at now + 2 frames (OUT) / now + 1 (IN), counted in `DiagCntIsoResync`. Output `StartFrame` is set. |
| Explicit `StartFrame` | Same frame numbering as `EvtControllerGetCurrentFrameNumber` (`FrameExt`, 1 ms frames at FS). More than 1024 frames away from now: `USBD_STATUS_BAD_START_FRAME`. Packets whose frame already passed: `USBD_STATUS_ISO_NOT_ACCESSED_LATE` (`DiagCntIsoPktLate`). |
| Cancel / abort / purge | Requests are cancelable; same two-lock ownership protocol as `xfer.c` (`CancelLock` then the interrupt lock, `Request` as token). UCX abort/purge (`WdfIoQueueStopAndPurge` / `WdfIoQueuePurge`) reaches `Dwc2IsoEvtCancel`, which takes in-flight packets off their channels. |
| Bandwidth | `EvtUsbDeviceEndpointsConfigure` first calls `Dwc2IsoEndpointsConfigure`: FS isochronous bus time per USB 2.0 5.11.3 (worst-case bit stuffing, 1 µs host delay) summed over all enabled isochronous endpoints, budget 800 µs per 1 ms frame. Over budget: `FailureFlags.InsufficientBandwidth = 1`, `STATUS_INSUFFICIENT_RESOURCES`. TypixDeck UAC2: OUT 196 B ≈ 163 µs, IN 196 B ≈ 161 µs, feedback 4 B ≈ 12 µs → ≈ 336 µs. |
| Feedback endpoint (UAC2 async OUT) | Nothing special: it is an isochronous IN endpoint (0x81, 4 bytes, every frame) that the class driver reads with its own URBs. |
| Path delay | `EvtEndpointGetIsochTransferPathDelays`: send 2 ms, completion 2 ms. Optional callback; whether usbaudio2 asks is unknown. |

## Host channel programming (FreeBSD rules, `[port]` in `iso.c`)

* Scheduling runs in `Dwc2IsoRun`, called from `Dwc2HcdPoll` (ISR, interrupt
  lock held) **before** the non-periodic active list. Once per new frame
  (the SOF interrupt is kept on while any isochronous URB is queued) it
  retires late packets and arms:
  * **IN for the current frame** N (`ODDFRM` = N & 1): FreeBSD
    `dwc_otg_host_data_rx`, non-split "multi buffer";
  * **OUT for the next frame** N+1 (`ODDFRM` = (N+1) & 1), data written into
    the periodic TX FIFO right after enabling the channel: FreeBSD
    `dwc_otg_host_data_tx` "send after next SOF event".
* `HCCHAR`: device address, EP number, wMaxPacketSize, type 1 (isochronous),
  `MC = 1`, direction; `HCTSIZ`: one packet, `DATA0` (FS), `XFERSIZE` =
  packet length (OUT) or wMaxPacketSize (IN); `HCSPLT = 0`.
* FIFO check: `HPTXSTS` free words ≥ packet and a free periodic request queue
  entry (FreeBSD waits for `GINTSTS.PTXFEMP`, i.e. completely empty).
* `HCINTMSK` gets `XFERCOMPL` while the channel carries an isochronous packet
  (restored on release), because a periodic slave-mode channel may report its
  end only that way.
* Done: OUT on `XFERCOMPL|ACK`; IN on `XFERCOMPL`, or `ACK` after the RX
  status was consumed. IN data is read from the RX FIFO in
  `Dwc2IsoCheckFlight` (same `LastRxStatus` hand-off as hcd.c); more than
  the packet buffer → `USBD_STATUS_DATA_OVERRUN`, data dumped.
* Errors (`XACTERR BBLERR FRMOVRUN DATATGLERR STALL AHBERR NAK`): packet lost,
  `USBD_STATUS_ISO_TD_ERROR`, **no retry**.
* Nothing reported two frames after its frame: channel disabled,
  `USBD_STATUS_ISO_NOT_ACCESSED_BY_HW`, `DiagCntIsoPktMissed`.
* At most 2 packets per endpoint on channels; no channel / FIFO space:
  packet not sent (`DiagCntIsoNoChannel` / `DiagCntIsoFifoFull`).
* Underrun (OUT pipe ran dry after it had carried data): nothing is sent in
  those frames; the device's own FIFO handles it (TinyUSB). Counted once per
  dry spell in `DiagCntIsoUnderrun` (stopping a stream also counts once).

Timing guarantee needed: the ISR must run within the 1 ms frame after SOF.
FS gives ~1 ms of slack (vs 125 µs at HS); a late SOF interrupt means one
lost packet (`DiagCntIsoPktLate`, `DiagCntIsoFrameSkip`), not a stuck pipe.

## Every touch point outside `src/iso.c`

| File | Change | Patch |
|---|---|---|
| `src/hcd.c` | `Dwc2WriteFifo`, `Dwc2ReadFifo`, `Dwc2CommonRxAck`, `Dwc2ChannelAlloc`, `Dwc2ChannelFree`, `Dwc2StartChannel` lose `static` (comment above `Dwc2WriteFifo`). No behaviour change. | 0001 |
| `src/dwc2hcd.h` | prototypes of those six helpers | 0001 |
| `src/dwc2hcd.h` | forward typedef `DWC2_ISO_EP`; `DWC2_ENDPOINT.Iso`, `.IsoBwNs`; `DWC2_COUNTERS.Iso*` (19 counters, appended); `DWC2_DEVICE.IsoEp[8]`, `.IsoLastFrame`, `.IsoFrameValid`, `.IsoBwNs` (before `ProbeOnly`); trace code `TrIso` (appended after `TrError`); iso types, constants and prototypes (block before `/* xfer.c */`) | 0002 |
| `src/iso.c` | new | 0002 |
| `src/diag.c` | 19 `DiagCntIso*` entries appended to `Dwc2Counters[]`; `DiagIsoBwNs`, `DiagIsoLastFrame` after `DiagLastXferUsbd` | 0002 |
| `build.ps1` | `iso.c` in `$sources` (after `hcd.c`) | 0002 |
| `src/hcd.c` | `Dwc2HcdPoll`: `Dwc2IsoRun(Dev)` right before `Dwc2RunActive(Dev)`; comment in `Dwc2HcdTimerTick` | 0003 |
| `src/xfer.c` | `URB_FUNCTION_ISOCH_TRANSFER` → `Dwc2IsoSubmit` (was: refuse); `Dwc2XferCompleteDone` calls `Dwc2IsoCompleteDone` first; `Dwc2XferFailAll` calls `Dwc2IsoFailAll` last | 0003 |
| `src/usbdevice.c` | `Dwc2EndpointCreateCommon` takes a `WDF_IO_QUEUE_DISPATCH_TYPE` (default endpoint: sequential); `EndpointAdd`: allocate `DWC2_ISO_EP` for isochronous endpoints, set `EvtEndpointGetIsochTransferPathDelays`, parallel queue, `Dwc2IsoAttach` after the fields are set; `EndpointCleanup`: `Dwc2IsoDetach` first; `EndpointsConfigure`: `Dwc2IsoEndpointsConfigure` before marking endpoints enabled | 0003 |
| `README.md`, `README.zh-TW.md`, `NOTICE.md`, this file | status rows, licence row for `iso.c` | 0004 |

Merge: the patches were made against the "base" snapshot. If the bring-up
agent changed the same hunks, conflicts are expected only in `dwc2hcd.h`
(struct tails), `diag.c` (counter table), `xfer.c` (the ISOCH case) and
`usbdevice.c` (`Dwc2EndpointCreateCommon` signature); all are additive.
Re-check after merging: `DWC2_DRIVER_VERSION` (not bumped here), and that
`Dwc2HcdPoll` still has one place where the transfers run.

## Locking and IRQL

* `Dwc2IsoRun`, scheduling, channel and FIFO work: interrupt lock (ISR).
* `Dwc2IsoSubmit`: queue callback (≤ DISPATCH); takes the interrupt lock to
  fill/queue a slot; `WdfRequestMarkCancelableEx` outside it.
* `Dwc2IsoCompleteDone` (DPC, timer, submit path): `CancelLock`, then the
  interrupt lock only to claim a DONE slot; `WdfRequestUnmarkCancelable`
  with `CancelLock` held but **not** the interrupt lock (DISPATCH_LEVEL).
* `Dwc2IsoEvtCancel`: `CancelLock`, then the interrupt lock.
* `Dwc2IsoAttach/Detach/EndpointsConfigure`: PASSIVE, interrupt lock inside.

## Test checklist (when the board is free)

Prerequisite: M1-M3 pass (driver loads, FE2.1 + ESP32-S3 enumerate at FS,
CDC works). Then:

1. Device Manager: "TypixDeck UAC+CDC" audio function under
   `usbaudio2.sys`, no problem code: `Get-PnpDevice -Class MEDIA,AudioEndpoint`.
2. `DiagIsoBwNs` ≈ 336000 while both streams are open (175000 with speaker
   only), 0 after close; `DiagCntIsoBwReject = 0`.
3. Play a tone (see the TypixDeck plan doc for a headless way). Every 2 s:
   `DiagCntIsoPktOk` and `DiagCntIsoBytesOut` grow by ≈ 2000 packets /
   ≈ 384000 bytes per 2 s (48 kHz × 2 ch × 2 B); `DiagCntIsoBytesIn` grows
   by ≈ 6 kB per 2 s from the feedback endpoint (3 B × 1000/s) even without
   recording. `IsoPktErr`, `IsoPktMissed`, `IsoPktLate`, `IsoFrameSkip`
   ideally 0, `FrmOvrun` 0.
4. Device side: the ESP32 firmware's CDC statistics (1 Hz) show the
   `uac_output_cb` byte rate ≈ 192000 B/s.
5. Stop / restart playback 50×: `IsoUrbCancelled` grows, no leak
   (`IsoNoSlot = 0`), no bugcheck; Driver Verifier on `dwc2hcd.sys`.

## Not done (M6b and later)

* High-speed isochronous (8 transactions per frame, `MC` > 1, microframe
  scheduling at 8 kHz SOF) and FS isochronous behind a TT (SSPLIT-ISO OUT
  with `HCSPLT_XACTPOS`, no start-split in microframe 7 — the Linux bug that
  broke TypixDeck audio; CSPLIT windows for IN). FreeBSD has both
  (`dwc_otg_compute_isoc_rx_tt_slot`, `tt_xactpos`); port when
  `ForceFullSpeed = 0` is needed.
* Buffer DMA, more than one packet per channel enable, `UrbIsochronousTransfer`
  with chained MDLs (capability not claimed, so not sent).
