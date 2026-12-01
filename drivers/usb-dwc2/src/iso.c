/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * dwc2hcd: isochronous transfers (milestone M6, first part) for
 * FULL-SPEED, NON-SPLIT endpoints, i.e. a full-speed device on a root port
 * that runs at full speed. On the TypixDeck carrier that is the default
 * policy (ForceFullSpeed = 1): the FE2.1 hub runs as a full-speed hub and
 * the ESP32-S3 USB Audio 2.0 function is reached with plain FS
 * transactions. NOT TESTED ON HARDWARE.
 *
 * The host channel rules are FreeBSD's (sys/dev/usb/controller/dwc_otg.c,
 * freebsd-src main, fetched 2026-12-01), marked "[port]":
 *  - dwc_otg_host_data_tx: an isochronous OUT packet is armed "after the
 *    next SOF event": HCCHAR.ODDFRM is set when the current frame number is
 *    even, i.e. the packet goes out in the NEXT frame; no ACK is expected
 *    (state DWC_CHAN_ST_TX_WAIT_ISOC, finished on any HCINT_HCH_DONE_MASK
 *    bit); DATA0 for full speed (one packet per frame);
 *  - dwc_otg_host_data_rx: a non-split isochronous IN packet is armed for
 *    the CURRENT frame ("multi buffer": ODDFRM when the frame number is
 *    odd); errors complete the packet without retry; the byte count of the
 *    RX status is the packet length;
 *  - dwc_otg_host_rate_check: one packet per frame and endpoint;
 *  - dwc_otg_host_check_tx_fifo_empty: isochronous OUT data goes through
 *    the periodic TX FIFO (here checked with HPTXSTS space instead of
 *    GINTSTS.PTXFEMP, so a packet may be queued behind another one).
 * The rest (URB/UCX handling, start frames, per-packet status, bandwidth,
 * cancellation) is new and follows the Windows USB stack contract for
 * URB_FUNCTION_ISOCH_TRANSFER. FreeBSD does not honour start frames at
 * all (packets go out ASAP); Windows clients may pass explicit start
 * frames, so packets are bound to absolute frame numbers here.
 *
 * Copyright (c) 2015 Daisuke Aoyama. All rights reserved.
 * Copyright (c) 2012-2015 Hans Petter Selasky. All rights reserved.
 * Copyright (c) 2010-2011 Aleksandr Rybalko. All rights reserved.
 * Copyright (c) 2026 rpi-windows-arm64-drivers contributors.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

/*
 * Model
 * -----
 * Frames are counted in Dev->FrameExt (HFNUM extended to 32 bits; at full
 * speed one unit = one 1 ms frame), the same number
 * EvtControllerGetCurrentFrameNumber returns, so a client's StartFrame is
 * directly comparable.
 *
 * Every isochronous endpoint owns a DWC2_ISO_EP: up to DWC2_ISO_MAX_URBS
 * queued URBs (its WDF queue is parallel, so the class driver can keep
 * several URBs ahead, as usbaudio2.sys does) and up to
 * DWC2_ISO_MAX_INFLIGHT packets on host channels. Packet i of a URB is
 * bound to frame StartFrame + i * Interval.
 *
 * Dwc2IsoRun is called from Dwc2HcdPoll (ISR, interrupt lock held), every
 * interrupt: it first checks the channels of in-flight packets (HCINT bits,
 * RX FIFO data for IN), and once per new frame (the SOF interrupt is kept
 * on while any isochronous URB is queued) it
 *  - retires packets whose frame has passed (USBD_STATUS_ISO_NOT_ACCESSED_LATE),
 *  - arms the packets of the NEXT frame in both directions (FreeBSD arms IN
 *    for the current frame; that overran on BCM2712, see Dwc2IsoSchedule),
 *  - declares packets still on a channel two frames after their frame
 *    missed (channel disabled, USBD_STATUS_ISO_NOT_ACCESSED_BY_HW).
 * A URB whose packets all have a final status moves to DONE and is
 * completed by Dwc2IsoCompleteDone at DISPATCH_LEVEL (DPC).
 *
 * Request ownership follows xfer.c: Dev->CancelLock (taken first) and the
 * interrupt lock; DWC2_ISO_URB.Request is the token; exactly one of
 * Dwc2IsoCompleteDone and Dwc2IsoEvtCancel completes a request.
 * WdfRequestUnmarkCancelable is never called with the interrupt lock held.
 */

#include "dwc2hcd.h"

C_ASSERT(RTL_NUMBER_OF_FIELD(DWC2_DEVICE, IsoEp) == DWC2_ISO_MAX_EPS);

#define DWC2_ISO_URB_FREE       0
#define DWC2_ISO_URB_RESERVED   1   /* filled, cancel routine not armed yet */
#define DWC2_ISO_URB_QUEUED     2   /* packets being scheduled */
#define DWC2_ISO_URB_DONE       3   /* final, waiting for Dwc2IsoCompleteDone */

/* TrIso events (a0) */
enum {
    IsoTrSubmit = 1,    /* a1=serial|ep<<24, a2=start frame */
    IsoTrArm,           /* a1=ch | pkt<<8, a2=frame */
    IsoTrDone,          /* a1=ch | pkt<<8, a2=hcint */
    IsoTrMiss,          /* a1=ch | pkt<<8, a2=frame */
    IsoTrLate,          /* a1=pkt, a2=frame */
    IsoTrUrbDone,       /* a1=errors, a2=bytes */
    IsoTrCancel,        /* a1=seq */
    IsoTrResync,        /* a1=old next frame, a2=new start */
    IsoTrBw             /* a1=new total ns, a2=1 rejected */
};

static EVT_WDF_REQUEST_CANCEL Dwc2IsoEvtCancel;

