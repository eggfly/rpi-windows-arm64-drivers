/* SPDX-License-Identifier: MIT */
/*
 * dwc2hcd: URB intake, completion and cancellation.
 *
 * Every endpoint has a sequential WDF queue (see usbdevice.c), so at most
 * one URB per endpoint is in flight; it lives in DWC2_ENDPOINT.Xfer. The
 * transfer engine (hcd.c) runs under the WDF interrupt lock and moves
 * finished transfers to Dev->DoneList; Dwc2XferCompleteDone completes the
 * requests at DISPATCH_LEVEL outside the lock.
 *
 * Request ownership (WDF cancel race). Two locks: Dev->CancelLock (a
 * WDFSPINLOCK, DISPATCH_LEVEL) serializes request ownership between the
 * completion path and the cancel routine; the interrupt lock protects the
 * transfer lists. Order: CancelLock, then the interrupt lock, never the
 * other way round. Xfer->Request is the ownership token:
 *  - the request is marked cancelable before the transfer is started;
 *  - Dwc2XferCompleteDone, holding CancelLock, calls
 *    WdfRequestUnmarkCancelable only while Xfer->Request still names the
 *    request. On success it clears the token and completes the request;
 *    on STATUS_CANCELLED it leaves the token for the cancel routine;
 *  - the cancel routine, holding CancelLock and then the interrupt lock,
 *    completes the request only if it finds the token, and clears it.
 * So exactly one side completes, and no WDF call is ever made on a handle
 * the other side may already have completed.
 *
 * Copyright (c) 2026 rpi-windows-arm64-drivers contributors.
 */

#include "dwc2hcd.h"

static EVT_WDF_REQUEST_CANCEL Dwc2EvtXferCancel;

VOID
Dwc2AcquireHw(_In_ PDWC2_DEVICE Dev)
{
    WdfInterruptAcquireLock(Dev->Interrupt);
}

VOID
Dwc2ReleaseHw(_In_ PDWC2_DEVICE Dev)
{
    WdfInterruptReleaseLock(Dev->Interrupt);
}

static PVOID
Dwc2MapBuffer(_In_opt_ PVOID Buffer, _In_opt_ PMDL Mdl)
{
    if (Mdl != NULL) {
        return MmGetSystemAddressForMdlSafe(Mdl, NormalPagePriority | MdlMappingNoExecute);
    }
    return Buffer;
}

/* Interrupt lock held. Takes the transfer off the active list and queues it for completion. */
VOID
Dwc2XferFinishLocked(_In_ PDWC2_DEVICE Dev, _Inout_ PDWC2_XFER Xfer, _In_ NTSTATUS Status,
                     _In_ USBD_STATUS UsbdStatus)
{
    PURB urb = Xfer->Urb;

    if (Xfer->Active) {
        RemoveEntryList(&Xfer->Link);
        Xfer->Active = FALSE;
    }
    Xfer->Status = Status;
    Xfer->UsbdStatus = UsbdStatus;
    if (urb != NULL) {
        urb->UrbHeader.Status = UsbdStatus;
        switch (urb->UrbHeader.Function) {
        case URB_FUNCTION_CONTROL_TRANSFER_EX:
            urb->UrbControlTransferEx.TransferBufferLength = Xfer->Actual;
            break;
        case URB_FUNCTION_CONTROL_TRANSFER:
            urb->UrbControlTransfer.TransferBufferLength = Xfer->Actual;
            break;
        case URB_FUNCTION_BULK_OR_INTERRUPT_TRANSFER:
            urb->UrbBulkOrInterruptTransfer.TransferBufferLength = Xfer->Actual;
            break;
        default:
            break;
        }
    }
    Dev->LastXferInfo = (Xfer->Ep != NULL && Xfer->Ep->UsbDev != NULL ? Xfer->Ep->UsbDev->Address : 0) |
                        ((ULONG)(Xfer->Ep != NULL ? Xfer->Ep->EpAddress : 0) << 8) |
                        ((ULONG)(Xfer->Ep != NULL ? Xfer->Ep->Type : 0) << 16);
    Dev->LastXferUsbd = (ULONG)UsbdStatus;
    Dwc2Tr(Dev, TrXferDone, Xfer->Ep != NULL ? Xfer->Ep->Type : 0, Xfer->Serial, (ULONG)UsbdStatus);
    InsertTailList(&Dev->DoneList, &Xfer->Link);
    Xfer->Done = TRUE;
    Dev->XferComplete = TRUE;
}

