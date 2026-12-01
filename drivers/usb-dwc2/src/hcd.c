/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * dwc2hcd: host channel transfer engine (slave/PIO mode), split
 * transactions and the software transfer schedule.
 *
 * This file is a port of the host-mode parts of FreeBSD
 * sys/dev/usb/controller/dwc_otg.c (freebsd-src main, fetched 2026-12-01):
 * dwc_otg_init_fifo (host part), dwc_otg_write_fifo/read_fifo,
 * dwc_otg_common_rx_ack, dwc_otg_clear_hcint,
 * dwc_otg_host_check_tx_fifo_empty, dwc_otg_host_channel_alloc/free,
 * dwc_otg_host_dump_rx, dwc_otg_host_setup_tx, dwc_otg_host_rate_check*,
 * dwc_otg_host_data_rx(_sub), dwc_otg_host_data_tx, dwc_otg_xfer_do_fifo,
 * dwc_otg_update_host_transfer_schedule_locked,
 * dwc_otg_interrupt_poll_locked and the host part of
 * dwc_otg_setup_standard_chain. The state machines, the TT slot arithmetic
 * and the "interrupt endpoints run as CONTROL type with a software timer"
 * workaround are FreeBSD's. Adapted to Windows (KMDF, URB-based transfers,
 * no isochronous yet, one host channel per TD); changes are marked
 * "[port]". See ../NOTICE.md.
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
 * Locking: every function in this file runs with the WDF interrupt lock
 * held (in the ISR, or under WdfInterruptAcquireLock), except
 * Dwc2HcdInitFifo which runs in D0Entry before the interrupt is unmasked.
 */

#include "dwc2hcd.h"

static DWC2_TD_FN Dwc2TdSetupTx;
static DWC2_TD_FN Dwc2TdDataRx;
static DWC2_TD_FN Dwc2TdDataTx;

/* [port] NAK back-off for non-periodic IN: after this many NAKs in a row
 * retry once per frame instead of once per microframe. */
#define DWC2_NAK_BACKOFF        16

/* ------------------------------------------------------------------ */
/* FIFO access                                                         */
/* ------------------------------------------------------------------ */

/*
 * Dwc2WriteFifo, Dwc2ReadFifo, Dwc2CommonRxAck, Dwc2ChannelAlloc,
 * Dwc2ChannelFree and Dwc2StartChannel are also used by the isochronous
 * engine (iso.c); prototypes in dwc2hcd.h.
 *
 * [port] FreeBSD writes aligned data straight from the buffer; here every
 * packet (<= 1024 bytes) goes through Dev->Bounce, which also takes care
 * of unaligned URB buffers.
 */
VOID
Dwc2WriteFifo(_In_ PDWC2_DEVICE Dev, _In_reads_bytes_(Count) const UCHAR *Src, _In_ ULONG Fifo,
              _In_ ULONG Count)
{
    ULONG words = (Count + 3) / 4;

    if (Count == 0) {
        return;
    }
    if (Count > sizeof(Dev->Bounce)) {
        Count = sizeof(Dev->Bounce);
        words = Count / 4;
    }
    Dev->Bounce[words - 1] = 0;
    RtlCopyMemory(Dev->Bounce, Src, Count);
    WRITE_REGISTER_BUFFER_ULONG((volatile ULONG *)(Dev->Regs + Fifo), Dev->Bounce, words);
}

VOID
Dwc2ReadFifo(_In_ PDWC2_DEVICE Dev, _Out_writes_bytes_(Count) PUCHAR Dst, _In_ ULONG Count)
{
    ULONG words = (Count + 3) / 4;

    if (Count == 0) {
        return;
    }
    if (Count > sizeof(Dev->Bounce)) {
        Count = sizeof(Dev->Bounce);
        words = Count / 4;
    }
    READ_REGISTER_BUFFER_ULONG((volatile ULONG *)(Dev->Regs + Dev->CurrentRxFifo), Dev->Bounce, words);
    RtlCopyMemory(Dst, Dev->Bounce, Count);
    Count = words * 4;
    Dev->CurrentRxBytes = (Dev->CurrentRxBytes > Count) ? Dev->CurrentRxBytes - Count : 0;
    Dev->CurrentRxFifo += Count;
}

static VOID
Dwc2FifoReset(_In_ PDWC2_DEVICE Dev, _In_ ULONG Value)
{
    ULONG i;

    Dwc2Write(Dev, DWC2_GRSTCTL, Value);
    for (i = 0; i != 1000; i++) {
        if (!(Dwc2Read(Dev, DWC2_GRSTCTL) & (GRSTCTL_TXFFLSH | GRSTCTL_RXFFLSH))) {
            break;
        }
        KeStallExecutionProcessor(1);
    }
}

/*
 * dwc_otg_init_fifo(), host mode. Sizes in bytes. The last 16 words of the
 * data FIFO RAM are reserved; the rest is split in half for RX, the other
 * half equally between the non-periodic and the periodic TX FIFO.
 */
VOID
Dwc2HcdInitFifo(_In_ PDWC2_DEVICE Dev)
{
    ULONG fifoSize = Dev->FifoDepthWords * 4;
    ULONG txStart;
    ULONG x;

    if (fifoSize < 64 + 256) {
        fifoSize = 64 + 256;    /* nonsense GHWCFG3; keep the reset defaults sane */
    }
    fifoSize -= 4 * 16;
    fifoSize /= 2;
    fifoSize &= ~3u;
    Dwc2Write(Dev, DWC2_GRXFSIZ, fifoSize / 4);
    Dev->FifoRx = fifoSize;
    txStart = fifoSize;

    fifoSize /= 2;
    fifoSize &= ~3u;
    Dwc2Write(Dev, DWC2_GNPTXFSIZ, ((fifoSize / 4) << 16) | (txStart / 4));
    Dev->FifoNpTx = fifoSize;
    txStart += fifoSize;
    Dwc2Write(Dev, DWC2_HPTXFSIZ, ((fifoSize / 4) << 16) | (txStart / 4));
    Dev->FifoPTx = fifoSize;

    for (x = 0; x != Dev->NumChannels; x++) {
        Dwc2Write(Dev, DWC2_HCINTMSK(x), HCINT_DEFAULT_MASK);
    }
    RtlZeroMemory(Dev->Chan, sizeof(Dev->Chan));
    Dev->ActiveRxCh = 0;
    Dwc2Write(Dev, DWC2_HAINTMSK, (1u << Dev->NumChannels) - 1u);

    Dwc2FifoReset(Dev, GRSTCTL_RXFFLSH);
    Dwc2FifoReset(Dev, GRSTCTL_TXFIFO(0x10) | GRSTCTL_TXFFLSH);
}

/* ------------------------------------------------------------------ */
/* small helpers                                                       */
/* ------------------------------------------------------------------ */

static VOID
Dwc2WriteMask(_In_ PDWC2_DEVICE Dev)
{
    Dwc2Write(Dev, DWC2_GINTMSK, Dev->IrqMask);
}

VOID
Dwc2HcdEnableSof(_In_ PDWC2_DEVICE Dev)
{
    Dev->NeedSof = TRUE;
    if ((Dev->IrqMask & GINT_SOF) != 0) {
        return;
    }
    Dev->IrqMask |= GINT_SOF;
    Dwc2WriteMask(Dev);
}

