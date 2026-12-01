/* SPDX-License-Identifier: MIT */
/*
 * dwc2hcd: UCX controller object (USB device creation is in usbdevice.c).
 *
 * Copyright (c) 2026 rpi-windows-arm64-drivers contributors.
 */

#include <initguid.h>     /* instantiate the USB capability GUIDs used below */
#include "dwc2hcd.h"

NTSTATUS
Dwc2CreateUcxController(_In_ PDWC2_DEVICE Dev)
{
    UCX_CONTROLLER_CONFIG config;
    WDF_OBJECT_ATTRIBUTES attributes;
    NTSTATUS status;

    UCX_CONTROLLER_CONFIG_INIT(&config, "Synopsys DWC2 USB 2.0 host (BCM27xx)");
    config.EvtControllerQueryUsbCapability = Dwc2EvtControllerQueryUsbCapability;
    config.EvtControllerGetCurrentFrameNumber = Dwc2EvtControllerGetCurrentFrameNumber;
    config.EvtControllerUsbDeviceAdd = Dwc2EvtControllerUsbDeviceAdd;
    config.EvtControllerReset = Dwc2EvtControllerReset;
    /*
     * ParentBusType stays UcxControllerParentBusTypeCustom (set by the INIT
     * macro). Reported experience with another non-xHCI UCX client on a Pi
     * is that the ACPI parent bus type (with a 3-character ACPI vendor ID)
     * kept the root hub from loading; Custom is the known-good choice.
     * The ID strings are filled in so nothing in UCX sees empty strings.
     */
    RtlInitUnicodeString(&config.ManufacturerNameString, L"Synopsys");
    RtlInitUnicodeString(&config.ModelNameString, L"DWC2");
    RtlInitUnicodeString(&config.ModelNumberString, L"BCM27xx");

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, DWC2_UCX_CONTEXT);
    status = UcxControllerCreate(Dev->Device, &config, &attributes, &Dev->Controller);
    if (!NT_SUCCESS(status)) {
        Dwc2Trace("UcxControllerCreate failed %08X", status);
        return status;
    }
    Dwc2GetUcxContext(Dev->Controller)->Dev = Dev;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS
Dwc2EvtControllerQueryUsbCapability(
    UCXCONTROLLER UcxController,
    PGUID CapabilityType,
    ULONG OutputBufferLength,
    PVOID OutputBuffer,
    PULONG ResultLength)
{
    UNREFERENCED_PARAMETER(UcxController);
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(OutputBuffer);

    *ResultLength = 0;
    if (RtlCompareMemory(CapabilityType, &GUID_USB_CAPABILITY_DEVICE_CONNECTION_HIGH_SPEED_COMPATIBLE,
                         sizeof(GUID)) == sizeof(GUID)) {
        return STATUS_SUCCESS;
    }
    /*
     * Not claimed: GUID_USB_CAPABILITY_CLEAR_TT_BUFFER_ON_ASYNC_TRANSFER_CANCEL
     * (needs the UcxEndpointNeedToCancelTransfers handshake), chained MDLs,
     * static streams, function suspend, selective suspend.
     */
    return STATUS_NOT_SUPPORTED;
}

/*
 * HFNUM counts microframes at high speed and frames otherwise and wraps at
 * 14 bits; Dwc2UpdateFrameExt (called at least every 10 ms) extends it.
 */
_Use_decl_annotations_
NTSTATUS
Dwc2EvtControllerGetCurrentFrameNumber(
    UCXCONTROLLER UcxController,
    PULONG FrameNumber)
{
    PDWC2_DEVICE dev = Dwc2GetUcxContext(UcxController)->Dev;
    ULONG frames;
    BOOLEAN hs;

    if (!dev->HwReady || dev->Interrupt == NULL) {
        *FrameNumber = 0;
        return STATUS_DEVICE_NOT_READY;
    }
    Dwc2AcquireHw(dev);
    Dwc2UpdateFrameExt(dev);
    hs = (((Dwc2Read(dev, DWC2_HPRT) & HPRT_PRTSPD_MASK) >> HPRT_PRTSPD_SHIFT) == HPRT_PRTSPD_HIGH);
    frames = hs ? (dev->FrameExt >> 3) : dev->FrameExt;
    Dwc2ReleaseHw(dev);
    *FrameNumber = frames;
    return STATUS_SUCCESS;
}

/*
 * UCX asks for a reset after a fatal error. M5 will re-initialise the
 * core; for now: halt every channel and fail what is in flight (the hub
 * driver re-enumerates afterwards).
 */
_Use_decl_annotations_
VOID
Dwc2EvtControllerReset(
    UCXCONTROLLER UcxController)
{
    PDWC2_DEVICE dev = Dwc2GetUcxContext(UcxController)->Dev;
    UCX_CONTROLLER_RESET_COMPLETE_INFO info;

    if (dev->HwReady && dev->Interrupt != NULL) {
        Dwc2AcquireHw(dev);
        Dwc2HcdHaltAll(dev);
        Dwc2ReleaseHw(dev);
        Dwc2XferFailAll(dev, STATUS_NO_SUCH_DEVICE, USBD_STATUS_DEVICE_GONE);
    }
    UCX_CONTROLLER_RESET_COMPLETE_INFO_INIT(&info, UcxControllerStateLost, TRUE);
    UcxControllerResetComplete(UcxController, &info);
}