/* DISPATCH_LEVEL or below, lock not held. */
VOID
Dwc2XferCompleteDone(_In_ PDWC2_DEVICE Dev)
{
    PLIST_ENTRY e;
    PDWC2_XFER xfer;
    WDFREQUEST request;
    NTSTATUS status;
    BOOLEAN internal;
    PDWC2_USBDEV usbDev;

    if (Dev->Interrupt == NULL) {
        return;
    }
    Dwc2IsoCompleteDone(Dev);   /* isochronous URBs have their own done state (iso.c) */
    for (;;) {
        Dwc2AcquireHw(Dev);
        if (IsListEmpty(&Dev->DoneList)) {
            Dev->XferComplete = FALSE;
            Dwc2ReleaseHw(Dev);
            return;
        }
        e = RemoveHeadList(&Dev->DoneList);
        xfer = CONTAINING_RECORD(e, DWC2_XFER, Link);
        xfer->Done = FALSE;
        request = xfer->Request;
        status = xfer->Status;
        internal = xfer->Internal;
        usbDev = (xfer->Ep != NULL) ? xfer->Ep->UsbDev : NULL;
        Dwc2ReleaseHw(Dev);

        if (internal) {
            if (usbDev != NULL) {
                Dwc2AddressComplete(Dev, usbDev, status);
            }
            continue;
        }
        if (request == NULL) {
            continue;
        }
        {
            BOOLEAN mine = FALSE;

            WdfSpinLockAcquire(Dev->CancelLock);
            if (xfer->Request == request && !xfer->Canceled) {
                if (WdfRequestUnmarkCancelable(request) != STATUS_CANCELLED) {
                    xfer->Request = NULL;   /* claimed: the cancel routine will not run */
                    mine = TRUE;
                }
                /* else: the cancel routine runs (or waits for CancelLock) and completes it */
            }
            WdfSpinLockRelease(Dev->CancelLock);
            if (mine) {
                WdfRequestComplete(request, status);
            }
        }
    }
}

_Use_decl_annotations_
static VOID
Dwc2EvtXferCancel(WDFREQUEST Request)
{
    PDWC2_QUEUE_CONTEXT q = Dwc2GetQueueContext(WdfRequestGetIoQueue(Request));
    PDWC2_ENDPOINT ep = q->Ep;
    PDWC2_DEVICE dev = ep->Dev;
    PDWC2_XFER xfer = &ep->Xfer;
    PURB urb = NULL;
    BOOLEAN mine = FALSE;

    WdfSpinLockAcquire(dev->CancelLock);
    Dwc2AcquireHw(dev);
    if (xfer->Request == Request) {
        if (xfer->Active) {
            if (dev->HwReady) {
                Dwc2HcdStopXfer(dev, xfer);
            }
            RemoveEntryList(&xfer->Link);
            xfer->Active = FALSE;
        } else if (xfer->Done) {
            RemoveEntryList(&xfer->Link);
            xfer->Done = FALSE;
        }
        xfer->Canceled = TRUE;
        xfer->Request = NULL;
        urb = xfer->Urb;
        mine = TRUE;
        Dwc2Tr(dev, TrCancel, 0, xfer->Serial, 0);
    }
    Dwc2ReleaseHw(dev);
    WdfSpinLockRelease(dev->CancelLock);

    if (!mine) {
        /* not reachable by the protocol above; never complete a request we do not own */
        Dwc2Tr(dev, TrError, 1, 0, 0);
        return;
    }
    InterlockedIncrement(&dev->Cnt.XferCancelled);
    if (urb != NULL) {
        urb->UrbHeader.Status = USBD_STATUS_CANCELED;
    }
    WdfRequestComplete(Request, STATUS_CANCELLED);
}

static VOID
Dwc2CompleteUrb(_In_ WDFREQUEST Request, _In_ PURB Urb, _In_ NTSTATUS Status, _In_ USBD_STATUS UsbdStatus)
{
    Urb->UrbHeader.Status = UsbdStatus;
    WdfRequestComplete(Request, Status);
}