#define DWC2_ISO_DONE_BITS  (HCINT_XFERCOMPL | HCINT_ACK)
#define DWC2_ISO_ERR_BITS   (HCINT_XACTERR | HCINT_BBLERR | HCINT_FRMOVRUN | HCINT_DATATGLERR | \
                             HCINT_STALL | HCINT_AHBERR | HCINT_NAK)

static FORCEINLINE BOOLEAN
Dwc2FrameBefore(_In_ ULONG A, _In_ ULONG B)
{
    return (LONG)(A - B) < 0;
}

static struct _URB_ISOCH_TRANSFER *
Dwc2IsoUrb(_In_ PDWC2_ISO_URB U)
{
    return &U->Urb->UrbIsochronousTransfer;
}

/* Byte size of packet i (validated at submit). */
static ULONG
Dwc2IsoPacketSize(_In_ struct _URB_ISOCH_TRANSFER *Iu, _In_ ULONG Pkt)
{
    ULONG end = (Pkt + 1 < Iu->NumberOfPackets) ? Iu->IsoPacket[Pkt + 1].Offset : Iu->TransferBufferLength;

    return end - Iu->IsoPacket[Pkt].Offset;
}

/* ------------------------------------------------------------------ */
/* allocation, registration                                            */
/* ------------------------------------------------------------------ */

PDWC2_ISO_EP
Dwc2IsoAlloc(VOID)
{
    /* zeroed by ExAllocatePool2 */
    return (PDWC2_ISO_EP)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(DWC2_ISO_EP), DWC2_POOL_TAG);
}

VOID
Dwc2IsoFree(_In_opt_ PDWC2_ISO_EP Iso)
{
    if (Iso != NULL) {
        ExFreePoolWithTag(Iso, DWC2_POOL_TAG);
    }
}

/* PASSIVE_LEVEL, from EvtUsbDeviceEndpointAdd after the endpoint fields are set. */
NTSTATUS
Dwc2IsoAttach(_In_ PDWC2_DEVICE Dev, _Inout_ PDWC2_ENDPOINT Ep, _In_ PDWC2_ISO_EP Iso)
{
    ULONG i, shift;
    NTSTATUS status = STATUS_INSUFFICIENT_RESOURCES;

    Iso->Ep = Ep;
    Iso->In = (Ep->EpAddress & 0x80) != 0;
    /* FS isochronous: 2^(bInterval-1) frames, bInterval 1..16 */
    shift = (Ep->Interval >= 1 && Ep->Interval <= 16) ? Ep->Interval - 1u : 0u;
    Iso->Interval = (shift > 10) ? 1024u : (1u << shift);
    for (i = 0; i != DWC2_ISO_MAX_INFLIGHT; i++) {
        Iso->Fl[i].Td.Channel = DWC2_NO_CHANNEL;
    }
    if (Dev->Interrupt == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }
    Dwc2AcquireHw(Dev);
    for (i = 0; i != DWC2_ISO_MAX_EPS; i++) {
        if (Dev->IsoEp[i] == NULL) {
            Dev->IsoEp[i] = Iso;
            Ep->Iso = Iso;
            status = STATUS_SUCCESS;
            break;
        }
    }
    Dwc2ReleaseHw(Dev);
    return status;
}

/* Interrupt lock held: take a packet off its host channel. */
static VOID
Dwc2IsoReleaseFlight(_In_ PDWC2_DEVICE Dev, _Inout_ PDWC2_ISO_FLIGHT Fl)
{
    ULONG ch = Fl->Td.Channel;

    if (ch != DWC2_NO_CHANNEL) {
        if (Dev->HwReady) {
            Dwc2Write(Dev, DWC2_HCINTMSK(ch), HCINT_DEFAULT_MASK);
            Dwc2ChannelFree(Dev, &Fl->Td);  /* disables a still-enabled channel */
        } else {
            Dev->Chan[ch].Allocated = FALSE;
            Dev->Chan[ch].WaitHalted = FALSE;
            Fl->Td.Channel = DWC2_NO_CHANNEL;
        }
    }
    if (Fl->Urb != NULL && Fl->Urb->InFlight != 0) {
        Fl->Urb->InFlight--;
    }
    Fl->Used = FALSE;
    Fl->Urb = NULL;
}

/* Interrupt lock held: drop every in-flight packet of one URB (cancel, failure). */
static VOID
Dwc2IsoDropUrbFlights(_In_ PDWC2_DEVICE Dev, _Inout_ PDWC2_ISO_EP Iso, _In_ PDWC2_ISO_URB U)
{
    ULONG i;

    for (i = 0; i != DWC2_ISO_MAX_INFLIGHT; i++) {
        if (Iso->Fl[i].Used && Iso->Fl[i].Urb == U) {
            Dwc2IsoReleaseFlight(Dev, &Iso->Fl[i]);
        }
    }
}

/*
 * From EvtEndpointCleanup. UCX purges the queue before it deletes the
 * endpoint, so normally no URB is left; anything still here is dropped
 * without completion (its request was completed by the purge).
 */
VOID
Dwc2IsoDetach(_In_opt_ PDWC2_DEVICE Dev, _Inout_ PDWC2_ENDPOINT Ep)
{
    PDWC2_ISO_EP iso = Ep->Iso;
    ULONG i;

    if (iso == NULL) {
        return;
    }
    if (Dev != NULL && Dev->Interrupt != NULL) {
        Dwc2AcquireHw(Dev);
        for (i = 0; i != DWC2_ISO_MAX_EPS; i++) {
            if (Dev->IsoEp[i] == iso) {
                Dev->IsoEp[i] = NULL;
            }
        }
        for (i = 0; i != DWC2_ISO_MAX_INFLIGHT; i++) {
            if (iso->Fl[i].Used) {
                Dwc2IsoReleaseFlight(Dev, &iso->Fl[i]);
            }
        }
        if (Ep->IsoBwNs != 0) {
            Dev->IsoBwNs = (Dev->IsoBwNs > Ep->IsoBwNs) ? Dev->IsoBwNs - Ep->IsoBwNs : 0;
            Ep->IsoBwNs = 0;
        }
        Ep->Iso = NULL;
        Dwc2ReleaseHw(Dev);
    } else {
        Ep->Iso = NULL;
    }
    Dwc2IsoFree(iso);
}