VOID
Dwc2CommonRxAck(_In_ PDWC2_DEVICE Dev)
{
    /* enable RX FIFO level interrupt */
    Dev->IrqMask |= GINT_RXFLVL;
    Dwc2WriteMask(Dev);

    if (Dev->CurrentRxBytes != 0) {
        /* need to dump remaining data */
        ULONG words = Dev->CurrentRxBytes / 4;

        while (words != 0) {
            ULONG n = words > ARRAYSIZE(Dev->Bounce) ? ARRAYSIZE(Dev->Bounce) : words;

            READ_REGISTER_BUFFER_ULONG((volatile ULONG *)(Dev->Regs + Dev->CurrentRxFifo), Dev->Bounce, n);
            words -= n;
        }
        Dev->CurrentRxBytes = 0;
    }
    Dev->LastRxStatus = 0;
}

static VOID
Dwc2ClearHcint(_In_ PDWC2_DEVICE Dev, _In_ ULONG X)
{
    ULONG hcint = Dwc2Read(Dev, DWC2_HCINT(X));

    Dwc2Write(Dev, DWC2_HCINT(X), hcint);
    Dev->Chan[X].HcInt = 0;
}

static BOOLEAN
Dwc2CheckTxFifoEmpty(_In_ PDWC2_DEVICE Dev)
{
    /* [port] isochronous (periodic FIFO) is not used yet */
    if (!(Dwc2Read(Dev, DWC2_GINTSTS) & GINT_NPTXFEMP)) {
        if (!(Dev->IrqMask & GINT_NPTXFEMP)) {
            Dev->IrqMask |= GINT_NPTXFEMP;
            Dwc2WriteMask(Dev);
        }
        InterlockedIncrement(&Dev->Cnt.FifoBusy);
        return TRUE;    /* busy */
    }
    return FALSE;
}

/* [port] one channel per TD (no HS high-bandwidth multi-channel). */
BOOLEAN
Dwc2ChannelAlloc(_In_ PDWC2_DEVICE Dev, _Inout_ PDWC2_TD Td, _In_ BOOLEAN IsOut)
{
    ULONG x;

    if (Td->Channel != DWC2_NO_CHANNEL) {
        return FALSE;   /* already allocated */
    }
    if (IsOut && Dwc2CheckTxFifoEmpty(Dev)) {
        return TRUE;
    }
    for (x = 0; x != Dev->NumChannels; x++) {
        if (Dev->Chan[x].Allocated || Dev->Chan[x].WaitHalted) {
            continue;
        }
        Td->Channel = (UCHAR)x;
        Dev->Chan[x].Allocated = TRUE;
        Dev->Chan[x].WaitHalted = TRUE;
        Dev->Chan[x].Uses++;
        Dwc2ClearHcint(Dev, x);
        Dev->ActiveRxCh |= (1u << x);
        return FALSE;
    }
    InterlockedIncrement(&Dev->Cnt.ChannelBusy);
    Dwc2HcdEnableSof(Dev);
    return TRUE;    /* busy - not enough channels */
}

VOID
Dwc2ChannelFree(_In_ PDWC2_DEVICE Dev, _Inout_ PDWC2_TD Td)
{
    ULONG hcchar;
    ULONG x;

    if (Td->Channel == DWC2_NO_CHANNEL) {
        return;
    }
    x = Td->Channel;
    Td->Channel = DWC2_NO_CHANNEL;

    /*
     * Programmed host channels must be allowed to run until complete,
     * else the host channel stops functioning.
     */
    Dev->Chan[x].Allocated = FALSE;

    if (Dev->LastRxStatus != 0 && GRXSTS_CHNUM(Dev->LastRxStatus) == x) {
        Dwc2CommonRxAck(Dev);
    }
    Dev->ActiveRxCh &= ~(1u << x);

    if (!Dev->Chan[x].WaitHalted) {
        return;
    }
    hcchar = Dwc2Read(Dev, DWC2_HCCHAR(x));
    if (hcchar & HCCHAR_CHENA) {
        Dwc2Write(Dev, DWC2_HCCHAR(x), hcchar | HCCHAR_CHDIS);
        /* don't write HCCHAR until the channel is halted */
    } else {
        Dev->Chan[x].WaitHalted = FALSE;
    }
}

static VOID
Dwc2DumpRx(_In_ PDWC2_DEVICE Dev, _In_ PDWC2_TD Td)
{
    if (Dev->LastRxStatus == 0 || Td->Channel == DWC2_NO_CHANNEL) {
        return;
    }
    if (Td->Channel == GRXSTS_CHNUM(Dev->LastRxStatus)) {
        Dwc2CommonRxAck(Dev);
    }
}

VOID
Dwc2StartChannel(_In_ PDWC2_DEVICE Dev, _In_ ULONG Ch, _In_ ULONG Hctsiz, _In_ ULONG Hcsplt, _In_ ULONG Hcchar)
{
    Dwc2Write(Dev, DWC2_HCTSIZ(Ch), Hctsiz);
    Dwc2Write(Dev, DWC2_HCSPLT(Ch), Hcsplt);
    Dev->Chan[Ch].LastHcChar = Hcchar;
    Dev->Chan[Ch].LastHcSplt = Hcsplt;
    if (Hcsplt & HCSPLT_SPLTENA) {
        if (Hcsplt & HCSPLT_COMPSPLT) {
            InterlockedIncrement(&Dev->Cnt.Csplit);
        } else {
            InterlockedIncrement(&Dev->Cnt.Ssplit);
        }
    }
    Dwc2Tr(Dev, TrChanStart, Ch, Hcchar, Hctsiz);
    /* must enable the channel before writing data to the FIFO */
    Dwc2Write(Dev, DWC2_HCCHAR(Ch), Hcchar);
}

/* Accumulated interrupt bits of the TD's channel and the common error logic. */
typedef enum { Dwc2HcContinue, Dwc2HcComplete } DWC2_HC_RESULT;

static DWC2_HC_RESULT
Dwc2TdCheckErrors(_In_ PDWC2_DEVICE Dev, _Inout_ PDWC2_TD Td, _In_ ULONG HcInt)
{
    if (HcInt & (HCINT_RETRY | HCINT_ACK | HCINT_NYET)) {
        /* give success bits priority over failure bits */
    } else if (HcInt & HCINT_STALL) {
        Td->ErrorStall = TRUE;
        Td->ErrorAny = TRUE;
        return Dwc2HcComplete;
    } else if (HcInt & HCINT_ERRORS) {
        Td->ErrCnt++;
        if (Td->HcSplt != 0 || Td->ErrCnt >= 3) {
            if (Td->EpType != DWC2_EP_ISOCH) {
                Td->ErrorAny = TRUE;
                return Dwc2HcComplete;
            }
        }
    }
    if (HcInt & (HCINT_ERRORS | HCINT_RETRY | HCINT_ACK | HCINT_NYET)) {
        if (!(HcInt & HCINT_ERRORS)) {
            Td->ErrCnt = 0;
        }
    }
    UNREFERENCED_PARAMETER(Dev);
    return Dwc2HcContinue;
}

/* ------------------------------------------------------------------ */
/* SETUP stage (dwc_otg_host_setup_tx)                                 */
/* ------------------------------------------------------------------ */

