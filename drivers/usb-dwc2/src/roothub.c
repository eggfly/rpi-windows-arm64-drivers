/* SPDX-License-Identifier: MIT */
/*
 * dwc2hcd: UCX root hub with one USB 2.0 port backed by HPRT.
 *
 * Port status is derived from HPRT on every GetPortStatus; change bits are
 * kept in software (the ISR acknowledges the hardware change bits at once).
 * Port power, reset, enable/disable and change clearing are implemented;
 * suspend/resume and test modes are not (skeleton, never run on hardware).
 *
 * Copyright (c) 2026 rpi-windows-arm64-drivers contributors.
 */

#include "dwc2hcd.h"

/* USB 2.0 spec 11.24.2: hub class feature selectors and wPortStatus bits. */
#define PORT_CONNECTION         0
#define PORT_ENABLE             1
#define PORT_SUSPEND            2
#define PORT_OVER_CURRENT       3
#define PORT_RESET              4
#define PORT_POWER              8
#define PORT_LOW_SPEED          9
#define C_PORT_CONNECTION       16
#define C_PORT_ENABLE           17
#define C_PORT_SUSPEND          18
#define C_PORT_OVER_CURRENT     19
#define C_PORT_RESET            20
#define PORT_TEST               21
#define PORT_INDICATOR          22

#define PS_CONNECTION           0x0001
#define PS_ENABLE               0x0002
#define PS_SUSPEND              0x0004
#define PS_OVER_CURRENT         0x0008
#define PS_RESET                0x0010
#define PS_POWER                0x0100
#define PS_LOW_SPEED            0x0200
#define PS_HIGH_SPEED           0x0400

#define PC_RESET                0x0010

/* Root port reset: USB 2.0 7.1.7.5 asks for >= 50 ms from a root port. */
#define DWC2_PORT_RESET_MS      60

static EVT_UCX_ROOTHUB_CONTROL_URB Dwc2EvtRhClearHubFeature;
static EVT_UCX_ROOTHUB_CONTROL_URB Dwc2EvtRhClearPortFeature;
static EVT_UCX_ROOTHUB_CONTROL_URB Dwc2EvtRhGetHubStatus;
static EVT_UCX_ROOTHUB_CONTROL_URB Dwc2EvtRhGetPortStatus;
static EVT_UCX_ROOTHUB_CONTROL_URB Dwc2EvtRhSetHubFeature;
static EVT_UCX_ROOTHUB_CONTROL_URB Dwc2EvtRhSetPortFeature;
static EVT_UCX_ROOTHUB_CONTROL_URB Dwc2EvtRhGetPortErrorCount;
static EVT_UCX_ROOTHUB_INTERRUPT_TX Dwc2EvtRhInterruptTx;
static EVT_UCX_ROOTHUB_GET_INFO Dwc2EvtRhGetInfo;
static EVT_UCX_ROOTHUB_GET_20PORT_INFO Dwc2EvtRhGet20PortInfo;
static EVT_UCX_ROOTHUB_GET_30PORT_INFO Dwc2EvtRhGet30PortInfo;
static EVT_WDF_REQUEST_CANCEL Dwc2EvtIntTxCancel;

static PDWC2_DEVICE
Dwc2RhDev(_In_ UCXROOTHUB RootHub)
{
    return Dwc2GetUcxContext(RootHub)->Dev;
}

static PURB
Dwc2RequestUrb(_In_ WDFREQUEST Request)
{
    WDF_REQUEST_PARAMETERS params;

    WDF_REQUEST_PARAMETERS_INIT(&params);
    WdfRequestGetParameters(Request, &params);
    return (PURB)params.Parameters.Others.Arg1;
}

static VOID
Dwc2CompleteUrb(_In_ WDFREQUEST Request, _In_opt_ PURB Urb, _In_ NTSTATUS Status, _In_ USBD_STATUS UsbdStatus)
{
    if (Urb != NULL) {
        Urb->UrbHeader.Status = UsbdStatus;
    }
    WdfRequestComplete(Request, Status);
}