/* ------------------------------------------------------------------ */
/* bandwidth (USB 2.0 5.11.3, full-speed isochronous)                  */
/* ------------------------------------------------------------------ */

/*
 * FS isochronous transaction time in ns:
 *   OUT: 9107 + 83.54 * (3.167 + BitStuffTime(n)) + Host_Delay
 *   IN:  7268 + 83.54 * (3.167 + BitStuffTime(n)) + Host_Delay
 * BitStuffTime(n) = 1.1667 * 8 * n bit times (worst case). Host_Delay is
 * implementation specific; 1000 ns is assumed.
 */
static ULONG
Dwc2IsoBusTimeNs(_In_ BOOLEAN In, _In_ ULONG Bytes)
{
    ULONGLONG bitsX1000 = 3167ull + 9334ull * Bytes;
    ULONGLONG ns = (In ? 7268ull : 9107ull) + (8354ull * bitsX1000) / 100000ull + 1000ull;

    return (ns > MAXULONG) ? MAXULONG : (ULONG)ns;
}

/*
 * From EvtUsbDeviceEndpointsConfigure, before the endpoints are marked
 * enabled. Admits the configuration only if the isochronous endpoints of
 * all devices fit DWC2_ISO_FS_BUDGET_NS per frame; otherwise sets
 * FailureFlags.InsufficientBandwidth (UCX then fails SELECT_INTERFACE and
 * usbaudio2.sys can try another alternate setting).
 */