static BOOLEAN
Dwc2TdSetupTx(_Inout_ PDWC2_DEVICE Dev, _Inout_ PDWC2_TD Td)
{
    ULONG hcint;
    ULONG hcchar;
    UCHAR delta;

    Dwc2DumpRx(Dev, Td);

    if (Td->Channel != DWC2_NO_CHANNEL) {
        hcint = Dev->Chan[Td->Channel].HcInt;
        if (Dwc2TdCheckErrors(Dev, Td, hcint) == Dwc2HcComplete) {
            goto complete;
        }
    } else {
        hcint = 0;
    }

    switch (Td->State) {
    case DWC2_ST_START:
        goto send_pkt;

    case DWC2_ST_WAIT_ANE:
        if (hcint & (HCINT_RETRY | HCINT_ERRORS)) {
            Td->DidNak = TRUE;
            Td->TtScheduled = FALSE;
            goto send_pkt;
        } else if (hcint & (HCINT_ACK | HCINT_NYET)) {
            Td->Offset += Td->TxBytes;
            Td->Remainder -= Td->TxBytes;
            Td->Toggle = TRUE;
            Td->TtScheduled = FALSE;
            goto complete;
        }
        break;

    case DWC2_ST_WAIT_S_ANE:
        if (hcint & (HCINT_RETRY | HCINT_ERRORS)) {
            Td->DidNak = TRUE;
            Td->TtScheduled = FALSE;
            goto send_pkt;
        } else if (hcint & (HCINT_ACK | HCINT_NYET)) {
            goto send_cpkt;
        }
        break;

    case DWC2_ST_WAIT_C_ANE:
        if (hcint & HCINT_NYET) {
            InterlockedIncrement(&Dev->Cnt.CsplitNyet);
            goto send_cpkt;
        } else if (hcint & (HCINT_RETRY | HCINT_ERRORS)) {
            Td->DidNak = TRUE;
            Td->TtScheduled = FALSE;
            goto send_pkt;
        } else if (hcint & HCINT_ACK) {
            Td->Offset += Td->TxBytes;
            Td->Remainder -= Td->TxBytes;
            Td->Toggle = TRUE;
            goto complete;
        }
        break;

    case DWC2_ST_WAIT_C_PKT:
        goto send_cpkt;

    default:
        break;
    }
    goto busy;

send_pkt:
    Dwc2ChannelFree(Dev, Td);

    if (Td->Remainder != 8) {
        Td->ErrorAny = TRUE;
        goto complete;
    }
    if (Td->HcSplt != 0) {
        delta = (UCHAR)(Td->TtStartSlot - Dev->LastFrameNum - 1);
        if (!Td->TtScheduled || delta < DWC2_TT_SLOT_MAX) {
            Td->State = DWC2_ST_START;
            goto busy;
        }
        delta = (UCHAR)(Dev->LastFrameNum - Td->TtStartSlot);
        if (delta > 5) {
            /* missed it */
            InterlockedIncrement(&Dev->Cnt.SplitMissed);
            Td->TtScheduled = FALSE;
            Td->State = DWC2_ST_START;
            goto busy;
        }
    }
    if (Dwc2ChannelAlloc(Dev, Td, TRUE)) {
        Td->State = DWC2_ST_START;
        goto busy;
    }
    if (Td->HcSplt != 0) {
        Td->HcSplt &= ~HCSPLT_COMPSPLT;
        Td->State = DWC2_ST_WAIT_S_ANE;
    } else {
        Td->State = DWC2_ST_WAIT_ANE;
    }
    hcchar = Td->HcChar;
    hcchar &= ~(HCCHAR_EPDIR_IN | HCCHAR_EPTYPE_MASK);
    hcchar |= (ULONG)DWC2_EP_CONTROL << HCCHAR_EPTYPE_SHIFT;
    Dwc2StartChannel(Dev, Td->Channel,
                     (8u << HCTSIZ_XFERSIZE_SHIFT) | (1u << HCTSIZ_PKTCNT_SHIFT) |
                     (HCTSIZ_PID_SETUP << HCTSIZ_PID_SHIFT),
                     Td->HcSplt, hcchar);
    Dwc2WriteFifo(Dev, Td->Buf, DWC2_DFIFO(Td->Channel), 8);
    /* wait until next slot before trying complete split */
    Td->TtCompleteSlot = (UCHAR)(Dev->LastFrameNum + 1);
    Td->TxBytes = 8;
    goto busy;

send_cpkt:
    Dwc2ChannelFree(Dev, Td);

    delta = (UCHAR)(Td->TtCompleteSlot - Dev->LastFrameNum - 1);
    if (!Td->TtScheduled || delta < DWC2_TT_SLOT_MAX) {
        Td->State = DWC2_ST_WAIT_C_PKT;
        goto busy;
    }
    delta = (UCHAR)(Dev->LastFrameNum - Td->TtStartSlot);
    if (delta > DWC2_TT_SLOT_MAX) {
        /* we missed the service interval */
        InterlockedIncrement(&Dev->Cnt.SplitMissed);
        Dwc2Tr(Dev, TrSplitMiss, Td->State, Dev->LastFrameNum, Td->TtStartSlot);
        Td->ErrorAny = TRUE;
        goto complete;
    }
    if (Dwc2ChannelAlloc(Dev, Td, FALSE)) {
        Td->State = DWC2_ST_WAIT_C_PKT;
        goto busy;
    }
    Td->TtCompleteSlot = (UCHAR)(Dev->LastFrameNum + 1);
    Td->HcSplt |= HCSPLT_COMPSPLT;
    Td->State = DWC2_ST_WAIT_C_ANE;
    hcchar = Td->HcChar;
    hcchar &= ~(HCCHAR_EPDIR_IN | HCCHAR_EPTYPE_MASK);
    hcchar |= (ULONG)DWC2_EP_CONTROL << HCCHAR_EPTYPE_SHIFT;
    Dwc2StartChannel(Dev, Td->Channel, HCTSIZ_PID_SETUP << HCTSIZ_PID_SHIFT, Td->HcSplt, hcchar);

busy:
    return TRUE;

complete:
    Dwc2ChannelFree(Dev, Td);
    return FALSE;
}

/* ------------------------------------------------------------------ */
/* rate checks                                                         */
/* ------------------------------------------------------------------ */

static BOOLEAN
Dwc2RateCheckInterrupt(_In_ PDWC2_DEVICE Dev, _Inout_ PDWC2_TD Td)
{
    UCHAR delta = (UCHAR)(Dev->TmrVal - Td->TmrVal);

    if (delta >= 128) {
        return TRUE;    /* busy */
    }
    Td->TmrVal = (UCHAR)(Dev->TmrVal + Td->TmrRes);
    if (Td->SetToggle) {
        Td->SetToggle = FALSE;
        Td->Toggle = TRUE;
    }
    return FALSE;
}

static BOOLEAN
Dwc2RateCheck(_In_ PDWC2_DEVICE Dev, _Inout_ PDWC2_TD Td)
{
    UCHAR frameNum = (UCHAR)Dev->LastFrameNum;

    if (Td->EpType == DWC2_EP_INTERRUPT) {
        if (!Td->TtScheduled) {
            return TRUE;
        }
        Td->TtScheduled = FALSE;
        return FALSE;
    } else if (Td->DidNak) {
        /* check if we should pause sending queries for 125us */
        if (Td->TmrRes == frameNum) {
            Dwc2HcdEnableSof(Dev);
            return TRUE;
        }
        /* [port] back-off: after a NAK streak retry once per frame */
        if (Td->NakStreak >= DWC2_NAK_BACKOFF && (UCHAR)(frameNum - Td->TmrRes) < 8) {
            Dwc2HcdEnableSof(Dev);
            return TRUE;
        }
    } else if (Td->SetToggle) {
        Td->SetToggle = FALSE;
        Td->Toggle = TRUE;
    }
    /* query for data one more time */
    Td->TmrRes = frameNum;
    Td->DidNak = FALSE;
    return FALSE;
}

