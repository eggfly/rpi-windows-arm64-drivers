/* SPDX-License-Identifier: MIT */
/*
 * dwc2hcd: UCXUSBDEVICE and UCXENDPOINT objects.
 *
 * UCX is shaped after xHCI. Things xHCI hardware does and this driver has
 * to do itself:
 *  - USB address assignment: EvtUsbDeviceAddress sends SET_ADDRESS on the
 *    default endpoint to address 0 and completes the UCX request when the
 *    status stage is done (addresses 1..127 from a bitmap);
 *  - endpoint configuration only updates driver state: host channels are
 *    taken per transfer (hcd.c), not per endpoint;
 *  - split transactions: the TT hub's USB address comes from our own
 *    context of UCXUSBDEVICE_INFO.TtHub, the TT port from
 *    PortPath.PortPath[TTHubDepth] (the indexing used by Microsoft's xHCI
 *    sample; logged as DiagLastPortPath to verify on hardware).
 *
 * Written for this driver from the UCX headers and Microsoft Learn; no
 * third-party code.
 *
 * Copyright (c) 2026 rpi-windows-arm64-drivers contributors.
 */

#include "dwc2hcd.h"

static EVT_UCX_USBDEVICE_ENDPOINTS_CONFIGURE Dwc2EvtUsbDeviceEndpointsConfigure;
static EVT_UCX_USBDEVICE_ENABLE Dwc2EvtUsbDeviceEnable;
static EVT_UCX_USBDEVICE_DISABLE Dwc2EvtUsbDeviceDisable;
static EVT_UCX_USBDEVICE_RESET Dwc2EvtUsbDeviceReset;
static EVT_UCX_USBDEVICE_ADDRESS Dwc2EvtUsbDeviceAddress;
static EVT_UCX_USBDEVICE_UPDATE Dwc2EvtUsbDeviceUpdate;
static EVT_UCX_USBDEVICE_HUB_INFO Dwc2EvtUsbDeviceHubInfo;
static EVT_UCX_USBDEVICE_DEFAULT_ENDPOINT_ADD Dwc2EvtUsbDeviceDefaultEndpointAdd;
static EVT_UCX_USBDEVICE_ENDPOINT_ADD Dwc2EvtUsbDeviceEndpointAdd;
static EVT_UCX_ENDPOINT_PURGE Dwc2EvtEndpointPurge;
static EVT_UCX_ENDPOINT_START Dwc2EvtEndpointStart;
static EVT_UCX_ENDPOINT_ABORT Dwc2EvtEndpointAbort;
static EVT_UCX_ENDPOINT_RESET Dwc2EvtEndpointReset;
static EVT_UCX_ENDPOINT_OK_TO_CANCEL_TRANSFERS Dwc2EvtEndpointOkToCancelTransfers;
static EVT_UCX_ENDPOINT_STATIC_STREAMS_ADD Dwc2EvtEndpointStaticStreamsAdd;
static EVT_UCX_ENDPOINT_STATIC_STREAMS_ENABLE Dwc2EvtEndpointStaticStreamsEnable;
static EVT_UCX_ENDPOINT_STATIC_STREAMS_DISABLE Dwc2EvtEndpointStaticStreamsDisable;
static EVT_UCX_DEFAULT_ENDPOINT_UPDATE Dwc2EvtDefaultEndpointUpdate;
static EVT_WDF_IO_QUEUE_STATE Dwc2EvtQueuePurgeComplete;
static EVT_WDF_IO_QUEUE_STATE Dwc2EvtQueueAbortComplete;
static EVT_WDF_OBJECT_CONTEXT_CLEANUP Dwc2EvtEndpointCleanup;
static EVT_WDF_OBJECT_CONTEXT_CLEANUP Dwc2EvtUsbDeviceCleanup;

/* UCX callback ids for the trace ring */
enum { UcxEpCfg = 1, UcxEnable, UcxDisable, UcxReset, UcxAddress, UcxUpdate, UcxHubInfo,
       UcxDefEpAdd, UcxEpAdd, UcxEpPurge, UcxEpStart, UcxEpAbort, UcxEpReset, UcxDefEpUpdate,
       UcxDevAdd };

static PVOID
Dwc2RequestArg1(_In_ WDFREQUEST Request)
{
    WDF_REQUEST_PARAMETERS params;

    WDF_REQUEST_PARAMETERS_INIT(&params);
    WdfRequestGetParameters(Request, &params);
    return params.Parameters.Others.Arg1;
}

static PDWC2_DEVICE
Dwc2CtrlDev(_In_ UCXCONTROLLER Controller)
{
    return Dwc2GetUcxContext(Controller)->Dev;
}