NTSTATUS
Dwc2IsoEndpointsConfigure(_In_ PDWC2_DEVICE Dev, _Inout_ PENDPOINTS_CONFIGURE Cfg)
{
    ULONG i, freed = 0, added = 0, total;
    PDWC2_ENDPOINT ep;

    if (Dev->Interrupt == NULL) {
        return STATUS_SUCCESS;
    }
    Dwc2AcquireHw(Dev);
    for (i = 0; i < Cfg->EndpointsToDisableCount; i++) {
        ep = Dwc2GetEndpoint(Cfg->EndpointsToDisable[i]);
        freed += ep->IsoBwNs;
    }
    for (i = 0; i < Cfg->EndpointsToEnableCount; i++) {
        ep = Dwc2GetEndpoint(Cfg->EndpointsToEnable[i]);
        if (ep->Type == DWC2_EP_ISOCH && ep->IsoBwNs == 0) {
            added += Dwc2IsoBusTimeNs((ep->EpAddress & 0x80) != 0, ep->Mps);
        }
    }
    total = ((Dev->IsoBwNs > freed) ? Dev->IsoBwNs - freed : 0) + added;
    if (added != 0 && total > DWC2_ISO_FS_BUDGET_NS) {
        Cfg->FailureFlags.InsufficientBandwidth = 1;
        InterlockedIncrement(&Dev->Cnt.IsoBwReject);
        Dwc2Tr(Dev, TrIso, IsoTrBw, total, 1);
        Dwc2ReleaseHw(Dev);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    for (i = 0; i < Cfg->EndpointsToDisableCount; i++) {
        Dwc2GetEndpoint(Cfg->EndpointsToDisable[i])->IsoBwNs = 0;
    }
    for (i = 0; i < Cfg->EndpointsToEnableCount; i++) {
        ep = Dwc2GetEndpoint(Cfg->EndpointsToEnable[i]);
        if (ep->Type == DWC2_EP_ISOCH && ep->IsoBwNs == 0) {
            ep->IsoBwNs = Dwc2IsoBusTimeNs((ep->EpAddress & 0x80) != 0, ep->Mps);
        }
    }
    Dev->IsoBwNs = total;
    Dwc2Tr(Dev, TrIso, IsoTrBw, total, 0);
    Dwc2ReleaseHw(Dev);
    return STATUS_SUCCESS;
}

/* Optional UCX callback: how far ahead of the wire a client must submit. */
_Use_decl_annotations_
NTSTATUS
Dwc2IsoEvtGetPathDelays(UCXENDPOINT UcxEndpoint, PUCX_ENDPOINT_ISOCH_TRANSFER_PATH_DELAYS Delays)
{
    UNREFERENCED_PARAMETER(UcxEndpoint);
    /* OUT packets are armed one frame ahead; completion waits for the DPC */
    Delays->MaximumSendPathDelayInMilliSeconds = DWC2_ISO_ASAP_LEAD;
    Delays->MaximumCompletionPathDelayInMilliSeconds = 2;
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* packet / URB completion (interrupt lock held)                       */
/* ------------------------------------------------------------------ */

static VOID
Dwc2IsoFinishUrb(_In_ PDWC2_DEVICE Dev, _Inout_ PDWC2_ISO_EP Iso, _Inout_ PDWC2_ISO_URB U)
{
    struct _URB_ISOCH_TRANSFER *iu = Dwc2IsoUrb(U);

    iu->ErrorCount = U->ErrorCount;
    if (Iso->In) {
        iu->TransferBufferLength = U->Bytes;
    }
    if (U->ErrorCount >= U->NumPackets) {
        U->Status = STATUS_UNSUCCESSFUL;
        U->UsbdStatus = USBD_STATUS_ISOCH_REQUEST_FAILED;
        InterlockedIncrement(&Dev->Cnt.IsoUrbFailed);
    } else {
        U->Status = STATUS_SUCCESS;
        U->UsbdStatus = USBD_STATUS_SUCCESS;
        InterlockedIncrement(&Dev->Cnt.IsoUrbOk);
    }
    iu->Hdr.Status = U->UsbdStatus;
    U->State = DWC2_ISO_URB_DONE;
    Dev->XferComplete = TRUE;   /* the ISR queues the DPC */
    Dwc2Tr(Dev, TrIso, IsoTrUrbDone, U->ErrorCount, U->Bytes);
}

static VOID
Dwc2IsoResolve(_In_ PDWC2_DEVICE Dev, _Inout_ PDWC2_ISO_EP Iso, _Inout_ PDWC2_ISO_URB U, _In_ ULONG Pkt,
               _In_ USBD_STATUS St, _In_ ULONG Len)
{
    struct _URB_ISOCH_TRANSFER *iu = Dwc2IsoUrb(U);

    iu->IsoPacket[Pkt].Status = St;
    if (Iso->In) {
        iu->IsoPacket[Pkt].Length = USBD_SUCCESS(St) ? Len : 0;
    }
    if (USBD_SUCCESS(St)) {
        U->Bytes += Len;
        InterlockedIncrement(&Dev->Cnt.IsoPktOk);
        InterlockedExchangeAdd(Iso->In ? &Dev->Cnt.IsoBytesIn : &Dev->Cnt.IsoBytesOut, (LONG)Len);
        Iso->Streaming = TRUE;
    } else {
        U->ErrorCount++;
        InterlockedIncrement(&Dev->Cnt.IsoPktErr);
    }
    U->Resolved++;
    if (U->Resolved >= U->NumPackets && U->InFlight == 0 && U->State == DWC2_ISO_URB_QUEUED) {
        Dwc2IsoFinishUrb(Dev, Iso, U);
    }
}

/* ------------------------------------------------------------------ */
/* host channel programming ([port] dwc_otg_host_data_tx / _rx)        */
/* ------------------------------------------------------------------ */

/* Returns FALSE if the packet could not be put on a channel this frame. */
static BOOLEAN
Dwc2IsoArm(_In_ PDWC2_DEVICE Dev, _Inout_ PDWC2_ISO_EP Iso, _Inout_ PDWC2_ISO_URB U, _In_ ULONG Pkt,
           _In_ ULONG Frame)
{
    PDWC2_ENDPOINT ep = Iso->Ep;
    struct _URB_ISOCH_TRANSFER *iu = Dwc2IsoUrb(U);
    PDWC2_ISO_FLIGHT fl = NULL;
    ULONG i, len, xfer, words, sts, ch, hcchar;

    for (i = 0; i != DWC2_ISO_MAX_INFLIGHT; i++) {
        if (!Iso->Fl[i].Used) {
            fl = &Iso->Fl[i];
            break;
        }
    }
    if (fl == NULL) {
        InterlockedIncrement(&Dev->Cnt.IsoNoChannel);
        return FALSE;
    }
    len = Dwc2IsoPacketSize(iu, Pkt);
    xfer = Iso->In ? ep->Mps : len;

    /*
     * [port] dwc_otg_host_check_tx_fifo_empty: periodic data uses the
     * periodic TX FIFO and the periodic request queue (IN needs a queue
     * entry too).
     */
    sts = Dwc2Read(Dev, DWC2_HPTXSTS);
    words = Iso->In ? 0 : (len + 3) / 4;
    if (GNPTXSTS_QSPCAVAIL(sts) == 0 || GNPTXSTS_FSPCAVAIL(sts) < words) {
        InterlockedIncrement(&Dev->Cnt.IsoFifoFull);
        Dwc2HcdEnableSof(Dev);
        return FALSE;
    }
    fl->Td.Channel = DWC2_NO_CHANNEL;
    if (Dwc2ChannelAlloc(Dev, &fl->Td, FALSE)) {
        InterlockedIncrement(&Dev->Cnt.IsoNoChannel);
        return FALSE;
    }
    ch = fl->Td.Channel;
    /* the halt of a periodic slave-mode channel may be reported by XFERCOMPL only */
    Dwc2Write(Dev, DWC2_HCINTMSK(ch), HCINT_DEFAULT_MASK | HCINT_XFERCOMPL);

    hcchar = ((ULONG)ep->UsbDev->Address << HCCHAR_DEVADDR_SHIFT) |
             ((ULONG)(ep->EpAddress & 0x0F) << HCCHAR_EPNUM_SHIFT) |
             ((ULONG)ep->Mps & HCCHAR_MPS_MASK) |
             ((ULONG)DWC2_EP_ISOCH << HCCHAR_EPTYPE_SHIFT) |
             (1u << HCCHAR_MC_SHIFT) |      /* one transaction per frame (databook: 0 is reserved) */
             HCCHAR_CHENA;
    if (Iso->In) {
        hcchar |= HCCHAR_EPDIR_IN;
    }
    /* [port] the core runs a periodic channel in the frame whose parity matches ODDFRM */
    if (Frame & 1) {
        hcchar |= HCCHAR_ODDFRM;
    }
    fl->Used = TRUE;
    fl->Overrun = FALSE;
    fl->Urb = U;
    fl->Packet = Pkt;
    fl->Frame = Frame;
    fl->Len = Iso->In ? 0 : len;
    U->InFlight++;

    /* full speed: one packet per frame, always DATA0 */
    Dwc2StartChannel(Dev, ch,
                     (xfer << HCTSIZ_XFERSIZE_SHIFT) | (1u << HCTSIZ_PKTCNT_SHIFT) |
                     (HCTSIZ_PID_DATA0 << HCTSIZ_PID_SHIFT),
                     0, hcchar);
    if (!Iso->In && len != 0) {
        /* must enable the channel before writing data to the FIFO */
        Dwc2WriteFifo(Dev, U->Buffer + iu->IsoPacket[Pkt].Offset, DWC2_DFIFO(ch), len);
    }
    {
        /* diagnostics: frame-remaining time at arm, and arming inside the target frame already */
        ULONG hfnum = Dwc2Read(Dev, DWC2_HFNUM);

        if ((hfnum & 0x3FFF) == (Frame & 0x3FFF)) {
            InterlockedIncrement(&Dev->Cnt.IsoArmLate);
        }
        Dwc2Tr(Dev, TrIso, IsoTrArm, ch | (Pkt << 8), (Frame & 0xFFFF) | (hfnum & 0xFFFF0000u));
    }
    return TRUE;
}

/* Interrupt lock held: consume RX data and HCINT bits of one in-flight packet. */
static VOID
Dwc2IsoCheckFlight(_In_ PDWC2_DEVICE Dev, _Inout_ PDWC2_ISO_EP Iso, _Inout_ PDWC2_ISO_FLIGHT Fl, _In_ ULONG Now)
{
    PDWC2_ISO_URB u = Fl->Urb;
    ULONG ch = Fl->Td.Channel;
    ULONG pkt = Fl->Packet;
    ULONG hcint, count, room;
    USBD_STATUS st;
    ULONG len;

    if (ch == DWC2_NO_CHANNEL || u == NULL) {
        return;
    }
    if (Iso->In && Dev->LastRxStatus != 0 && GRXSTS_CHNUM(Dev->LastRxStatus) == ch) {
        if ((Dev->LastRxStatus & GRXSTS_PKTSTS_MASK) == GRXSTS_PKTSTS_IN_DATA &&
            !(Dev->Chan[ch].HcInt & HCINT_SOFTWARE_ONLY)) {
            count = GRXSTS_BCNT(Dev->LastRxStatus);
            room = Dwc2IsoPacketSize(Dwc2IsoUrb(u), pkt);
            if (count > room || count > Iso->Ep->Mps) {
                Fl->Overrun = TRUE;     /* the data is dumped by Dwc2CommonRxAck */
            } else if (count != 0) {
                Dwc2ReadFifo(Dev, u->Buffer + Dwc2IsoUrb(u)->IsoPacket[pkt].Offset, count);
                Fl->Len = count;
            }
            Dev->Chan[ch].HcInt |= HCINT_SOFTWARE_ONLY;
        }
        Dwc2CommonRxAck(Dev);
    }
    hcint = Dev->Chan[ch].HcInt;

    if (Iso->In ? ((hcint & HCINT_XFERCOMPL) || ((hcint & HCINT_ACK) && (hcint & HCINT_SOFTWARE_ONLY)))
                : (hcint & DWC2_ISO_DONE_BITS)) {
        if (Fl->Overrun) {
            InterlockedIncrement(&Dev->Cnt.IsoPktOverrun);
            st = USBD_STATUS_DATA_OVERRUN;
        } else {
            st = USBD_STATUS_SUCCESS;
        }
        len = Fl->Len;
    } else if (hcint & DWC2_ISO_ERR_BITS) {
        /* [port] no retries for isochronous: the packet is lost */
        Dev->LastErrorHcInt = hcint;
        if (Dev->TraceFreezeOnIsoError && Dev->TraceFreeze == 0) {
            Dev->TraceFreeze = 600;     /* keep ~600 more entries, then freeze the ring */
        }
        st = USBD_STATUS_ISO_TD_ERROR;
        len = 0;
    } else if ((LONG)(Now - Fl->Frame) >= 2) {
        /* nothing reported one full frame after its frame: give the channel back */
        InterlockedIncrement(&Dev->Cnt.IsoPktMissed);
        Dwc2Tr(Dev, TrIso, IsoTrMiss, ch | (pkt << 8), Fl->Frame);
        st = USBD_STATUS_ISO_NOT_ACCESSED_BY_HW;
        len = 0;
    } else {
        return;     /* still busy */
    }
    Dwc2Tr(Dev, TrIso, IsoTrDone, ch | (pkt << 8), hcint);
    Dwc2IsoReleaseFlight(Dev, Fl);
    Dwc2IsoResolve(Dev, Iso, u, pkt, st, len);
}

/* Oldest queued URB that still has packets to arm. */
static PDWC2_ISO_URB
Dwc2IsoNextToArm(_In_ PDWC2_ISO_EP Iso)
{
    PDWC2_ISO_URB best = NULL;
    ULONG i;

    for (i = 0; i != DWC2_ISO_MAX_URBS; i++) {
        PDWC2_ISO_URB u = &Iso->Urbs[i];

        if (u->State != DWC2_ISO_URB_QUEUED || u->NextArm >= u->NumPackets) {
            continue;
        }
        if (best == NULL || (LONG)(u->Seq - best->Seq) < 0) {
            best = u;
        }
    }
    return best;
}

static BOOLEAN
Dwc2IsoHasQueued(_In_ PDWC2_ISO_EP Iso, _In_opt_ PDWC2_ISO_URB Except)
{
    ULONG i;

    for (i = 0; i != DWC2_ISO_MAX_URBS; i++) {
        if (&Iso->Urbs[i] != Except && Iso->Urbs[i].State == DWC2_ISO_URB_QUEUED) {
            return TRUE;
        }
    }
    return FALSE;
}

/* Once per new frame: retire late packets, arm the packet of this frame. */
static VOID
Dwc2IsoSchedule(_In_ PDWC2_DEVICE Dev, _Inout_ PDWC2_ISO_EP Iso, _In_ ULONG Now)
{
    /*
     * Both directions are armed for the NEXT frame. FreeBSD arms non-split
     * IN for the current frame; on BCM2712 (slave mode, FS root port) every
     * such IN packet ended in FRMOVRUN (measured 2026-12-01: the periodic
     * request has to be queued before the frame's SOF), while OUT armed one
     * frame ahead never failed.
     */
    ULONG target = Now + 1;
    PDWC2_ISO_URB u;
    ULONG f, pkt, guard;

    for (guard = 0; guard != DWC2_ISO_MAX_URBS * DWC2_ISO_MAX_PACKETS_FS; guard++) {
        u = Dwc2IsoNextToArm(Iso);
        if (u == NULL) {
            /* underrun: the stream ran dry (counted once until the next submit) */
            if (Iso->Streaming && !Iso->Starved && !Dwc2IsoHasQueued(Iso, NULL)) {
                Iso->Starved = TRUE;
                InterlockedIncrement(&Dev->Cnt.IsoUnderrun);
            }
            return;
        }
        f = u->StartFrame + u->NextArm * Iso->Interval;
        if (Dwc2FrameBefore(f, target)) {
            pkt = u->NextArm++;
            InterlockedIncrement(&Dev->Cnt.IsoPktLate);
            Dwc2Tr(Dev, TrIso, IsoTrLate, pkt, f);
            Dwc2IsoResolve(Dev, Iso, u, pkt, USBD_STATUS_ISO_NOT_ACCESSED_LATE, 0);
            continue;
        }
        if (f != target) {
            return;     /* the next packet belongs to a later frame */
        }
        pkt = u->NextArm++;
        if (!Dwc2IsoArm(Dev, Iso, u, pkt, f)) {
            Dwc2IsoResolve(Dev, Iso, u, pkt, USBD_STATUS_ISO_NOT_ACCESSED_BY_HW, 0);
        }
        /* with Interval >= 1 the following packet is in a later frame; loop to confirm */
    }
}

/*
 * Called from Dwc2HcdPoll for every interrupt, before the non-periodic
 * transfers run (periodic traffic first, as in FreeBSD's schedule order).
 */
VOID
Dwc2IsoRun(_In_ PDWC2_DEVICE Dev)
{
    ULONG now = Dev->FrameExt;
    BOOLEAN newFrame = !Dev->IsoFrameValid || now != Dev->IsoLastFrame;
    BOOLEAN active = FALSE;
    PDWC2_ISO_EP iso;
    ULONG e, i;

    for (e = 0; e != DWC2_ISO_MAX_EPS; e++) {
        iso = Dev->IsoEp[e];
        if (iso == NULL) {
            continue;
        }
        for (i = 0; i != DWC2_ISO_MAX_INFLIGHT; i++) {
            if (iso->Fl[i].Used) {
                Dwc2IsoCheckFlight(Dev, iso, &iso->Fl[i], now);
            }
        }
        if (newFrame) {
            Dwc2IsoSchedule(Dev, iso, now);
        }
        if (Dwc2IsoHasQueued(iso, NULL)) {
            active = TRUE;
        }
    }
    if (newFrame) {
        if (Dev->IsoFrameValid && active && (LONG)(now - Dev->IsoLastFrame) > 1) {
            InterlockedIncrement(&Dev->Cnt.IsoFrameSkip);
        }
        Dev->IsoLastFrame = now;
        Dev->IsoFrameValid = TRUE;
    }
    if (active) {
        Dwc2HcdEnableSof(Dev);  /* also sets NeedSof, so Dwc2UpdateSchedule keeps SOF on */
    }
}

/* ------------------------------------------------------------------ */
/* URB intake                                                           */
/* ------------------------------------------------------------------ */

static VOID
Dwc2IsoCompleteNow(_In_ WDFREQUEST Request, _In_ PURB Urb, _In_ NTSTATUS Status, _In_ USBD_STATUS UsbdStatus)
{
    Urb->UrbHeader.Status = UsbdStatus;
    WdfRequestComplete(Request, Status);
}

/* Interrupt lock held: finish a queued/reserved URB with one status for all remaining packets. */
static VOID
Dwc2IsoFailUrbLocked(_In_ PDWC2_DEVICE Dev, _Inout_ PDWC2_ISO_EP Iso, _Inout_ PDWC2_ISO_URB U,
                     _In_ NTSTATUS Status, _In_ USBD_STATUS UsbdStatus)
{
    struct _URB_ISOCH_TRANSFER *iu = Dwc2IsoUrb(U);

    /* packets without a final status keep USBD_STATUS_ISO_NOT_ACCESSED_BY_HW (set at submit) */
    Dwc2IsoDropUrbFlights(Dev, Iso, U);
    iu->ErrorCount = U->ErrorCount + (U->NumPackets - U->Resolved);
    U->Status = Status;
    U->UsbdStatus = UsbdStatus;
    iu->Hdr.Status = UsbdStatus;
    U->State = DWC2_ISO_URB_DONE;
    Dev->XferComplete = TRUE;
    InterlockedIncrement(&Dev->Cnt.IsoUrbFailed);
}

VOID
Dwc2IsoSubmit(_In_ PDWC2_DEVICE Dev, _In_ PDWC2_ENDPOINT Ep, _In_ WDFREQUEST Request, _In_ PURB Urb)
{
    struct _URB_ISOCH_TRANSFER *iu = &Urb->UrbIsochronousTransfer;
    PDWC2_ISO_EP iso = Ep->Iso;
    PDWC2_ISO_URB u = NULL;
    PUCHAR buffer;
    ULONG n, i, prev, size, now, earliest, start;
    BOOLEAN canceled, completeNow = FALSE;
    NTSTATUS status;

    InterlockedIncrement(&Dev->Cnt.IsoUrbs);
    /* scope of this patch: full-speed devices without split transactions */
    if (iso == NULL || Ep->Type != DWC2_EP_ISOCH || Ep->UsbDev == NULL || Ep->UsbDev->UseSplit ||
        Ep->UsbDev->Speed != UsbFullSpeed) {
        InterlockedIncrement(&Dev->Cnt.IsochRejected);
        Dwc2IsoCompleteNow(Request, Urb, STATUS_NOT_SUPPORTED, USBD_STATUS_NOT_SUPPORTED);
        return;
    }
    n = iu->NumberOfPackets;
    if (n == 0 || n > DWC2_ISO_MAX_PACKETS_FS || iu->TransferBufferLength == 0 ||
        Ep->Mps == 0 || Ep->Mps > DWC2_MAX_PACKET_BYTES || (!iso->In && Ep->Mps > Dev->FifoPTx)) {
        Dwc2IsoCompleteNow(Request, Urb, STATUS_INVALID_PARAMETER, USBD_STATUS_INVALID_PARAMETER);
        return;
    }
    /* offsets ascending and inside the buffer; OUT packets at most wMaxPacketSize */
    prev = 0;
    for (i = 0; i != n; i++) {
        ULONG off = iu->IsoPacket[i].Offset;

        if (off < prev || off > iu->TransferBufferLength) {
            Dwc2IsoCompleteNow(Request, Urb, STATUS_INVALID_PARAMETER, USBD_STATUS_INVALID_PARAMETER);
            return;
        }
        prev = off;
    }
    for (i = 0; i != n; i++) {
        size = Dwc2IsoPacketSize(iu, i);
        if (!iso->In && size > Ep->Mps) {
            Dwc2IsoCompleteNow(Request, Urb, STATUS_INVALID_PARAMETER, USBD_STATUS_INVALID_PARAMETER);
            return;
        }
        iu->IsoPacket[i].Status = USBD_STATUS_ISO_NOT_ACCESSED_BY_HW;
        if (iso->In) {
            iu->IsoPacket[i].Length = 0;
        }
    }
    iu->ErrorCount = 0;
    if (iu->TransferBufferMDL != NULL) {
        buffer = (PUCHAR)MmGetSystemAddressForMdlSafe(iu->TransferBufferMDL, NormalPagePriority | MdlMappingNoExecute);
    } else {
        buffer = (PUCHAR)iu->TransferBuffer;
    }
    if (buffer == NULL) {
        Dwc2IsoCompleteNow(Request, Urb, STATUS_INSUFFICIENT_RESOURCES, USBD_STATUS_INSUFFICIENT_RESOURCES);
        return;
    }

    Dwc2AcquireHw(Dev);
    for (i = 0; i != DWC2_ISO_MAX_URBS; i++) {
        if (iso->Urbs[i].State == DWC2_ISO_URB_FREE && !iso->Urbs[i].Claimed) {
            u = &iso->Urbs[i];
            break;
        }
    }
    if (u != NULL) {
        RtlZeroMemory(u, sizeof(*u));
        u->State = DWC2_ISO_URB_RESERVED;
        u->Request = Request;
        u->Urb = Urb;
        u->Buffer = buffer;
        u->NumPackets = n;
        u->Seq = iso->SeqNext++;
    }
    Dwc2ReleaseHw(Dev);
    if (u == NULL) {
        InterlockedIncrement(&Dev->Cnt.IsoNoSlot);
        Dwc2IsoCompleteNow(Request, Urb, STATUS_INSUFFICIENT_RESOURCES, USBD_STATUS_INSUFFICIENT_RESOURCES);
        return;
    }

    status = WdfRequestMarkCancelableEx(Request, Dwc2IsoEvtCancel);
    if (!NT_SUCCESS(status)) {
        Dwc2AcquireHw(Dev);
        if (u->Request == Request) {
            u->Request = NULL;
            u->State = DWC2_ISO_URB_FREE;
        }
        Dwc2ReleaseHw(Dev);
        InterlockedIncrement(&Dev->Cnt.IsoUrbCancelled);
        Dwc2IsoCompleteNow(Request, Urb, status, USBD_STATUS_CANCELED);
        return;
    }

    Dwc2AcquireHw(Dev);
    canceled = (u->Request != Request) || u->Canceled || u->State != DWC2_ISO_URB_RESERVED;
    if (!canceled) {
        if (!Dev->HwReady) {
            Dwc2IsoFailUrbLocked(Dev, iso, u, STATUS_NO_SUCH_DEVICE, USBD_STATUS_DEVICE_GONE);
            completeNow = TRUE;
        } else {
            Dwc2UpdateFrameExt(Dev);
            now = Dev->FrameExt;
            /* first frame a packet can still be armed for */
            earliest = now + DWC2_ISO_ASAP_LEAD;
            if (iu->TransferFlags & USBD_START_ISO_TRANSFER_ASAP) {
                if (iso->NextValid && Dwc2IsoHasQueued(iso, u)) {
                    start = iso->NextFrame;             /* continue the stream, late packets get marked */
                } else if (iso->NextValid && !Dwc2FrameBefore(iso->NextFrame, earliest)) {
                    start = iso->NextFrame;             /* idle but still in time */
                } else {
                    if (iso->NextValid) {
                        InterlockedIncrement(&Dev->Cnt.IsoResync);
                        Dwc2Tr(Dev, TrIso, IsoTrResync, iso->NextFrame, earliest);
                    }
                    start = earliest;
                }
                iu->StartFrame = start;
            } else {
                start = iu->StartFrame;
                if ((LONG)(start - now) > DWC2_ISO_START_WINDOW || (LONG)(now - start) > DWC2_ISO_START_WINDOW) {
                    InterlockedIncrement(&Dev->Cnt.IsoBadStart);
                    Dwc2IsoFailUrbLocked(Dev, iso, u, STATUS_UNSUCCESSFUL, USBD_STATUS_BAD_START_FRAME);
                    completeNow = TRUE;
                }
            }
            if (!completeNow) {
                u->StartFrame = start;
                iso->NextFrame = start + n * iso->Interval;
                iso->NextValid = TRUE;
                iso->Starved = FALSE;
                u->State = DWC2_ISO_URB_QUEUED;
                Dwc2Tr(Dev, TrIso, IsoTrSubmit, u->Seq | ((ULONG)Ep->EpAddress << 24), start);
                Dwc2HcdEnableSof(Dev);
            }
        }
    }
    Dwc2ReleaseHw(Dev);
    if (completeNow) {
        Dwc2IsoCompleteDone(Dev);
    }
}

/* ------------------------------------------------------------------ */
/* completion and cancellation                                          */
/* ------------------------------------------------------------------ */

/*
 * Interrupt lock held: a DONE URB not yet claimed; within an endpoint the
 * one with the lowest sequence number, so URBs complete in submission order.
 */
static PDWC2_ISO_URB
Dwc2IsoFindDone(_In_ PDWC2_DEVICE Dev)
{
    PDWC2_ISO_URB best;
    PDWC2_ISO_EP iso;
    ULONG e, i;

    for (e = 0; e != DWC2_ISO_MAX_EPS; e++) {
        iso = Dev->IsoEp[e];
        if (iso == NULL) {
            continue;
        }
        best = NULL;
        for (i = 0; i != DWC2_ISO_MAX_URBS; i++) {
            PDWC2_ISO_URB u = &iso->Urbs[i];

            if (u->State != DWC2_ISO_URB_DONE || u->Claimed) {
                continue;
            }
            if (best == NULL || (LONG)(u->Seq - best->Seq) < 0) {
                best = u;
            }
        }
        if (best != NULL) {
            return best;
        }
    }
    return NULL;
}

VOID
Dwc2IsoCompleteDone(_In_ PDWC2_DEVICE Dev)
{
    PDWC2_ISO_URB u;
    WDFREQUEST request;
    NTSTATUS status;
    BOOLEAN mine;
    ULONG guard;

    if (Dev->Interrupt == NULL) {
        return;
    }
    for (guard = 0; guard != DWC2_ISO_MAX_EPS * DWC2_ISO_MAX_URBS; guard++) {
        WdfSpinLockAcquire(Dev->CancelLock);
        Dwc2AcquireHw(Dev);
        u = Dwc2IsoFindDone(Dev);
        if (u != NULL) {
            u->Claimed = TRUE;
            request = u->Request;
            status = u->Status;
        } else {
            request = NULL;
            status = STATUS_SUCCESS;
        }
        Dwc2ReleaseHw(Dev);
        if (u == NULL) {
            WdfSpinLockRelease(Dev->CancelLock);
            return;
        }
        mine = FALSE;
        if (request != NULL && !u->Canceled) {
            /* DISPATCH_LEVEL, CancelLock held: the cancel routine cannot run concurrently */
            if (WdfRequestUnmarkCancelable(request) != STATUS_CANCELLED) {
                mine = TRUE;
            }
        }
        Dwc2AcquireHw(Dev);
        if (mine || request == NULL) {
            u->Request = NULL;
            u->State = DWC2_ISO_URB_FREE;
            u->Claimed = FALSE;
        }
        /* else: the cancel routine waits for CancelLock, completes it and frees the slot */
        Dwc2ReleaseHw(Dev);
        WdfSpinLockRelease(Dev->CancelLock);
        if (mine) {
            WdfRequestComplete(request, status);
        }
    }
}

_Use_decl_annotations_
static VOID
Dwc2IsoEvtCancel(WDFREQUEST Request)
{
    PDWC2_QUEUE_CONTEXT q = Dwc2GetQueueContext(WdfRequestGetIoQueue(Request));
    PDWC2_ENDPOINT ep = q->Ep;
    PDWC2_DEVICE dev = ep->Dev;
    PDWC2_ISO_EP iso;
    PURB urb = NULL;
    BOOLEAN mine = FALSE;
    ULONG i;

    WdfSpinLockAcquire(dev->CancelLock);
    Dwc2AcquireHw(dev);
    iso = ep->Iso;
    if (iso != NULL) {
        for (i = 0; i != DWC2_ISO_MAX_URBS; i++) {
            PDWC2_ISO_URB u = &iso->Urbs[i];

            if (u->State == DWC2_ISO_URB_FREE || u->Request != Request) {
                continue;
            }
            Dwc2IsoDropUrbFlights(dev, iso, u);
            urb = u->Urb;
            u->Request = NULL;
            u->Canceled = TRUE;
            u->Claimed = FALSE;
            u->State = DWC2_ISO_URB_FREE;
            mine = TRUE;
            Dwc2Tr(dev, TrIso, IsoTrCancel, u->Seq, 0);
            break;
        }
    }
    Dwc2ReleaseHw(dev);
    WdfSpinLockRelease(dev->CancelLock);

    if (!mine) {
        /* not reachable by the protocol; never complete a request we do not own */
        Dwc2Tr(dev, TrError, 2, 0, 0);
        return;
    }
    InterlockedIncrement(&dev->Cnt.IsoUrbCancelled);
    if (urb != NULL) {
        urb->UrbHeader.Status = USBD_STATUS_CANCELED;
    }
    WdfRequestComplete(Request, STATUS_CANCELLED);
}

/* Lock NOT held, IRQL <= DISPATCH_LEVEL (D0Exit, controller reset). */
VOID
Dwc2IsoFailAll(_In_ PDWC2_DEVICE Dev, _In_ NTSTATUS Status, _In_ USBD_STATUS UsbdStatus)
{
    PDWC2_ISO_EP iso;
    ULONG e, i;

    if (Dev->Interrupt == NULL) {
        return;
    }
    Dwc2AcquireHw(Dev);
    for (e = 0; e != DWC2_ISO_MAX_EPS; e++) {
        iso = Dev->IsoEp[e];
        if (iso == NULL) {
            continue;
        }
        for (i = 0; i != DWC2_ISO_MAX_URBS; i++) {
            if (iso->Urbs[i].State == DWC2_ISO_URB_QUEUED) {
                Dwc2IsoFailUrbLocked(Dev, iso, &iso->Urbs[i], Status, UsbdStatus);
            }
        }
        for (i = 0; i != DWC2_ISO_MAX_INFLIGHT; i++) {
            if (iso->Fl[i].Used) {
                Dwc2IsoReleaseFlight(Dev, &iso->Fl[i]);
            }
        }
        iso->NextValid = FALSE;
        iso->Streaming = FALSE;
    }
    Dev->IsoFrameValid = FALSE;
    Dwc2ReleaseHw(Dev);
    Dwc2IsoCompleteDone(Dev);
}