/* ------------------------------------------------------------------ */
/* IN data (dwc_otg_host_data_rx)                                      */
/* ------------------------------------------------------------------ */

/* Returns TRUE if the TD is complete (error). */
static BOOLEAN
Dwc2TdDataRxSub(_In_ PDWC2_DEVICE Dev, _Inout_ PDWC2_TD Td, _In_ ULONG Channel)
{
    ULONG count;

    if (Dev->LastRxStatus == 0 || Channel == DWC2_NO_CHANNEL ||
        GRXSTS_CHNUM(Dev->LastRxStatus) != Channel) {
        return FALSE;
    }
    switch (Dev->LastRxStatus & GRXSTS_PKTSTS_MASK) {
    case GRXSTS_PKTSTS_IN_DATA:
        if (Dev->Chan[Channel].HcInt & HCINT_SOFTWARE_ONLY) {
            /* split interrupt transfers sometimes deliver the data twice */
            break;
        }
        count = GRXSTS_BCNT(Dev->LastRxStatus);
        if (count != Td->Mps) {
            if (count < Td->Mps) {
                Td->ShortPkt = TRUE;
                Td->GotShort = TRUE;
            } else {
                /* invalid USB packet (babble) */
                Td->ErrorAny = TRUE;
                InterlockedIncrement(&Dev->Cnt.RxOverflow);
                Dwc2CommonRxAck(Dev);
                return TRUE;
            }
        }
        Td->Toggle = !Td->Toggle;
        Td->TtScheduled = FALSE;

        if (count > Td->Remainder) {
            /* more data than the buffer holds */
            Td->ErrorAny = TRUE;
            InterlockedIncrement(&Dev->Cnt.RxOverflow);
            Dwc2CommonRxAck(Dev);
            return TRUE;
        }
        Dwc2ReadFifo(Dev, Td->Buf + Td->Offset, count);
        Td->Remainder -= count;
        Td->Offset += count;
        Dev->Chan[Channel].HcInt |= HCINT_SOFTWARE_ONLY;
        break;
    default:
        break;
    }
    Dwc2CommonRxAck(Dev);
    return FALSE;
}

static BOOLEAN
Dwc2TdDataRx(_Inout_ PDWC2_DEVICE Dev, _Inout_ PDWC2_TD Td)
{
    ULONG hcint = 0;
    ULONG hcchar;
    ULONG channel;
    UCHAR delta;

    channel = Td->Channel;
    if (channel != DWC2_NO_CHANNEL) {
        hcint = Dev->Chan[channel].HcInt;
        if (Dwc2TdCheckErrors(Dev, Td, hcint) == Dwc2HcComplete) {
            goto complete;
        }
        /* check channel for data, if any */
        if (Dwc2TdDataRxSub(Dev, Td, channel)) {
            goto complete;
        }
        /* refresh interrupt status */
        hcint |= Dev->Chan[channel].HcInt;
    }

    switch (Td->State) {
    case DWC2_ST_START:
        if (Td->HcSplt != 0) {
            goto receive_spkt;
        }
        goto receive_pkt;

    case DWC2_ST_WAIT_ANE:
        if (hcint & (HCINT_RETRY | HCINT_ERRORS)) {
            if (Td->EpType == DWC2_EP_INTERRUPT) {
                /*
                 * The USB specification does not mandate a particular data
                 * toggle for interrupt transfers; switch it to receive the
                 * packet.
                 */
                if (hcint & HCINT_DATATGLERR) {
                    Td->Toggle = !Td->Toggle;
                    goto receive_pkt;
                }
            }
            Td->DidNak = TRUE;
            if (Td->NakStreak != 0xFF) {
                Td->NakStreak++;
            }
            Td->TtScheduled = FALSE;
            if (Td->HcSplt != 0) {
                goto receive_spkt;
            }
            goto receive_pkt;
        } else if (hcint & HCINT_NYET) {
            if (Td->HcSplt != 0) {
                InterlockedIncrement(&Dev->Cnt.CsplitNyet);
                goto receive_pkt;   /* try again */
            }
            /* not a valid token for IN endpoints */
            Td->ErrorAny = TRUE;
            goto complete;
        } else if (hcint & HCINT_ACK) {
            /* wait for data - ACK arrived first */
            if (!(hcint & HCINT_SOFTWARE_ONLY)) {
                goto busy;
            }
            Td->NakStreak = 0;
            if (Td->Remainder == 0 || Td->GotShort) {
                if (Td->ShortPkt) {
                    goto complete;
                }
                /* else need to receive a zero length packet */
            }
            Td->TtScheduled = FALSE;
            Td->DidNak = FALSE;
            if (Td->HcSplt != 0) {
                goto receive_spkt;
            }
            goto receive_pkt;
        }
        break;

    case DWC2_ST_WAIT_S_ANE:
        /* the DWC2 core gives a fake ACK for interrupt and isochronous */
        if (hcint & (HCINT_RETRY | HCINT_ERRORS)) {
            Td->DidNak = TRUE;
            Td->TtScheduled = FALSE;
            goto receive_spkt;
        } else if (hcint & HCINT_NYET) {
            Td->TtScheduled = FALSE;
            goto receive_spkt;
        } else if (hcint & HCINT_ACK) {
            Td->DidNak = FALSE;
            goto receive_pkt;
        }
        break;

    case DWC2_ST_WAIT_C_PKT:
        goto receive_pkt;

    default:
        break;
    }
    goto busy;

receive_pkt:
    Dwc2ChannelFree(Dev, Td);

    if (Td->HcSplt != 0) {
        delta = (UCHAR)(Td->TtCompleteSlot - Dev->LastFrameNum - 1);
        if (!Td->TtScheduled || delta < DWC2_TT_SLOT_MAX) {
            Td->State = DWC2_ST_WAIT_C_PKT;
            goto busy;
        }
        delta = (UCHAR)(Dev->LastFrameNum - Td->TtStartSlot);
        if (delta > DWC2_TT_SLOT_MAX) {
            /* we missed the service interval */
            InterlockedIncrement(&Dev->Cnt.SplitMissed);
            Dwc2Tr(Dev, TrSplitMiss, Td->State, Dev->LastFrameNum, Td->TtStartSlot);
            Td->ErrorAny = TRUE;
            goto complete;
        }
        /* complete split */
        Td->HcSplt |= HCSPLT_COMPSPLT;
    } else if (Dwc2RateCheck(Dev, Td)) {
        Td->State = DWC2_ST_WAIT_C_PKT;
        goto busy;
    }

    if (Dwc2ChannelAlloc(Dev, Td, FALSE)) {
        Td->State = DWC2_ST_WAIT_C_PKT;
        goto busy;
    }
    if (Td->SetToggle) {
        Td->SetToggle = FALSE;
        Td->Toggle = TRUE;
    }
    Td->State = DWC2_ST_WAIT_ANE;

    hcchar = Td->HcChar | HCCHAR_EPDIR_IN;
    hcchar &= ~HCCHAR_ODDFRM;
    Dwc2StartChannel(Dev, Td->Channel,
                     ((ULONG)Td->Mps << HCTSIZ_XFERSIZE_SHIFT) | (1u << HCTSIZ_PKTCNT_SHIFT) |
                     ((Td->Toggle ? HCTSIZ_PID_DATA1 : HCTSIZ_PID_DATA0) << HCTSIZ_PID_SHIFT),
                     Td->HcSplt, hcchar);
    /* wait until next slot before trying complete split */
    Td->TtCompleteSlot = (UCHAR)(Dev->LastFrameNum + 1);
    goto busy;

receive_spkt:
    Dwc2ChannelFree(Dev, Td);

    delta = (UCHAR)(Td->TtStartSlot - Dev->LastFrameNum - 1);
    if (!Td->TtScheduled || delta < DWC2_TT_SLOT_MAX) {
        Td->State = DWC2_ST_START;
        goto busy;
    }
    delta = (UCHAR)(Dev->LastFrameNum - Td->TtStartSlot);
    if (delta > 5) {
        /* missed it */
        InterlockedIncrement(&Dev->Cnt.SplitMissed);
        Td->TtScheduled = FALSE;
        Td->State = DWC2_ST_START;
        goto busy;
    }
    if (Dwc2ChannelAlloc(Dev, Td, FALSE)) {
        Td->State = DWC2_ST_START;
        goto busy;
    }
    Td->HcSplt &= ~HCSPLT_COMPSPLT;
    Td->State = DWC2_ST_WAIT_S_ANE;
    Td->HcChar &= ~HCCHAR_ODDFRM;
    hcchar = Td->HcChar | HCCHAR_EPDIR_IN;
    /* wait until next slot before trying complete split */
    Td->TtCompleteSlot = (UCHAR)(Dev->LastFrameNum + 1);
    Dwc2StartChannel(Dev, Td->Channel, HCTSIZ_PID_DATA0 << HCTSIZ_PID_SHIFT, Td->HcSplt, hcchar);

busy:
    return TRUE;

complete:
    Dwc2ChannelFree(Dev, Td);
    return FALSE;
}