_Use_decl_annotations_
VOID
Dwc2EvtEndpointIoInternalDeviceControl(
    WDFQUEUE Queue,
    WDFREQUEST Request,
    size_t OutputBufferLength,
    size_t InputBufferLength,
    ULONG IoControlCode)
{
    PDWC2_ENDPOINT ep = Dwc2GetQueueContext(Queue)->Ep;
    PDWC2_DEVICE dev = ep->Dev;
    PDWC2_XFER xfer = &ep->Xfer;
    WDF_REQUEST_PARAMETERS params;
    PURB urb;
    PUCHAR data = NULL;
    ULONG length = 0, timeoutMs = 0;
    BOOLEAN isControl = FALSE, dataIn = FALSE, canceled;
    const UCHAR *setup = NULL;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);

    if (IoControlCode != IOCTL_INTERNAL_USB_SUBMIT_URB) {
        WdfRequestComplete(Request, STATUS_INVALID_DEVICE_REQUEST);
        return;
    }
    WDF_REQUEST_PARAMETERS_INIT(&params);
    WdfRequestGetParameters(Request, &params);
    urb = (PURB)params.Parameters.Others.Arg1;
    if (urb == NULL) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }
    if (!dev->HwReady || dev->Interrupt == NULL) {
        Dwc2CompleteUrb(Request, urb, STATUS_NO_SUCH_DEVICE, USBD_STATUS_DEVICE_GONE);
        return;
    }

    switch (urb->UrbHeader.Function) {
    case URB_FUNCTION_CONTROL_TRANSFER_EX: {
        struct _URB_CONTROL_TRANSFER_EX *c = &urb->UrbControlTransferEx;

        isControl = TRUE;
        setup = c->SetupPacket;
        length = c->TransferBufferLength;
        data = (PUCHAR)Dwc2MapBuffer(c->TransferBuffer, c->TransferBufferMDL);
        timeoutMs = c->Timeout;
        break;
    }
    case URB_FUNCTION_CONTROL_TRANSFER: {
        struct _URB_CONTROL_TRANSFER *c = &urb->UrbControlTransfer;

        isControl = TRUE;
        setup = c->SetupPacket;
        length = c->TransferBufferLength;
        data = (PUCHAR)Dwc2MapBuffer(c->TransferBuffer, c->TransferBufferMDL);
        break;
    }
    case URB_FUNCTION_BULK_OR_INTERRUPT_TRANSFER: {
        struct _URB_BULK_OR_INTERRUPT_TRANSFER *b = &urb->UrbBulkOrInterruptTransfer;

        length = b->TransferBufferLength;
        data = (PUCHAR)Dwc2MapBuffer(b->TransferBuffer, b->TransferBufferMDL);
        dataIn = (ep->EpAddress & 0x80) != 0;
        break;
    }
    case URB_FUNCTION_ISOCH_TRANSFER:
        /* M6 (iso.c): full-speed non-split endpoints; anything else is refused there */
        Dwc2IsoSubmit(dev, ep, Request, urb);
        return;
    default:
        Dwc2CompleteUrb(Request, urb, STATUS_INVALID_PARAMETER, USBD_STATUS_INVALID_URB_FUNCTION);
        return;
    }

    if (isControl) {
        USHORT wLength = (USHORT)(setup[6] | (setup[7] << 8));

        if (ep->Type != DWC2_EP_CONTROL) {
            Dwc2CompleteUrb(Request, urb, STATUS_INVALID_PARAMETER, USBD_STATUS_INVALID_PIPE_HANDLE);
            return;
        }
        dataIn = (setup[0] & 0x80) != 0;
        if (length > wLength) {
            length = wLength;
        }
        InterlockedIncrement(&dev->Cnt.ControlXfers);
    } else if (ep->Type == DWC2_EP_BULK) {
        InterlockedIncrement(&dev->Cnt.BulkXfers);
    } else if (ep->Type == DWC2_EP_INTERRUPT) {
        InterlockedIncrement(&dev->Cnt.InterruptXfers);
    } else {
        Dwc2CompleteUrb(Request, urb, STATUS_INVALID_PARAMETER, USBD_STATUS_INVALID_PIPE_HANDLE);
        return;
    }
    if (length != 0 && data == NULL) {
        Dwc2CompleteUrb(Request, urb, STATUS_INSUFFICIENT_RESOURCES, USBD_STATUS_INSUFFICIENT_RESOURCES);
        return;
    }
    /* one packet must fit the bounce buffer and the non-periodic TX FIFO */
    if (ep->Mps == 0 || ep->Mps > DWC2_MAX_PACKET_BYTES || ep->Mps > dev->FifoNpTx) {
        Dwc2CompleteUrb(Request, urb, STATUS_INVALID_PARAMETER, USBD_STATUS_INVALID_PARAMETER);
        return;
    }

    /* fill the transfer under the lock: a previous request's cancel routine may still look at it */
    Dwc2AcquireHw(dev);
    xfer->Ep = ep;
    xfer->Request = Request;
    xfer->Urb = urb;
    xfer->Internal = FALSE;
    xfer->IsControl = isControl;
    xfer->DataIn = dataIn;
    xfer->Length = length;
    xfer->Actual = 0;
    xfer->Canceled = FALSE;
    xfer->Active = FALSE;
    xfer->Done = FALSE;
    xfer->Serial = (ULONG)InterlockedIncrement(&dev->Serial);
    if (setup != NULL) {
        RtlCopyMemory(xfer->Setup, setup, 8);
    }
    xfer->DeadlineTick = 0;
    if (timeoutMs != 0) {
        xfer->DeadlineTick = dev->Tick10ms + (timeoutMs + DWC2_TIMER_MS - 1) / DWC2_TIMER_MS + 1;
        if (xfer->DeadlineTick == 0) {
            xfer->DeadlineTick = 1;
        }
    }
    Dwc2ReleaseHw(dev);

    status = WdfRequestMarkCancelableEx(Request, Dwc2EvtXferCancel);
    if (!NT_SUCCESS(status)) {
        /* already canceled: the cancel routine was not set, we complete */
        Dwc2AcquireHw(dev);
        if (xfer->Request == Request) {
            xfer->Request = NULL;
        }
        Dwc2ReleaseHw(dev);
        InterlockedIncrement(&dev->Cnt.XferCancelled);
        Dwc2CompleteUrb(Request, urb, status, USBD_STATUS_CANCELED);
        return;
    }

    Dwc2AcquireHw(dev);
    canceled = (xfer->Request != Request) || xfer->Canceled;
    if (!canceled && !dev->HwReady) {
        /* D0Exit raced with us: fail it through the normal completion path */
        Dwc2XferFinishLocked(dev, xfer, STATUS_NO_SUCH_DEVICE, USBD_STATUS_DEVICE_GONE);
        Dwc2ReleaseHw(dev);
        Dwc2XferCompleteDone(dev);
        return;
    }
    if (!canceled) {
        Dwc2HcdSetupXfer(dev, xfer, data);
        InsertTailList(&dev->ActiveList, &xfer->Link);
        xfer->Active = TRUE;
        InterlockedIncrement(&dev->Cnt.XferStarted);
        Dwc2Tr(dev, TrXferStart, ep->Type, xfer->Serial,
               (ULONG)ep->UsbDev->Address | ((ULONG)ep->EpAddress << 8) | (length << 16));
        Dwc2HcdEnableSof(dev);
    }
    Dwc2ReleaseHw(dev);
}