/* ---- USB address bitmap (interrupt lock held) ---- */

static UCHAR
Dwc2AllocAddressLocked(_In_ PDWC2_DEVICE Dev)
{
    ULONG a;

    for (a = 1; a < 128; a++) {
        if (!(Dev->AddressBitmap[a / 32] & (1u << (a % 32)))) {
            Dev->AddressBitmap[a / 32] |= (1u << (a % 32));
            return (UCHAR)a;
        }
    }
    return 0;
}

static VOID
Dwc2FreeAddressLocked(_In_ PDWC2_DEVICE Dev, _In_ UCHAR Address)
{
    if (Address != 0 && Address < 128) {
        Dev->AddressBitmap[Address / 32] &= ~(1u << (Address % 32));
    }
}

static VOID
Dwc2ReleaseAddress(_In_ PDWC2_DEVICE Dev, _Inout_ PDWC2_USBDEV Ud)
{
    if (Dev->Interrupt == NULL) {
        return;
    }
    Dwc2AcquireHw(Dev);
    Dwc2FreeAddressLocked(Dev, Ud->Address);
    Ud->Address = 0;
    Dwc2ReleaseHw(Dev);
}

/* ---- controller: device add ---- */

_Use_decl_annotations_
NTSTATUS
Dwc2EvtControllerUsbDeviceAdd(
    UCXCONTROLLER UcxController,
    PUCXUSBDEVICE_INFO UcxUsbDeviceInfo,
    PUCXUSBDEVICE_INIT UsbDeviceInit)
{
    PDWC2_DEVICE dev = Dwc2CtrlDev(UcxController);
    UCX_USBDEVICE_EVENT_CALLBACKS callbacks;
    WDF_OBJECT_ATTRIBUTES attributes;
    UCXUSBDEVICE usbDevice;
    PDWC2_USBDEV ud;
    PUSB_DEVICE_PORT_PATH path = &UcxUsbDeviceInfo->PortPath;
    ULONG i;
    NTSTATUS status;

    InterlockedIncrement(&dev->Cnt.UsbDeviceAdd);
    dev->LastDeviceAddSpeed = (ULONG)UcxUsbDeviceInfo->DeviceSpeed;
    if (!dev->HwReady || dev->Interrupt == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }

    UCX_USBDEVICE_EVENT_CALLBACKS_INIT(&callbacks,
                                       Dwc2EvtUsbDeviceEndpointsConfigure,
                                       Dwc2EvtUsbDeviceEnable,
                                       Dwc2EvtUsbDeviceDisable,
                                       Dwc2EvtUsbDeviceReset,
                                       Dwc2EvtUsbDeviceAddress,
                                       Dwc2EvtUsbDeviceUpdate,
                                       Dwc2EvtUsbDeviceHubInfo,
                                       Dwc2EvtUsbDeviceDefaultEndpointAdd,
                                       Dwc2EvtUsbDeviceEndpointAdd);
    UcxUsbDeviceInitSetEventCallbacks(UsbDeviceInit, &callbacks);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, DWC2_USBDEV);
    attributes.EvtCleanupCallback = Dwc2EvtUsbDeviceCleanup;
    status = UcxUsbDeviceCreate(UcxController, &UsbDeviceInit, &attributes, &usbDevice);
    if (!NT_SUCCESS(status)) {
        Dwc2Trace("UcxUsbDeviceCreate failed %08X", status);
        return status;
    }

    ud = Dwc2GetUsbDev(usbDevice);
    ud->Dev = dev;
    ud->Ucx = usbDevice;
    ud->Speed = UcxUsbDeviceInfo->DeviceSpeed;
    ud->TtHub = UcxUsbDeviceInfo->TtHub;
    ud->PortPathDepth = path->PortPathDepth;
    ud->TTHubDepth = path->TTHubDepth;
    for (i = 0; i < ARRAYSIZE(ud->PortPath) && i < MAX_USB_DEVICE_DEPTH; i++) {
        ud->PortPath[i] = path->PortPath[i];
    }
    ud->Serial = (ULONG)InterlockedIncrement(&dev->Serial);
    if ((ud->Speed == UsbLowSpeed || ud->Speed == UsbFullSpeed) && ud->TtHub != NULL) {
        PDWC2_USBDEV tt = Dwc2GetUsbDev(ud->TtHub);

        ud->UseSplit = TRUE;
        ud->TtHubAddress = tt->Address;
        if (path->TTHubDepth < MAX_USB_DEVICE_DEPTH && path->TTHubDepth < path->PortPathDepth) {
            ud->TtPort = (UCHAR)path->PortPath[path->TTHubDepth];
        } else if (path->PortPathDepth != 0 && path->PortPathDepth <= MAX_USB_DEVICE_DEPTH) {
            ud->TtPort = (UCHAR)path->PortPath[path->PortPathDepth - 1];
        }
    }
    dev->LastPortPath = (path->PortPathDepth & 0xFF) | ((path->TTHubDepth & 0xFF) << 8) |
                        ((path->PortPath[0] & 0xFF) << 16) | ((path->PortPath[1] & 0xFF) << 24);
    dev->LastTtInfo = ud->TtHubAddress | ((ULONG)ud->TtPort << 8) | ((ULONG)ud->UseSplit << 16);
    Dwc2Tr(dev, TrUcx, UcxDevAdd, (ULONG)ud->Speed, dev->LastPortPath);
    Dwc2DiagStage(dev, Dwc2StageUsbDevice);
    WdfWorkItemEnqueue(dev->DiagWorkItem);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static VOID