/* ------------------------------------------------------------------ */
/* OUT data (dwc_otg_host_data_tx)                                     */
/* ------------------------------------------------------------------ */

static BOOLEAN
Dwc2TdDataTx(_Inout_ PDWC2_DEVICE Dev, _Inout_ PDWC2_TD Td)
{
    ULONG count, remBytes;
    ULONG hcint;
    ULONG hcchar;
    UCHAR delta;

    Dwc2DumpRx(Dev, Td);

    if (Td->Channel != DWC2_NO_CHANNEL) {
        hcint = Dev->Chan[Td->Channel].HcInt;
        if (Dwc2TdCheckErrors(Dev, Td, hcint) == Dwc2HcComplete) {
            goto complete;
        }
    } else {
        hcint = 0;
    }

    switch (Td->State) {
    case DWC2_ST_START:
        goto send_pkt;

    case DWC2_ST_WAIT_ANE:
        if (hcint & (HCINT_RETRY | HCINT_ERRORS)) {
            Td->DidNak = TRUE;
            Td->TtScheduled = FALSE;
            goto send_pkt;
        } else if (hcint & (HCINT_ACK | HCINT_NYET)) {
            Td->Offset += Td->TxBytes;
            Td->Remainder -= Td->TxBytes;
            Td->Toggle = !Td->Toggle;
            /* check if next response will be a NAK */
            Td->DidNak = (hcint & HCINT_NYET) ? TRUE : FALSE;
            Td->TtScheduled = FALSE;
            if (Td->Remainder == 0) {
                if (Td->ShortPkt) {
                    goto complete;
                }
                /* else we need to transmit a short packet */
            }
            goto send_pkt;
        }
        break;

    case DWC2_ST_WAIT_S_ANE:
        if (hcint & (HCINT_RETRY | HCINT_ERRORS)) {
            Td->DidNak = TRUE;
            Td->TtScheduled = FALSE;
            goto send_pkt;
        } else if (hcint & (HCINT_ACK | HCINT_NYET)) {
            Td->DidNak = FALSE;
            goto send_cpkt;
        }
        break;

    case DWC2_ST_WAIT_C_ANE:
        if (hcint & HCINT_NYET) {
            InterlockedIncrement(&Dev->Cnt.CsplitNyet);
            goto send_cpkt;
        } else if (hcint & (HCINT_RETRY | HCINT_ERRORS)) {
            Td->DidNak = TRUE;
            Td->TtScheduled = FALSE;
            goto send_pkt;
        } else if (hcint & HCINT_ACK) {
            Td->Offset += Td->TxBytes;
            Td->Remainder -= Td->TxBytes;
            Td->Toggle = !Td->Toggle;
            Td->DidNak = FALSE;
            Td->TtScheduled = FALSE;
            if (Td->Remainder == 0) {
                if (Td->ShortPkt) {
                    goto complete;
                }
            }
            goto send_pkt;
        }
        break;

    case DWC2_ST_WAIT_C_PKT:
        goto send_cpkt;

    default:
        break;
    }
    goto busy;

send_pkt:
    Dwc2ChannelFree(Dev, Td);

    if (Td->HcSplt != 0) {
        delta = (UCHAR)(Td->TtStartSlot - Dev->LastFrameNum - 1);
        if (!Td->TtScheduled || delta < DWC2_TT_SLOT_MAX) {
            Td->State = DWC2_ST_START;
            goto busy;
        }
        delta = (UCHAR)(Dev->LastFrameNum - Td->TtStartSlot);
        if (delta > 5) {
            /* missed it */
            InterlockedIncrement(&Dev->Cnt.SplitMissed);
            Td->TtScheduled = FALSE;
            Td->State = DWC2_ST_START;
            goto busy;
        }
    } else if (Dwc2RateCheck(Dev, Td)) {
        Td->State = DWC2_ST_START;
        goto busy;
    }

    if (Dwc2ChannelAlloc(Dev, Td, TRUE)) {
        Td->State = DWC2_ST_START;
        goto busy;
    }
    if (Td->SetToggle) {
        Td->SetToggle = FALSE;
        Td->Toggle = TRUE;
    }
    if (Td->HcSplt != 0) {
        Td->HcSplt &= ~HCSPLT_COMPSPLT;
        /* wait for ACK/NAK/ERR from the TT */
        Td->State = DWC2_ST_WAIT_S_ANE;
    } else {
        /* wait for ACK/NAK/STALL from the device */
        Td->State = DWC2_ST_WAIT_ANE;
    }

    /* send one packet at a time */
    count = Td->Mps;
    remBytes = Td->Remainder;
    if (remBytes < count) {
        /* we have a short packet */
        Td->ShortPkt = TRUE;
        count = remBytes;
    }
    hcchar = Td->HcChar;
    hcchar &= ~(HCCHAR_EPDIR_IN | HCCHAR_ODDFRM);
    Dwc2StartChannel(Dev, Td->Channel,
                     (count << HCTSIZ_XFERSIZE_SHIFT) | (1u << HCTSIZ_PKTCNT_SHIFT) |
                     ((Td->Toggle ? HCTSIZ_PID_DATA1 : HCTSIZ_PID_DATA0) << HCTSIZ_PID_SHIFT),
                     Td->HcSplt, hcchar);
    if (count != 0) {
        Dwc2WriteFifo(Dev, Td->Buf + Td->Offset, DWC2_DFIFO(Td->Channel), count);
    }
    Td->TxBytes = count;
    goto busy;

send_cpkt:
    Dwc2ChannelFree(Dev, Td);

    delta = (UCHAR)(Td->TtCompleteSlot - Dev->LastFrameNum - 1);
    if (!Td->TtScheduled || delta < DWC2_TT_SLOT_MAX) {
        Td->State = DWC2_ST_WAIT_C_PKT;
        goto busy;
    }
    delta = (UCHAR)(Dev->LastFrameNum - Td->TtStartSlot);
    if (delta > DWC2_TT_SLOT_MAX) {
        /* we missed the service interval */
        InterlockedIncrement(&Dev->Cnt.SplitMissed);
        Dwc2Tr(Dev, TrSplitMiss, Td->State, Dev->LastFrameNum, Td->TtStartSlot);
        Td->ErrorAny = TRUE;
        goto complete;
    }
    if (Dwc2ChannelAlloc(Dev, Td, FALSE)) {
        Td->State = DWC2_ST_WAIT_C_PKT;
        goto busy;
    }
    Td->HcSplt |= HCSPLT_COMPSPLT;
    Td->State = DWC2_ST_WAIT_C_ANE;
    hcchar = Td->HcChar;
    hcchar &= ~(HCCHAR_EPDIR_IN | HCCHAR_ODDFRM);
    Dwc2StartChannel(Dev, Td->Channel, HCTSIZ_PID_DATA0 << HCTSIZ_PID_SHIFT, Td->HcSplt, hcchar);
    /* wait until next slot before trying complete split */
    Td->TtCompleteSlot = (UCHAR)(Dev->LastFrameNum + 1);

busy:
    return TRUE;

complete:
    Dwc2ChannelFree(Dev, Td);
    return FALSE;
}