/* Data buffer of a control transfer; TransferBuffer or the MDL mapping. */
static PVOID
Dwc2ControlBuffer(_In_ PURB Urb)
{
    struct _URB_CONTROL_TRANSFER_EX *ct = &Urb->UrbControlTransferEx;

    if (ct->TransferBuffer != NULL) {
        return ct->TransferBuffer;
    }
    if (ct->TransferBufferMDL != NULL) {
        return MmGetSystemAddressForMdlSafe(ct->TransferBufferMDL, NormalPagePriority | MdlMappingNoExecute);
    }
    return NULL;
}

static VOID
Dwc2SetupFields(_In_ PURB Urb, _Out_ PUSHORT Value, _Out_ PUSHORT Index)
{
    const UCHAR *s = Urb->UrbControlTransferEx.SetupPacket;

    *Value = (USHORT)(s[2] | (s[3] << 8));
    *Index = (USHORT)(s[4] | (s[5] << 8));
}

NTSTATUS
Dwc2CreateRootHub(_In_ PDWC2_DEVICE Dev)
{
    UCX_ROOTHUB_CONFIG config;
    WDF_OBJECT_ATTRIBUTES attributes;
    NTSTATUS status;

    UCX_ROOTHUB_CONFIG_INIT(&config,
                            Dwc2EvtRhClearHubFeature,
                            Dwc2EvtRhClearPortFeature,
                            Dwc2EvtRhGetHubStatus,
                            Dwc2EvtRhGetPortStatus,
                            Dwc2EvtRhSetHubFeature,
                            Dwc2EvtRhSetPortFeature,
                            Dwc2EvtRhGetPortErrorCount,
                            Dwc2EvtRhInterruptTx,
                            Dwc2EvtRhGetInfo,
                            Dwc2EvtRhGet20PortInfo,
                            Dwc2EvtRhGet30PortInfo);

    /* Give every root hub request a back pointer, used by the cancel routine. */
    WDF_OBJECT_ATTRIBUTES_SET_CONTEXT_TYPE(&config.WdfRequestAttributes, DWC2_UCX_CONTEXT);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, DWC2_UCX_CONTEXT);
    status = UcxRootHubCreate(Dev->Controller, &config, &attributes, &Dev->RootHub);
    if (!NT_SUCCESS(status)) {
        Dwc2Trace("UcxRootHubCreate failed %08X", status);
        return status;
    }
    Dwc2GetUcxContext(Dev->RootHub)->Dev = Dev;
    return STATUS_SUCCESS;
}

/* ---- information callbacks ---- */

_Use_decl_annotations_
static VOID
Dwc2EvtRhGetInfo(UCXROOTHUB UcxRootHub, WDFREQUEST Request)
{
    PROOTHUB_INFO info = (PROOTHUB_INFO)Dwc2RequestUrb(Request);    /* Arg1 is the struct */

    InterlockedIncrement(&Dwc2RhDev(UcxRootHub)->RootHubRequests);
    if (info == NULL || info->Size < sizeof(ROOTHUB_INFO)) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }
    /* UCX knows only xHCI-shaped controllers; non-xHCI clients report SoftXhci. */
    info->ControllerType = ControllerTypeSoftXhci;
    info->NumberOf20Ports = DWC2_NUM_ROOT_PORTS;
    info->NumberOf30Ports = 0;
    info->MaxU1ExitLatency = 0;
    info->MaxU2ExitLatency = 0;
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