Dwc2EvtUsbDeviceCleanup(WDFOBJECT Object)
{
    PDWC2_USBDEV ud = Dwc2GetUsbDev(Object);
    PDWC2_DEVICE dev = ud->Dev;

    if (dev == NULL || dev->Interrupt == NULL) {
        return;
    }
    Dwc2AcquireHw(dev);
    if (ud->AddrXfer.Active) {
        if (dev->HwReady) {
            Dwc2HcdStopXfer(dev, &ud->AddrXfer);
        }
        RemoveEntryList(&ud->AddrXfer.Link);
        ud->AddrXfer.Active = FALSE;
    } else if (ud->AddrXfer.Done) {
        RemoveEntryList(&ud->AddrXfer.Link);
        ud->AddrXfer.Done = FALSE;
    }
    Dwc2FreeAddressLocked(dev, ud->Address);
    Dwc2FreeAddressLocked(dev, ud->PendingAddress);
    ud->Address = 0;
    ud->PendingAddress = 0;
    Dwc2ReleaseHw(dev);
}

/* ---- USB device callbacks ---- */

_Use_decl_annotations_
static VOID
Dwc2EvtUsbDeviceEndpointsConfigure(UCXCONTROLLER UcxController, WDFREQUEST Request)
{
    PDWC2_DEVICE dev = Dwc2CtrlDev(UcxController);
    PENDPOINTS_CONFIGURE cfg = (PENDPOINTS_CONFIGURE)Dwc2RequestArg1(Request);
    ULONG i;
    NTSTATUS status;

    if (cfg == NULL) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }
    /* isochronous bus-time admission (iso.c); sets FailureFlags.InsufficientBandwidth */
    status = Dwc2IsoEndpointsConfigure(dev, cfg);
    if (!NT_SUCCESS(status)) {
        Dwc2Tr(dev, TrUcx, UcxEpCfg, 0xFFFFu, (ULONG)status);
        WdfRequestComplete(Request, status);
        return;
    }
    for (i = 0; i < cfg->EndpointsToEnableCount; i++) {
        PDWC2_ENDPOINT ep = Dwc2GetEndpoint(cfg->EndpointsToEnable[i]);

        ep->Enabled = TRUE;
        ep->Toggle = FALSE;
    }
    for (i = 0; i < cfg->EndpointsToDisableCount; i++) {
        Dwc2GetEndpoint(cfg->EndpointsToDisable[i])->Enabled = FALSE;
    }
    Dwc2Tr(dev, TrUcx, UcxEpCfg, cfg->EndpointsToEnableCount, cfg->EndpointsToDisableCount);
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