/* ------------------------------------------------------------------ */
/* transfer setup (host part of dwc_otg_setup_standard_chain)          */
/* ------------------------------------------------------------------ */

static VOID
Dwc2TdInit(_Out_ PDWC2_TD Td, _In_ PDWC2_TD_FN Func, _In_opt_ PUCHAR Buf, _In_ ULONG Len, _In_ BOOLEAN AltNext)
{
    RtlZeroMemory(Td, sizeof(*Td));
    Td->Func = Func;
    Td->Buf = Buf;
    Td->Remainder = Len;
    Td->ShortPkt = (Len != 0);      /* send/expect a zero length packet only for len 0 */
    Td->AltNext = AltNext;
    Td->Channel = DWC2_NO_CHANNEL;
    Td->State = DWC2_ST_START;
}

/*
 * Builds the TD chain of Xfer (Setup/Length/DataIn/IsControl/Ep must be set)
 * and computes HCCHAR/HCSPLT and the timer fields. Interrupt lock held.
 */
VOID
Dwc2HcdSetupXfer(_In_ PDWC2_DEVICE Dev, _Inout_ PDWC2_XFER Xfer, _In_opt_ PUCHAR Data)
{
    PDWC2_ENDPOINT ep = Xfer->Ep;
    PDWC2_USBDEV ud = ep->UsbDev;
    PUCHAR data = Data;
    ULONG hcchar, hcsplt, ival, i;
    UCHAR epType = ep->Type;
    UCHAR address = Xfer->Internal ? 0 : ud->Address;

    if (Xfer->IsControl) {
        Dwc2TdInit(&Xfer->Td[0], Dwc2TdSetupTx, Xfer->Setup, 8, FALSE);
        i = 1;
        if (Xfer->Length != 0) {
            Dwc2TdInit(&Xfer->Td[i], Xfer->DataIn ? Dwc2TdDataRx : Dwc2TdDataTx, data, Xfer->Length, TRUE);
            Xfer->Td[i].IsDataStage = TRUE;
            i++;
        }
        /* status stage: opposite direction (IN when there is no data), DATA1 */
        Dwc2TdInit(&Xfer->Td[i], (Xfer->Length != 0 && Xfer->DataIn) ? Dwc2TdDataTx : Dwc2TdDataRx,
                   NULL, 0, FALSE);
        Xfer->Td[i].SetToggle = TRUE;
        i++;
        Xfer->NumTd = (UCHAR)i;
    } else {
        Dwc2TdInit(&Xfer->Td[0], Xfer->DataIn ? Dwc2TdDataRx : Dwc2TdDataTx, data, Xfer->Length, FALSE);
        Xfer->Td[0].IsDataStage = TRUE;
        Xfer->NumTd = 1;
    }
    Xfer->Cur = 0;
    Xfer->Td[0].Toggle = Xfer->IsControl ? FALSE : ep->Toggle;

    hcchar = ((ULONG)address << HCCHAR_DEVADDR_SHIFT) |
             ((ULONG)(ep->EpAddress & 0x0F) << HCCHAR_EPNUM_SHIFT) |
             ((ULONG)ep->Mps & HCCHAR_MPS_MASK) |
             HCCHAR_CHENA;
    /*
     * The core cannot always meet the timing of an interrupt endpoint's
     * complete split; FreeBSD runs interrupt endpoints as CONTROL type
     * (not BULK: some TTs reject low-speed bulk) and polls them from a
     * software timer instead.
     */
    if (epType == DWC2_EP_INTERRUPT) {
        hcchar |= (ULONG)DWC2_EP_CONTROL << HCCHAR_EPTYPE_SHIFT;
    } else {
        hcchar |= (ULONG)epType << HCCHAR_EPTYPE_SHIFT;
    }
    if (ep->EpAddress & 0x80) {
        hcchar |= HCCHAR_EPDIR_IN;
    }

    hcsplt = 0;
    ival = ep->IntervalMs / DWC2_TIMER_MS;
    if (ival == 0) {
        ival = 1;
    } else if (ival > 127) {
        ival = 127;
    }
    switch (ud->Speed) {
    case UsbLowSpeed:
        hcchar |= HCCHAR_LSPDDEV;
        __fallthrough;
    case UsbFullSpeed:
        if (ud->UseSplit) {
            hcsplt = HCSPLT_SPLTENA |
                     ((ULONG)ud->TtPort << HCSPLT_PRTADDR_SHIFT) |
                     ((ULONG)ud->TtHubAddress << HCSPLT_HUBADDR_SHIFT);
        }
        break;
    case UsbHighSpeed:
        if (epType == DWC2_EP_INTERRUPT) {
            hcchar |= ((ULONG)(ep->Mult & 3) << HCCHAR_MC_SHIFT);
        }
        break;
    default:
        break;
    }
    if (epType == DWC2_EP_INTERRUPT) {
        Xfer->Td[0].TmrVal = (UCHAR)(Dev->TmrVal + ival);
        Xfer->Td[0].TmrRes = (UCHAR)ival;
    } else {
        Xfer->Td[0].TmrVal = 0;
        Xfer->Td[0].TmrRes = (UCHAR)Dev->LastFrameNum;
    }
    for (i = 0; i != Xfer->NumTd; i++) {
        Xfer->Td[i].HcChar = hcchar;
        Xfer->Td[i].HcSplt = hcsplt;
        Xfer->Td[i].Mps = ep->Mps;
        Xfer->Td[i].EpType = epType;
    }
}