_Use_decl_annotations_
static VOID
Dwc2EvtRhGet20PortInfo(UCXROOTHUB UcxRootHub, WDFREQUEST Request)
{
    PROOTHUB_20PORTS_INFO ports = (PROOTHUB_20PORTS_INFO)Dwc2RequestUrb(Request);
    PROOTHUB_20PORT_INFO port;

    InterlockedIncrement(&Dwc2RhDev(UcxRootHub)->RootHubRequests);
    if (ports == NULL || ports->NumberOfPorts < DWC2_NUM_ROOT_PORTS ||
        ports->PortInfoSize < sizeof(ROOTHUB_20PORT_INFO) || ports->PortInfoArray == NULL ||
        ports->PortInfoArray[0] == NULL) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }
    port = ports->PortInfoArray[0];
    port->PortNumber = 1;
    port->MinorRevision = 0;            /* USB 2.0 */
    port->HubDepth = 1;
    /* On the TypixDeck carrier the port is hard-wired to an on-board hub. */
    port->Removable = TriStateUnknown;
    port->IntegratedHubImplemented = TriStateUnknown;
    port->DebugCapable = TriStateFalse;
    port->ControllerUsb20HardwareLpmFlags.AsUchar = 0;  /* no LPM */
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

_Use_decl_annotations_
static VOID
Dwc2EvtRhGet30PortInfo(UCXROOTHUB UcxRootHub, WDFREQUEST Request)
{
    PROOTHUB_30PORTS_INFO ports = (PROOTHUB_30PORTS_INFO)Dwc2RequestUrb(Request);

    InterlockedIncrement(&Dwc2RhDev(UcxRootHub)->RootHubRequests);
    /* No USB 3 ports; UCX should not ask since NumberOf30Ports == 0. */
    if (ports != NULL) {
        ports->NumberOfPorts = 0;
    }
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

/* ---- hub-level requests ---- */

_Use_decl_annotations_
static VOID
Dwc2EvtRhGetHubStatus(UCXROOTHUB UcxRootHub, WDFREQUEST Request)
{
    PURB urb = Dwc2RequestUrb(Request);
    PULONG buffer;

    InterlockedIncrement(&Dwc2RhDev(UcxRootHub)->RootHubRequests);
    buffer = (PULONG)Dwc2ControlBuffer(urb);
    if (buffer == NULL || urb->UrbControlTransferEx.TransferBufferLength < sizeof(ULONG)) {
        Dwc2CompleteUrb(Request, urb, STATUS_INVALID_PARAMETER, USBD_STATUS_INVALID_PARAMETER);
        return;
    }
    *buffer = 0;    /* local power good, no over-current */
    urb->UrbControlTransferEx.TransferBufferLength = sizeof(ULONG);
    Dwc2CompleteUrb(Request, urb, STATUS_SUCCESS, USBD_STATUS_SUCCESS);
}

_Use_decl_annotations_
static VOID
Dwc2EvtRhSetHubFeature(UCXROOTHUB UcxRootHub, WDFREQUEST Request)
{
    InterlockedIncrement(&Dwc2RhDev(UcxRootHub)->RootHubRequests);
    Dwc2CompleteUrb(Request, Dwc2RequestUrb(Request), STATUS_SUCCESS, USBD_STATUS_SUCCESS);
}

_Use_decl_annotations_
static VOID
Dwc2EvtRhClearHubFeature(UCXROOTHUB UcxRootHub, WDFREQUEST Request)
{
    InterlockedIncrement(&Dwc2RhDev(UcxRootHub)->RootHubRequests);
    Dwc2CompleteUrb(Request, Dwc2RequestUrb(Request), STATUS_SUCCESS, USBD_STATUS_SUCCESS);
}

_Use_decl_annotations_
static VOID
Dwc2EvtRhGetPortErrorCount(UCXROOTHUB UcxRootHub, WDFREQUEST Request)
{
    /* USB 3 only. */
    InterlockedIncrement(&Dwc2RhDev(UcxRootHub)->RootHubRequests);
    Dwc2CompleteUrb(Request, Dwc2RequestUrb(Request), STATUS_NOT_SUPPORTED, USBD_STATUS_STALL_PID);
}

/* ---- port requests ---- */

_Use_decl_annotations_
static VOID
Dwc2EvtRhGetPortStatus(UCXROOTHUB UcxRootHub, WDFREQUEST Request)
{
    PDWC2_DEVICE dev = Dwc2RhDev(UcxRootHub);
    PURB urb = Dwc2RequestUrb(Request);
    USHORT value, index, status = 0, change;
    PUSHORT buffer;
    ULONG hprt;

    InterlockedIncrement(&dev->RootHubRequests);
    Dwc2SetupFields(urb, &value, &index);
    buffer = (PUSHORT)Dwc2ControlBuffer(urb);
    if ((index & 0xFF) != 1 || buffer == NULL ||
        urb->UrbControlTransferEx.TransferBufferLength < 2 * sizeof(USHORT)) {
        Dwc2CompleteUrb(Request, urb, STATUS_INVALID_PARAMETER, USBD_STATUS_STALL_PID);
        return;
    }

    hprt = Dwc2ReadHprtLocked(dev);
    if (hprt & HPRT_PRTCONNSTS) {
        status |= PS_CONNECTION;
        if (dev->DiagStage < Dwc2StagePortConnected) {
            dev->DiagStage = Dwc2StagePortConnected;
        }
    }
    if (hprt & HPRT_PRTENA) {
        status |= PS_ENABLE;
    }
    if (hprt & HPRT_PRTSUSP) {
        status |= PS_SUSPEND;
    }
    if (hprt & HPRT_PRTOVRCURRACT) {
        status |= PS_OVER_CURRENT;
    }
    if (hprt & HPRT_PRTPWR) {
        status |= PS_POWER;
    }
    if ((hprt & HPRT_PRTRST) || dev->PortResetActive) {
        status |= PS_RESET;
    }
    if ((hprt & (HPRT_PRTCONNSTS | HPRT_PRTENA)) == (HPRT_PRTCONNSTS | HPRT_PRTENA)) {
        switch ((hprt & HPRT_PRTSPD_MASK) >> HPRT_PRTSPD_SHIFT) {
        case HPRT_PRTSPD_HIGH:
            status |= PS_HIGH_SPEED;
            break;
        case HPRT_PRTSPD_LOW:
            status |= PS_LOW_SPEED;
            break;
        default:
            break;  /* full speed: neither bit */
        }
    }

    WdfSpinLockAcquire(dev->PortLock);
    change = dev->PortChange;
    WdfSpinLockRelease(dev->PortLock);

    buffer[0] = status;
    buffer[1] = change;
    urb->UrbControlTransferEx.TransferBufferLength = 2 * sizeof(USHORT);
    Dwc2CompleteUrb(Request, urb, STATUS_SUCCESS, USBD_STATUS_SUCCESS);
}

_Use_decl_annotations_
static VOID
Dwc2EvtRhSetPortFeature(UCXROOTHUB UcxRootHub, WDFREQUEST Request)
{
    PDWC2_DEVICE dev = Dwc2RhDev(UcxRootHub);
    PURB urb = Dwc2RequestUrb(Request);
    USHORT feature, index;
    NTSTATUS status = STATUS_SUCCESS;

    InterlockedIncrement(&dev->RootHubRequests);
    Dwc2SetupFields(urb, &feature, &index);
    if ((index & 0xFF) != 1) {
        Dwc2CompleteUrb(Request, urb, STATUS_INVALID_PARAMETER, USBD_STATUS_STALL_PID);
        return;
    }
    if (!dev->HwReady) {
        Dwc2CompleteUrb(Request, urb, STATUS_DEVICE_NOT_READY, USBD_STATUS_DEVICE_GONE);
        return;
    }

    switch (feature) {
    case PORT_POWER:
        Dwc2ModifyHprt(dev, HPRT_PRTPWR, 0, 0);
        break;
    case PORT_RESET:
        /* Held for DWC2_PORT_RESET_MS, released in Dwc2EvtPortResetTimer. */
        WdfSpinLockAcquire(dev->PortLock);
        dev->PortResetActive = TRUE;
        WdfSpinLockRelease(dev->PortLock);
        Dwc2ModifyHprt(dev, HPRT_PRTRST, 0, 0);
        (VOID)WdfTimerStart(dev->PortResetTimer, WDF_REL_TIMEOUT_IN_MS(DWC2_PORT_RESET_MS));
        break;
    case PORT_SUSPEND:
        /* M5: suspend/resume and remote wake. */
        status = STATUS_NOT_SUPPORTED;
        break;
    case PORT_TEST:
    case PORT_INDICATOR:
    default:
        status = STATUS_NOT_SUPPORTED;
        break;
    }
    Dwc2CompleteUrb(Request, urb, status, NT_SUCCESS(status) ? USBD_STATUS_SUCCESS : USBD_STATUS_STALL_PID);
}

_Use_decl_annotations_
static VOID
Dwc2EvtRhClearPortFeature(UCXROOTHUB UcxRootHub, WDFREQUEST Request)
{
    PDWC2_DEVICE dev = Dwc2RhDev(UcxRootHub);
    PURB urb = Dwc2RequestUrb(Request);
    USHORT feature, index, clear = 0;
    NTSTATUS status = STATUS_SUCCESS;

    InterlockedIncrement(&dev->RootHubRequests);
    Dwc2SetupFields(urb, &feature, &index);
    if ((index & 0xFF) != 1) {
        Dwc2CompleteUrb(Request, urb, STATUS_INVALID_PARAMETER, USBD_STATUS_STALL_PID);
        return;
    }

    switch (feature) {
    case PORT_ENABLE:
        /* PRTENA is write-1-to-clear: writing 1 disables the port. */
        if (dev->HwReady) {
            Dwc2ModifyHprt(dev, 0, 0, HPRT_PRTENA);
        }
        break;
    case PORT_POWER:
        if (dev->HwReady) {
            Dwc2ModifyHprt(dev, 0, HPRT_PRTPWR, 0);
        }
        break;
    case C_PORT_CONNECTION:
        clear = 0x0001;
        break;
    case C_PORT_ENABLE:
        clear = 0x0002;
        break;
    case C_PORT_SUSPEND:
        clear = 0x0004;
        break;
    case C_PORT_OVER_CURRENT:
        clear = 0x0008;
        break;
    case C_PORT_RESET:
        clear = PC_RESET;
        break;
    case PORT_SUSPEND:         /* resume: M5 */
    case PORT_INDICATOR:
    default:
        status = STATUS_NOT_SUPPORTED;
        break;
    }
    if (clear != 0) {
        WdfSpinLockAcquire(dev->PortLock);
        dev->PortChange &= (USHORT)~clear;
        WdfSpinLockRelease(dev->PortLock);
    }
    Dwc2CompleteUrb(Request, urb, status, NT_SUCCESS(status) ? USBD_STATUS_SUCCESS : USBD_STATUS_STALL_PID);
}

/* ---- status change pipe ---- */

/* Fill the hub status-change bitmap (bit 1 = port 1) and complete. */
static VOID
Dwc2CompleteIntTx(_In_ WDFREQUEST Request)
{
    PURB urb = Dwc2RequestUrb(Request);
    struct _URB_BULK_OR_INTERRUPT_TRANSFER *bi = &urb->UrbBulkOrInterruptTransfer;
    PUCHAR buffer = (PUCHAR)bi->TransferBuffer;

    if (buffer == NULL && bi->TransferBufferMDL != NULL) {
        buffer = (PUCHAR)MmGetSystemAddressForMdlSafe(bi->TransferBufferMDL,
                                                      NormalPagePriority | MdlMappingNoExecute);
    }
    if (buffer == NULL || bi->TransferBufferLength < 1) {
        Dwc2CompleteUrb(Request, urb, STATUS_INVALID_PARAMETER, USBD_STATUS_INVALID_PARAMETER);
        return;
    }
    buffer[0] = (UCHAR)(1u << 1);
    bi->TransferBufferLength = 1;
    Dwc2CompleteUrb(Request, urb, STATUS_SUCCESS, USBD_STATUS_SUCCESS);
}

_Use_decl_annotations_
static VOID
Dwc2EvtIntTxCancel(WDFREQUEST Request)
{
    /* Requests carry our context (UCX_ROOTHUB_CONFIG.WdfRequestAttributes). */
    PDWC2_DEVICE dev = Dwc2GetUcxContext(Request)->Dev;
    BOOLEAN mine = FALSE;

    WdfSpinLockAcquire(dev->PortLock);
    if (dev->PendingIntTx == Request) {
        dev->PendingIntTx = NULL;
        mine = TRUE;
    }
    WdfSpinLockRelease(dev->PortLock);
    if (mine) {
        Dwc2CompleteUrb(Request, Dwc2RequestUrb(Request), STATUS_CANCELLED, USBD_STATUS_CANCELED);
    }
}

_Use_decl_annotations_
static VOID
Dwc2EvtRhInterruptTx(UCXROOTHUB UcxRootHub, WDFREQUEST Request)
{
    PDWC2_DEVICE dev = Dwc2RhDev(UcxRootHub);
    WDFREQUEST previous = NULL;
    BOOLEAN pending;
    NTSTATUS status;

    InterlockedIncrement(&dev->RootHubRequests);
    Dwc2GetUcxContext(Request)->Dev = dev;
    WdfSpinLockAcquire(dev->PortLock);
    pending = (dev->PortChange != 0);
    if (!pending) {
        status = WdfRequestMarkCancelableEx(Request, Dwc2EvtIntTxCancel);
        if (NT_SUCCESS(status)) {
            previous = dev->PendingIntTx;
            dev->PendingIntTx = Request;
        }
    } else {
        status = STATUS_SUCCESS;
    }
    WdfSpinLockRelease(dev->PortLock);

    if (pending) {
        Dwc2CompleteIntTx(Request);
    } else if (!NT_SUCCESS(status)) {
        Dwc2CompleteUrb(Request, Dwc2RequestUrb(Request), status, USBD_STATUS_CANCELED);
    }
    /* UCX keeps one outstanding; an older parked one would be a protocol error. */
    if (previous != NULL && NT_SUCCESS(WdfRequestUnmarkCancelable(previous))) {
        Dwc2CompleteUrb(previous, Dwc2RequestUrb(previous), STATUS_CANCELLED, USBD_STATUS_CANCELED);
    }
}

/* Called at DISPATCH_LEVEL (DPC, reset timer) with USB 2.0 wPortChange bits. */
VOID
Dwc2RootHubPortEvent(_In_ PDWC2_DEVICE Dev, _In_ USHORT ChangeBits)
{
    WDFREQUEST request;

    WdfSpinLockAcquire(Dev->PortLock);
    Dev->PortChange |= ChangeBits;
    request = Dev->PendingIntTx;
    Dev->PendingIntTx = NULL;
    WdfSpinLockRelease(Dev->PortLock);

    if (request != NULL && NT_SUCCESS(WdfRequestUnmarkCancelable(request))) {
        Dwc2CompleteIntTx(request);
    }
    if (Dev->RootHub != NULL) {
        UcxRootHubPortChanged(Dev->RootHub);
    }
}

_Use_decl_annotations_
VOID
Dwc2EvtPortResetTimer(WDFTIMER Timer)
{
    PDWC2_DEVICE dev = Dwc2GetDevice(WdfTimerGetParentObject(Timer));

    if (dev->HwReady) {
        /* Releasing PRTRST lets the core run the HS chirp and set PRTENA/PRTSPD. */
        Dwc2ModifyHprt(dev, 0, HPRT_PRTRST, 0);
    }
    WdfSpinLockAcquire(dev->PortLock);
    dev->PortResetActive = FALSE;
    WdfSpinLockRelease(dev->PortLock);
    /*
     * M1 open point: report C_PORT_RESET only after PRTENA is set (poll a few
     * ms). The hub driver re-reads the status anyway, so report it now.
     */
    Dwc2RootHubPortEvent(dev, PC_RESET);
}