_Use_decl_annotations_
static VOID
Dwc2EvtUsbDeviceEnable(UCXCONTROLLER UcxController, WDFREQUEST Request)
{
    PDWC2_DEVICE dev = Dwc2CtrlDev(UcxController);
    PUSBDEVICE_ENABLE en = (PUSBDEVICE_ENABLE)Dwc2RequestArg1(Request);

    if (en != NULL && en->DefaultEndpoint != NULL) {
        Dwc2GetEndpoint(en->DefaultEndpoint)->Enabled = TRUE;
    }
    Dwc2Tr(dev, TrUcx, UcxEnable, 0, 0);
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

_Use_decl_annotations_
static VOID
Dwc2EvtUsbDeviceDisable(UCXCONTROLLER UcxController, WDFREQUEST Request)
{
    PDWC2_DEVICE dev = Dwc2CtrlDev(UcxController);
    PUSBDEVICE_DISABLE dis = (PUSBDEVICE_DISABLE)Dwc2RequestArg1(Request);

    if (dis != NULL && dis->UsbDevice != NULL) {
        PDWC2_USBDEV ud = Dwc2GetUsbDev(dis->UsbDevice);

        Dwc2Tr(dev, TrUcx, UcxDisable, ud->Address, 0);
        Dwc2ReleaseAddress(dev, ud);
    }
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

_Use_decl_annotations_
static VOID
Dwc2EvtUsbDeviceReset(UCXCONTROLLER UcxController, WDFREQUEST Request)
{
    PDWC2_DEVICE dev = Dwc2CtrlDev(UcxController);
    PUSBDEVICE_RESET rst = (PUSBDEVICE_RESET)Dwc2RequestArg1(Request);
    ULONG i;

    /* The hub reset the port: the device is back at address 0. */
    if (rst != NULL && rst->UsbDevice != NULL) {
        PDWC2_USBDEV ud = Dwc2GetUsbDev(rst->UsbDevice);

        Dwc2Tr(dev, TrUcx, UcxReset, ud->Address, rst->EndpointsToDisableCount);
        Dwc2ReleaseAddress(dev, ud);
        for (i = 0; i < rst->EndpointsToDisableCount; i++) {
            Dwc2GetEndpoint(rst->EndpointsToDisable[i])->Enabled = FALSE;
        }
    }
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

/*
 * SET_ADDRESS is sent by the driver (xHCI does it in hardware). The request
 * is completed from Dwc2AddressComplete; the internal transfer has a 500 ms
 * timeout, so it always completes.
 */
_Use_decl_annotations_
static VOID
Dwc2EvtUsbDeviceAddress(UCXCONTROLLER UcxController, WDFREQUEST Request)
{
    PDWC2_DEVICE dev = Dwc2CtrlDev(UcxController);
    PUSBDEVICE_ADDRESS addr = (PUSBDEVICE_ADDRESS)Dwc2RequestArg1(Request);
    PDWC2_USBDEV ud;
    PDWC2_XFER xfer;
    UCHAR a;

    if (addr == NULL || addr->UsbDevice == NULL || dev->Interrupt == NULL || !dev->HwReady) {
        WdfRequestComplete(Request, STATUS_DEVICE_NOT_READY);
        return;
    }
    ud = Dwc2GetUsbDev(addr->UsbDevice);
    if (ud->Ep0 == NULL || ud->AddrRequest != NULL) {
        WdfRequestComplete(Request, STATUS_INVALID_DEVICE_STATE);
        return;
    }

    Dwc2AcquireHw(dev);
    /* a re-address after a reset gives the old address back first */
    Dwc2FreeAddressLocked(dev, ud->Address);
    ud->Address = 0;
    a = Dwc2AllocAddressLocked(dev);
    if (a == 0) {
        Dwc2ReleaseHw(dev);
        InterlockedIncrement(&dev->Cnt.AddressFail);
        WdfRequestComplete(Request, STATUS_INSUFFICIENT_RESOURCES);
        return;
    }
    ud->PendingAddress = a;
    ud->AddrRequest = Request;
    xfer = &ud->AddrXfer;
    RtlZeroMemory(xfer, sizeof(*xfer));
    xfer->Ep = ud->Ep0;
    xfer->Internal = TRUE;
    xfer->IsControl = TRUE;
    xfer->DataIn = FALSE;
    xfer->Length = 0;
    xfer->Setup[0] = 0x00;          /* host to device, standard, device */
    xfer->Setup[1] = 0x05;          /* SET_ADDRESS */
    xfer->Setup[2] = a;
    xfer->Serial = (ULONG)InterlockedIncrement(&dev->Serial);
    xfer->DeadlineTick = dev->Tick10ms + 50 + 1;
    Dwc2HcdSetupXfer(dev, xfer, NULL);
    InsertTailList(&dev->ActiveList, &xfer->Link);
    xfer->Active = TRUE;
    Dwc2Tr(dev, TrAddress, a, 0xFFFFFFFFu, ud->Speed);
    Dwc2HcdEnableSof(dev);
    Dwc2ReleaseHw(dev);
}

/* DISPATCH_LEVEL, from Dwc2XferCompleteDone. */
VOID
Dwc2AddressComplete(_In_ PDWC2_DEVICE Dev, _Inout_ PDWC2_USBDEV UsbDev, _In_ NTSTATUS Status)
{
    WDFREQUEST request;
    PUSBDEVICE_ADDRESS addr;
    UCHAR a;

    Dwc2AcquireHw(Dev);
    request = UsbDev->AddrRequest;
    UsbDev->AddrRequest = NULL;
    a = UsbDev->PendingAddress;
    UsbDev->PendingAddress = 0;
    if (NT_SUCCESS(Status)) {
        UsbDev->Address = a;
    } else {
        Dwc2FreeAddressLocked(Dev, a);
    }
    Dwc2ReleaseHw(Dev);

    Dwc2Tr(Dev, TrAddress, a, (ULONG)Status, 1);
    if (request == NULL) {
        return;
    }
    if (NT_SUCCESS(Status)) {
        /* USB 2.0 9.2.6.3: 2 ms SET_ADDRESS recovery before the new address is used */
        KeStallExecutionProcessor(2000);
        addr = (PUSBDEVICE_ADDRESS)Dwc2RequestArg1(request);
        if (addr != NULL) {
            addr->Address = a;
        }
        InterlockedIncrement(&Dev->Cnt.AddressOk);
        Dwc2DiagStage(Dev, Dwc2StageAddressed);
        WdfWorkItemEnqueue(Dev->DiagWorkItem);
        WdfRequestComplete(request, STATUS_SUCCESS);
    } else {
        InterlockedIncrement(&Dev->Cnt.AddressFail);
        WdfRequestComplete(request, Status);
    }
}

_Use_decl_annotations_
static VOID
Dwc2EvtUsbDeviceUpdate(UCXCONTROLLER UcxController, WDFREQUEST Request)
{
    PDWC2_DEVICE dev = Dwc2CtrlDev(UcxController);
    PUSBDEVICE_UPDATE upd = (PUSBDEVICE_UPDATE)Dwc2RequestArg1(Request);

    if (upd != NULL && upd->UsbDevice != NULL) {
        PDWC2_USBDEV ud = Dwc2GetUsbDev(upd->UsbDevice);

        if (upd->Flags.UpdateIsHub) {
            ud->IsHub = upd->IsHub;
        }
        /* no LPM, no exit latency: nothing else to program */
        RtlZeroMemory(&upd->FailureFlags, sizeof(upd->FailureFlags));
        Dwc2Tr(dev, TrUcx, UcxUpdate, *(PULONG)&upd->Flags, ud->Address);
    }
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

_Use_decl_annotations_
static VOID
Dwc2EvtUsbDeviceHubInfo(UCXCONTROLLER UcxController, WDFREQUEST Request)
{
    PDWC2_DEVICE dev = Dwc2CtrlDev(UcxController);
    PUSBDEVICE_HUB_INFO hub = (PUSBDEVICE_HUB_INFO)Dwc2RequestArg1(Request);

    if (hub != NULL && hub->UsbDevice != NULL) {
        PDWC2_USBDEV ud = Dwc2GetUsbDev(hub->UsbDevice);

        ud->IsHub = TRUE;
        ud->NumberOfTTs = hub->NumberOfTTs;
        ud->TTThinkTime = hub->TTThinkTime;
        Dwc2Tr(dev, TrUcx, UcxHubInfo, hub->NumberOfPorts, hub->NumberOfTTs | (hub->TTThinkTime << 16));
    }
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

/* ---- endpoints ---- */

static NTSTATUS
Dwc2EndpointCreateCommon(_In_ PDWC2_DEVICE Dev, _In_ UCXUSBDEVICE UcxUsbDevice, _Inout_ PUCXENDPOINT_INIT *Init,
                         _In_ WDF_IO_QUEUE_DISPATCH_TYPE Dispatch, _Out_ PDWC2_ENDPOINT *EpOut)
{
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_IO_QUEUE_CONFIG queueConfig;
    UCXENDPOINT endpoint;
    PDWC2_ENDPOINT ep;
    WDFQUEUE queue;
    NTSTATUS status;

    *EpOut = NULL;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, DWC2_ENDPOINT);
    attributes.EvtCleanupCallback = Dwc2EvtEndpointCleanup;
    status = UcxEndpointCreate(UcxUsbDevice, Init, &attributes, &endpoint);
    if (!NT_SUCCESS(status)) {
        Dwc2Trace("UcxEndpointCreate failed %08X", status);
        return status;
    }
    ep = Dwc2GetEndpoint(endpoint);
    ep->Dev = Dev;
    ep->UsbDev = Dwc2GetUsbDev(UcxUsbDevice);
    ep->Ucx = endpoint;
    InitializeListHead(&ep->Xfer.Link);

    /*
     * sequential: one URB per endpoint in flight (DWC2_ENDPOINT.Xfer);
     * parallel for isochronous endpoints, whose URBs are queued in iso.c
     */
    WDF_IO_QUEUE_CONFIG_INIT(&queueConfig, Dispatch);
    queueConfig.EvtIoInternalDeviceControl = Dwc2EvtEndpointIoInternalDeviceControl;
    queueConfig.PowerManaged = WdfFalse;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, DWC2_QUEUE_CONTEXT);
    attributes.ParentObject = endpoint;
    status = WdfIoQueueCreate(Dev->Device, &queueConfig, &attributes, &queue);
    if (!NT_SUCCESS(status)) {
        Dwc2Trace("WdfIoQueueCreate (endpoint) failed %08X", status);
        return status;
    }
    Dwc2GetQueueContext(queue)->Ep = ep;
    ep->Queue = queue;
    UcxEndpointSetWdfIoQueue(endpoint, queue);
    *EpOut = ep;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS
Dwc2EvtUsbDeviceDefaultEndpointAdd(
    UCXCONTROLLER UcxController,
    UCXUSBDEVICE UcxUsbDevice,
    ULONG MaxPacketSize,
    PUCXENDPOINT_INIT UcxEndpointInit)
{
    PDWC2_DEVICE dev = Dwc2CtrlDev(UcxController);
    UCX_DEFAULT_ENDPOINT_EVENT_CALLBACKS callbacks;
    PDWC2_ENDPOINT ep;
    PDWC2_USBDEV ud = Dwc2GetUsbDev(UcxUsbDevice);
    NTSTATUS status;

    UCX_DEFAULT_ENDPOINT_EVENT_CALLBACKS_INIT(&callbacks,
                                              Dwc2EvtEndpointPurge,
                                              Dwc2EvtEndpointStart,
                                              Dwc2EvtEndpointAbort,
                                              Dwc2EvtEndpointOkToCancelTransfers,
                                              Dwc2EvtDefaultEndpointUpdate);
    UcxDefaultEndpointInitSetEventCallbacks(UcxEndpointInit, &callbacks);

    status = Dwc2EndpointCreateCommon(dev, UcxUsbDevice, &UcxEndpointInit, WdfIoQueueDispatchSequential, &ep);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    ep->IsDefault = TRUE;
    ep->EpAddress = 0;
    ep->Type = DWC2_EP_CONTROL;
    ep->Mult = 1;
    ep->Mps = (USHORT)((ud->Speed == UsbLowSpeed) ? 8 : (MaxPacketSize != 0 ? MaxPacketSize : 64));
    ep->Enabled = TRUE;
    ud->Ep0 = ep;
    Dwc2Tr(dev, TrUcx, UcxDefEpAdd, MaxPacketSize, ud->Serial);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS
Dwc2EvtUsbDeviceEndpointAdd(
    UCXCONTROLLER UcxController,
    UCXUSBDEVICE UcxUsbDevice,
    PUSB_ENDPOINT_DESCRIPTOR UsbEndpointDescriptor,
    ULONG UsbEndpointDescriptorBufferLength,
    PUSB_SUPERSPEED_ENDPOINT_COMPANION_DESCRIPTOR SuperSpeedEndpointCompanionDescriptor,
    PUCXENDPOINT_INIT UcxEndpointInit)
{
    PDWC2_DEVICE dev = Dwc2CtrlDev(UcxController);
    UCX_ENDPOINT_EVENT_CALLBACKS callbacks;
    PDWC2_USBDEV ud = Dwc2GetUsbDev(UcxUsbDevice);
    PDWC2_ENDPOINT ep;
    PDWC2_ISO_EP iso = NULL;
    USHORT wMps;
    UCHAR interval;
    BOOLEAN isoch;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(SuperSpeedEndpointCompanionDescriptor);

    if (UsbEndpointDescriptor == NULL || UsbEndpointDescriptorBufferLength < sizeof(USB_ENDPOINT_DESCRIPTOR)) {
        return STATUS_INVALID_PARAMETER;
    }
    isoch = (UsbEndpointDescriptor->bmAttributes & 3) == DWC2_EP_ISOCH;
    if (isoch) {
        iso = Dwc2IsoAlloc();
        if (iso == NULL) {
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }
    UCX_ENDPOINT_EVENT_CALLBACKS_INIT(&callbacks,
                                      Dwc2EvtEndpointPurge,
                                      Dwc2EvtEndpointStart,
                                      Dwc2EvtEndpointAbort,
                                      Dwc2EvtEndpointReset,
                                      Dwc2EvtEndpointOkToCancelTransfers,
                                      Dwc2EvtEndpointStaticStreamsAdd,
                                      Dwc2EvtEndpointStaticStreamsEnable,
                                      Dwc2EvtEndpointStaticStreamsDisable);
    if (isoch) {
        callbacks.EvtEndpointGetIsochTransferPathDelays = Dwc2IsoEvtGetPathDelays;
    }
    UcxEndpointInitSetEventCallbacks(UcxEndpointInit, &callbacks);

    status = Dwc2EndpointCreateCommon(dev, UcxUsbDevice, &UcxEndpointInit,
                                      isoch ? WdfIoQueueDispatchParallel : WdfIoQueueDispatchSequential, &ep);
    if (!NT_SUCCESS(status)) {
        Dwc2IsoFree(iso);
        return status;
    }
    wMps = UsbEndpointDescriptor->wMaxPacketSize;
    interval = UsbEndpointDescriptor->bInterval;
    ep->EpAddress = UsbEndpointDescriptor->bEndpointAddress;
    ep->Type = (UCHAR)(UsbEndpointDescriptor->bmAttributes & 3);
    ep->Mps = (USHORT)(wMps & 0x7FF);
    ep->Mult = (UCHAR)(((wMps >> 11) & 3) + 1);
    ep->Interval = interval;
    if (ep->Type == DWC2_EP_INTERRUPT) {
        if (ud->Speed == UsbHighSpeed) {
            /* 2^(bInterval-1) microframes */
            ULONG shift = (interval >= 1 && interval <= 16) ? interval - 1u : 3u;

            ep->IntervalMs = (shift >= 3) ? (1u << (shift - 3)) : 1u;
        } else {
            ep->IntervalMs = interval != 0 ? interval : 1u;
        }
    }
    if (iso != NULL) {
        /* registers with the controller; on failure the endpoint object is deleted by UCX */
        status = Dwc2IsoAttach(dev, ep, iso);
        if (!NT_SUCCESS(status)) {
            Dwc2IsoFree(iso);
            return status;
        }
    }
    Dwc2Tr(dev, TrUcx, UcxEpAdd, ep->EpAddress | ((ULONG)ep->Type << 8), ep->Mps | ((ULONG)interval << 16));
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static VOID
Dwc2EvtEndpointCleanup(WDFOBJECT Object)
{
    PDWC2_ENDPOINT ep = Dwc2GetEndpoint(Object);
    PDWC2_DEVICE dev = ep->Dev;

    Dwc2IsoDetach(dev, ep);     /* isochronous state and bandwidth (iso.c); no-op otherwise */
    if (dev == NULL || dev->Interrupt == NULL) {
        return;
    }
    /* UCX purged the queue before deleting the endpoint; this is belt and braces. */
    Dwc2AcquireHw(dev);
    if (ep->Xfer.Active) {
        if (dev->HwReady) {
            Dwc2HcdStopXfer(dev, &ep->Xfer);
        }
        RemoveEntryList(&ep->Xfer.Link);
        ep->Xfer.Active = FALSE;
    } else if (ep->Xfer.Done) {
        RemoveEntryList(&ep->Xfer.Link);
        ep->Xfer.Done = FALSE;
    }
    if (ep->UsbDev != NULL && ep->UsbDev->Ep0 == ep) {
        ep->UsbDev->Ep0 = NULL;
    }
    Dwc2ReleaseHw(dev);
}

_Use_decl_annotations_
static VOID
Dwc2EvtQueuePurgeComplete(WDFQUEUE Queue, WDFCONTEXT Context)
{
    PDWC2_ENDPOINT ep = (PDWC2_ENDPOINT)Context;

    UNREFERENCED_PARAMETER(Queue);
    UcxEndpointPurgeComplete(ep->Ucx);
}

_Use_decl_annotations_
static VOID
Dwc2EvtQueueAbortComplete(WDFQUEUE Queue, WDFCONTEXT Context)
{
    PDWC2_ENDPOINT ep = (PDWC2_ENDPOINT)Context;

    UNREFERENCED_PARAMETER(Queue);
    UcxEndpointAbortComplete(ep->Ucx);
}

/*
 * Purge: complete everything (queued and the in-flight URB, which is
 * cancelable) and stop accepting until Start.
 */
_Use_decl_annotations_
static VOID
Dwc2EvtEndpointPurge(UCXCONTROLLER UcxController, UCXENDPOINT UcxEndpoint)
{
    PDWC2_ENDPOINT ep = Dwc2GetEndpoint(UcxEndpoint);

    Dwc2Tr(Dwc2CtrlDev(UcxController), TrUcx, UcxEpPurge, ep->EpAddress, 0);
    WdfIoQueuePurge(ep->Queue, Dwc2EvtQueuePurgeComplete, ep);
}

_Use_decl_annotations_
static VOID
Dwc2EvtEndpointStart(UCXCONTROLLER UcxController, UCXENDPOINT UcxEndpoint)
{
    PDWC2_ENDPOINT ep = Dwc2GetEndpoint(UcxEndpoint);

    Dwc2Tr(Dwc2CtrlDev(UcxController), TrUcx, UcxEpStart, ep->EpAddress, 0);
    WdfIoQueueStart(ep->Queue);
}

_Use_decl_annotations_
static VOID
Dwc2EvtEndpointAbort(UCXCONTROLLER UcxController, UCXENDPOINT UcxEndpoint)
{
    PDWC2_ENDPOINT ep = Dwc2GetEndpoint(UcxEndpoint);

    Dwc2Tr(Dwc2CtrlDev(UcxController), TrUcx, UcxEpAbort, ep->EpAddress, 0);
    WdfIoQueueStopAndPurge(ep->Queue, Dwc2EvtQueueAbortComplete, ep);
}

_Use_decl_annotations_
static VOID
Dwc2EvtEndpointReset(UCXCONTROLLER UcxController, UCXENDPOINT UcxEndpoint, WDFREQUEST Request)
{
    PDWC2_ENDPOINT ep = Dwc2GetEndpoint(UcxEndpoint);
    PENDPOINT_RESET rst = (PENDPOINT_RESET)Dwc2RequestArg1(Request);

    /* after CLEAR_FEATURE(ENDPOINT_HALT) the device expects DATA0 */
    if (rst == NULL || !(rst->Flags & FlagEndpointResetPreserveTransferState)) {
        ep->Toggle = FALSE;
    }
    Dwc2Tr(Dwc2CtrlDev(UcxController), TrUcx, UcxEpReset, ep->EpAddress, rst != NULL ? (ULONG)rst->Flags : 0);
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

_Use_decl_annotations_
static VOID
Dwc2EvtEndpointOkToCancelTransfers(UCXENDPOINT UcxEndpoint)
{
    /*
     * Only called after UcxEndpointNeedToCancelTransfers, which this driver
     * does not use (no CLEAR_TT_BUFFER handshake yet).
     */
    UNREFERENCED_PARAMETER(UcxEndpoint);
}

_Use_decl_annotations_
static NTSTATUS
Dwc2EvtEndpointStaticStreamsAdd(UCXENDPOINT UcxEndpoint, ULONG NumberOfStreams, PUCXSSTREAMS_INIT UcxStaticStreamsInit)
{
    UNREFERENCED_PARAMETER(UcxEndpoint);
    UNREFERENCED_PARAMETER(NumberOfStreams);
    UNREFERENCED_PARAMETER(UcxStaticStreamsInit);
    return STATUS_NOT_SUPPORTED;    /* USB 3 only */
}

_Use_decl_annotations_
static VOID
Dwc2EvtEndpointStaticStreamsEnable(UCXENDPOINT UcxEndpoint, UCXSSTREAMS UcxStaticStreams, WDFREQUEST Request)
{
    UNREFERENCED_PARAMETER(UcxEndpoint);
    UNREFERENCED_PARAMETER(UcxStaticStreams);
    WdfRequestComplete(Request, STATUS_NOT_SUPPORTED);
}

_Use_decl_annotations_
static VOID
Dwc2EvtEndpointStaticStreamsDisable(UCXENDPOINT UcxEndpoint, UCXSSTREAMS UcxStaticStreams, WDFREQUEST Request)
{
    UNREFERENCED_PARAMETER(UcxEndpoint);
    UNREFERENCED_PARAMETER(UcxStaticStreams);
    WdfRequestComplete(Request, STATUS_NOT_SUPPORTED);
}

_Use_decl_annotations_
static VOID
Dwc2EvtDefaultEndpointUpdate(UCXCONTROLLER UcxController, WDFREQUEST Request)
{
    PDEFAULT_ENDPOINT_UPDATE upd = (PDEFAULT_ENDPOINT_UPDATE)Dwc2RequestArg1(Request);

    if (upd != NULL && upd->DefaultEndpoint != NULL && upd->MaxPacketSize != 0) {
        PDWC2_ENDPOINT ep = Dwc2GetEndpoint(upd->DefaultEndpoint);

        ep->Mps = (USHORT)upd->MaxPacketSize;
        Dwc2Tr(Dwc2CtrlDev(UcxController), TrUcx, UcxDefEpUpdate, upd->MaxPacketSize, 0);
    }
    WdfRequestComplete(Request, STATUS_SUCCESS);
}