/* ------------------------------------------------------------------ */
/* execution (dwc_otg_xfer_do_fifo) and completion                     */
/* ------------------------------------------------------------------ */

static VOID
Dwc2XferEvaluate(_In_ PDWC2_DEVICE Dev, _Inout_ PDWC2_XFER Xfer)
{
    PDWC2_TD td = &Xfer->Td[Xfer->Cur];
    ULONG i;

    Xfer->Actual = 0;
    for (i = 0; i != Xfer->NumTd; i++) {
        if (Xfer->Td[i].IsDataStage) {
            Xfer->Actual = Xfer->Td[i].Offset;
        }
    }
    /* store the last data toggle */
    if (!Xfer->IsControl) {
        Xfer->Ep->Toggle = td->Toggle;
    }
    if (td->ErrorAny) {
        if (td->ErrorStall) {
            InterlockedIncrement(&Dev->Cnt.XferStall);
            Dwc2XferFinishLocked(Dev, Xfer, STATUS_UNSUCCESSFUL, USBD_STATUS_STALL_PID);
        } else {
            InterlockedIncrement(&Dev->Cnt.XferError);
            if (td->Channel != DWC2_NO_CHANNEL) {
                Dev->LastErrorHcInt = Dev->Chan[td->Channel].HcInt;
            }
            Dev->LastErrorHcChar = td->HcChar;
            Dev->LastErrorHcSplt = td->HcSplt;
            Dwc2XferFinishLocked(Dev, Xfer, STATUS_UNSUCCESSFUL, USBD_STATUS_XACT_ERROR);
        }
    } else {
        InterlockedIncrement(&Dev->Cnt.XferOk);
        Dwc2XferFinishLocked(Dev, Xfer, STATUS_SUCCESS, USBD_STATUS_SUCCESS);
    }
}

static VOID
Dwc2XferDoFifo(_In_ PDWC2_DEVICE Dev, _Inout_ PDWC2_XFER Xfer)
{
    PDWC2_TD td;
    PDWC2_TD next;

    for (;;) {
        td = &Xfer->Td[Xfer->Cur];
        if (td->Func(Dev, td)) {
            return;     /* operation in progress */
        }
        if (Xfer->Cur + 1u >= Xfer->NumTd || td->ErrorAny) {
            break;
        }
        if (td->Remainder > 0 && !td->AltNext) {
            break;      /* short transfer */
        }
        /* next TD inherits toggle and timer state */
        next = &Xfer->Td[Xfer->Cur + 1];
        next->Toggle = td->Toggle;
        next->TmrRes = td->TmrRes;
        next->TmrVal = td->TmrVal;
        Xfer->Cur++;
    }
    Dwc2XferEvaluate(Dev, Xfer);
}

/* Stop a transfer that is on the active list: release its channel. */
VOID
Dwc2HcdStopXfer(_In_ PDWC2_DEVICE Dev, _Inout_ PDWC2_XFER Xfer)
{
    if (Xfer->Cur < Xfer->NumTd) {
        Dwc2ChannelFree(Dev, &Xfer->Td[Xfer->Cur]);
    }
}

/* Halt every channel (controller reset / D0Exit). */
VOID
Dwc2HcdHaltAll(_In_ PDWC2_DEVICE Dev)
{
    ULONG x, hcchar;

    for (x = 0; x != Dev->NumChannels; x++) {
        hcchar = Dwc2Read(Dev, DWC2_HCCHAR(x));
        if (hcchar & HCCHAR_CHENA) {
            Dwc2Write(Dev, DWC2_HCCHAR(x), hcchar | HCCHAR_CHDIS);
        }
        Dev->Chan[x].Allocated = FALSE;
    }
    Dev->ActiveRxCh = 0;
}

/* ------------------------------------------------------------------ */
/* schedule (dwc_otg_update_host_transfer_schedule_locked)             */
/* ------------------------------------------------------------------ */

static PDWC2_TD
Dwc2CurTd(_In_ PDWC2_XFER Xfer)
{
    return (Xfer->Cur < Xfer->NumTd) ? &Xfer->Td[Xfer->Cur] : NULL;
}

/*
 * [port] FreeBSD reorders its interrupt queue so TT transfers run first; here
 * the active list is not reordered: Dwc2HcdPoll runs it in two passes
 * (split transfers first). Isochronous is not supported yet.
 */
static VOID
Dwc2UpdateSchedule(_In_ PDWC2_DEVICE Dev)
{
    PLIST_ENTRY e;
    PDWC2_XFER xfer;
    PDWC2_TD td;
    USHORT temp;

    temp = (USHORT)(Dwc2Read(Dev, DWC2_HFNUM) & DWC2_FRAME_MASK);
    if (Dev->LastFrameNum == temp) {
        return;
    }
    Dev->LastFrameNum = temp;

    if ((temp & 7) == 0) {
        for (e = Dev->ActiveList.Flink; e != &Dev->ActiveList; e = e->Flink) {
            xfer = CONTAINING_RECORD(e, DWC2_XFER, Link);
            td = Dwc2CurTd(xfer);
            if (td == NULL || td->EpType != DWC2_EP_INTERRUPT) {
                continue;
            }
            if (td->TtScheduled) {
                Dev->NeedSof = TRUE;
                continue;
            }
            if (Dwc2RateCheckInterrupt(Dev, td)) {
                continue;
            }
            if (td->HcSplt == 0) {
                Dev->NeedSof = TRUE;
                td->TtScheduled = TRUE;
                continue;
            }
            /* start ASAP */
            td->TtStartSlot = (UCHAR)temp;
            Dev->NeedSof = TRUE;
            td->TtScheduled = TRUE;
        }
        for (e = Dev->ActiveList.Flink; e != &Dev->ActiveList; e = e->Flink) {
            xfer = CONTAINING_RECORD(e, DWC2_XFER, Link);
            td = Dwc2CurTd(xfer);
            if (td == NULL || td->EpType != DWC2_EP_CONTROL) {
                continue;
            }
            Dev->NeedSof = TRUE;
            if (td->HcSplt == 0 || td->TtScheduled) {
                continue;
            }
            td->TtStartSlot = (UCHAR)temp;
            td->TtScheduled = TRUE;
        }
    }
    if ((temp & 7) < 6) {
        for (e = Dev->ActiveList.Flink; e != &Dev->ActiveList; e = e->Flink) {
            xfer = CONTAINING_RECORD(e, DWC2_XFER, Link);
            td = Dwc2CurTd(xfer);
            if (td == NULL || td->EpType != DWC2_EP_BULK) {
                continue;
            }
            Dev->NeedSof = TRUE;
            if (td->HcSplt == 0 || td->TtScheduled) {
                continue;
            }
            td->TtStartSlot = (UCHAR)temp;
            td->TtScheduled = TRUE;
        }
    }

    if ((temp & 7) == 0) {
        /* update the SOF interrupt mask */
        if (Dev->IrqMask & GINT_SOF) {
            if (!Dev->NeedSof) {
                Dev->IrqMask &= ~GINT_SOF;
                Dwc2WriteMask(Dev);
            }
        } else if (Dev->NeedSof) {
            Dev->IrqMask |= GINT_SOF;
            Dwc2WriteMask(Dev);
        }
        Dev->NeedSof = FALSE;
    }
}