/* Interrupt lock held: fail transfers whose URB timeout expired. */
VOID
Dwc2XferCheckTimeouts(_In_ PDWC2_DEVICE Dev)
{
    PLIST_ENTRY e, next;
    PDWC2_XFER xfer;

    for (e = Dev->ActiveList.Flink; e != &Dev->ActiveList; e = next) {
        next = e->Flink;
        xfer = CONTAINING_RECORD(e, DWC2_XFER, Link);
        if (xfer->DeadlineTick != 0 && (LONG)(Dev->Tick10ms - xfer->DeadlineTick) >= 0) {
            Dwc2HcdStopXfer(Dev, xfer);
            InterlockedIncrement(&Dev->Cnt.XferTimeout);
            Dwc2Tr(Dev, TrTimeout, 0, xfer->Serial, 0);
            Dwc2XferFinishLocked(Dev, xfer, STATUS_IO_TIMEOUT, USBD_STATUS_TIMEOUT);
        }
    }
}

/* Lock NOT held, IRQL <= DISPATCH_LEVEL: fail everything in flight. */
VOID
Dwc2XferFailAll(_In_ PDWC2_DEVICE Dev, _In_ NTSTATUS Status, _In_ USBD_STATUS UsbdStatus)
{
    PDWC2_XFER xfer;

    if (Dev->Interrupt == NULL) {
        return;
    }
    Dwc2AcquireHw(Dev);
    while (!IsListEmpty(&Dev->ActiveList)) {
        xfer = CONTAINING_RECORD(Dev->ActiveList.Flink, DWC2_XFER, Link);
        if (Dev->HwReady) {
            Dwc2HcdStopXfer(Dev, xfer);
        }
        Dwc2XferFinishLocked(Dev, xfer, Status, UsbdStatus);
    }
    Dwc2ReleaseHw(Dev);
    Dwc2XferCompleteDone(Dev);
    Dwc2IsoFailAll(Dev, Status, UsbdStatus);
}