static VOID
Dwc2RunActive(_In_ PDWC2_DEVICE Dev)
{
    PLIST_ENTRY e, next;
    PDWC2_XFER xfer;
    ULONG pass;

    for (pass = 0; pass != 2; pass++) {
        for (e = Dev->ActiveList.Flink; e != &Dev->ActiveList; e = next) {
            next = e->Flink;    /* the transfer may move to the done list */
            xfer = CONTAINING_RECORD(e, DWC2_XFER, Link);
            if (xfer->Cur >= xfer->NumTd) {
                continue;
            }
            if ((pass == 0) != (xfer->Td[xfer->Cur].HcSplt != 0)) {
                continue;
            }
            Dwc2XferDoFifo(Dev, xfer);
        }
    }
}

static VOID
Dwc2CountHcint(_In_ PDWC2_DEVICE Dev, _In_ ULONG HcInt)
{
    if (HcInt & HCINT_NAK) InterlockedIncrement(&Dev->Cnt.Nak);
    if (HcInt & HCINT_ACK) InterlockedIncrement(&Dev->Cnt.Ack);
    if (HcInt & HCINT_NYET) InterlockedIncrement(&Dev->Cnt.Nyet);
    if (HcInt & HCINT_STALL) InterlockedIncrement(&Dev->Cnt.Stall);
    if (HcInt & HCINT_XACTERR) InterlockedIncrement(&Dev->Cnt.XactErr);
    if (HcInt & HCINT_BBLERR) InterlockedIncrement(&Dev->Cnt.BblErr);
    if (HcInt & HCINT_FRMOVRUN) InterlockedIncrement(&Dev->Cnt.FrmOvrun);
    if (HcInt & HCINT_DATATGLERR) InterlockedIncrement(&Dev->Cnt.DataTglErr);
    if (HcInt & HCINT_CHHLTD) InterlockedIncrement(&Dev->Cnt.ChHltd);
    if (HcInt & HCINT_AHBERR) InterlockedIncrement(&Dev->Cnt.AhbErr);
}

/* dwc_otg_interrupt_poll_locked (host mode). */
VOID
Dwc2HcdPoll(_In_ PDWC2_DEVICE Dev)
{
    ULONG count = 0;
    ULONG temp, haint, x;
    BOOLEAN gotRxStatus;

    Dwc2UpdateSchedule(Dev);

repeat:
    if (++count == 16) {
        return;     /* give other interrupts a chance */
    }

    haint = Dwc2Read(Dev, DWC2_HAINT);
    for (x = 0; x != Dev->NumChannels && haint != 0; x++) {
        if (!(haint & (1u << x))) {
            continue;
        }
        temp = Dwc2Read(Dev, DWC2_HCINT(x));
        Dwc2Write(Dev, DWC2_HCINT(x), temp);
        temp &= ~HCINT_SOFTWARE_ONLY;
        Dev->Chan[x].HcInt |= temp;
        Dev->Chan[x].LastHcInt = temp;
        Dev->LastHcIntAny = temp;
        Dwc2CountHcint(Dev, temp);
        Dwc2Tr(Dev, TrChanInt, x, temp, Dev->Chan[x].LastHcChar);
        /*
         * [port] An OUT channel that was disabled while NAKing reports its
         * halt only through CHHLTD (IN channels also get a "halted" RX
         * status). Without this the channel would stay reserved.
         */
        if ((temp & HCINT_CHHLTD) && !Dev->Chan[x].Allocated &&
            !(Dev->Chan[x].LastHcChar & HCCHAR_EPDIR_IN)) {
            Dev->Chan[x].WaitHalted = FALSE;
        }
        haint &= ~(1u << x);
    }

    if (Dev->LastRxStatus == 0) {
        temp = Dwc2Read(Dev, DWC2_GINTSTS);
        if (temp & GINT_RXFLVL) {
            Dev->LastRxStatus = Dwc2Read(Dev, DWC2_GRXSTSP);
            Dwc2Tr(Dev, TrRxStatus, 0, Dev->LastRxStatus, 0);
        }
        if (Dev->LastRxStatus != 0) {
            ULONG ch;

            temp = Dev->LastRxStatus & GRXSTS_PKTSTS_MASK;
            if (temp != GRXSTS_PKTSTS_IN_DATA) {
                /* non-data messages are skipped; note channel halts */
                if (temp == GRXSTS_PKTSTS_HALTED) {
                    ch = GRXSTS_CHNUM(Dev->LastRxStatus);
                    /* [port] a late halt of a previous use must not touch a reallocated channel */
                    if (!Dev->Chan[ch].Allocated) {
                        Dev->Chan[ch].WaitHalted = FALSE;
                    }
                }
                Dev->CurrentRxBytes = 0;
                Dev->CurrentRxFifo = 0;
                Dwc2CommonRxAck(Dev);
                goto repeat;
            }
            temp = GRXSTS_BCNT(Dev->LastRxStatus);
            ch = GRXSTS_CHNUM(Dev->LastRxStatus);
            Dev->CurrentRxBytes = (temp + 3) & ~3u;
            Dev->CurrentRxFifo = DWC2_DFIFO(ch);
            /* check if we should dump the data */
            if (!(Dev->ActiveRxCh & (1u << ch))) {
                Dwc2CommonRxAck(Dev);
                goto repeat;
            }
            gotRxStatus = TRUE;
        } else {
            gotRxStatus = FALSE;
        }
    } else {
        x = GRXSTS_CHNUM(Dev->LastRxStatus);
        if (!(Dev->ActiveRxCh & (1u << x))) {
            Dwc2CommonRxAck(Dev);
            goto repeat;
        }
        gotRxStatus = TRUE;
    }

    /* execute the transfers: isochronous first (iso.c), then the active list */
    Dwc2IsoRun(Dev);
    Dwc2RunActive(Dev);

    if (gotRxStatus) {
        /* check if data was consumed */
        if (Dev->LastRxStatus == 0) {
            goto repeat;
        }
        /* disable RX FIFO level interrupt until the data is consumed */
        Dev->IrqMask &= ~GINT_RXFLVL;
        Dwc2WriteMask(Dev);
    }
}

/* dwc_otg_timer: every DWC2_TIMER_MS. */
VOID
Dwc2HcdTimerTick(_In_ PDWC2_DEVICE Dev)
{
    ULONG x;

    Dev->TmrVal++;
    Dev->Tick10ms++;
    if (!IsListEmpty(&Dev->ActiveList)) {
        Dwc2HcdEnableSof(Dev);
    }
    /* isochronous endpoints keep the SOF interrupt on from Dwc2IsoRun/Dwc2IsoSubmit */
    /*
     * [port] a channel whose halt was never reported (no CHHLTD, no RX
     * status) would be lost for good; release it once it is unallocated
     * and no longer enabled (checked every DWC2_TIMER_MS).
     */
    for (x = 0; x != Dev->NumChannels; x++) {
        if (Dev->Chan[x].WaitHalted && !Dev->Chan[x].Allocated &&
            !(Dwc2Read(Dev, DWC2_HCCHAR(x)) & HCCHAR_CHENA)) {
            Dev->Chan[x].WaitHalted = FALSE;
        }
    }
}
