/* SPDX-License-Identifier: MIT */
/*
 * dwc2hcd: UCX controller object.
 *
 * SKELETON: device creation (EVT_UCX_CONTROLLER_USBDEVICE_ADD) is refused,
 * so the hub driver will report "device failed enumeration" for anything
 * plugged in. Implementing UCXUSBDEVICE / UCXENDPOINT is milestone M2.
 *
 * Copyright (c) 2026 rpi-windows-arm64-drivers contributors.
 */

#include "dwc2hcd.h"

NTSTATUS
Dwc2CreateUcxController(_In_ PDWC2_DEVICE Dev)
{
    UCX_CONTROLLER_CONFIG config;
    WDF_OBJECT_ATTRIBUTES attributes;
    /* The macro reads MAX_*_STRING_LENGTH characters from each argument. */
    CHAR vendor[MAX_VENDOR_ID_STRING_LENGTH] = "RPI";
    CHAR device[MAX_DEVICE_ID_STRING_LENGTH] = "DWC2";
    CHAR revision[MAX_REVISION_ID_STRING_LENGTH] = "0";
    NTSTATUS status;

    UCX_CONTROLLER_CONFIG_INIT(&config, "Synopsys DWC2 USB 2.0 host (BCM27xx)");
    config.EvtControllerQueryUsbCapability = Dwc2EvtControllerQueryUsbCapability;
    config.EvtControllerGetCurrentFrameNumber = Dwc2EvtControllerGetCurrentFrameNumber;
    config.EvtControllerUsbDeviceAdd = Dwc2EvtControllerUsbDeviceAdd;
    config.EvtControllerReset = Dwc2EvtControllerReset;
    /* Reported to the USB stack / USBView; not used for matching. */
    UCX_CONTROLLER_CONFIG_SET_ACPI_INFO(&config, vendor, device, revision);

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
    UNREFERENCED_PARAMETER(CapabilityType);
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(OutputBuffer);

    /*
     * M4 will answer GUID_USB_CAPABILITY_CLEAR_TT_BUFFER_ON_ASYNC_TRANSFER_CANCEL
     * so the hub driver issues CLEAR_TT_BUFFER after a cancelled FS/LS split.
     */
    *ResultLength = 0;
    return STATUS_NOT_SUPPORTED;
}

_Use_decl_annotations_
NTSTATUS
Dwc2EvtControllerGetCurrentFrameNumber(
    UCXCONTROLLER UcxController,
    PULONG FrameNumber)
{
    PDWC2_DEVICE dev = Dwc2GetUcxContext(UcxController)->Dev;
    ULONG hprt;
    ULONG frnum;

    if (!dev->HwReady) {
        *FrameNumber = 0;
        return STATUS_DEVICE_NOT_READY;
    }
    /*
     * HFNUM.FRNUM counts microframes when the root port runs at high speed
     * and frames at full/low speed. UCX wants 1 ms frames. The 14-bit HS
     * counter wraps every 2048 frames; M3 keeps a software extension.
     */
    frnum = Dwc2Read(dev, DWC2_HFNUM) & HFNUM_FRNUM_MASK;
    hprt = Dwc2Read(dev, DWC2_HPRT);
    if (((hprt & HPRT_PRTSPD_MASK) >> HPRT_PRTSPD_SHIFT) == HPRT_PRTSPD_HIGH) {
        frnum >>= 3;
    }
    *FrameNumber = frnum;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS
Dwc2EvtControllerUsbDeviceAdd(
    UCXCONTROLLER UcxController,
    PUCXUSBDEVICE_INFO UcxUsbDeviceInfo,
    PUCXUSBDEVICE_INIT UsbDeviceInit)
{
    PDWC2_DEVICE dev = Dwc2GetUcxContext(UcxController)->Dev;

    UNREFERENCED_PARAMETER(UsbDeviceInit);

    /*
     * M2: UcxUsbDeviceInitSetEventCallbacks + UcxUsbDeviceCreate; remember
     * DeviceSpeed, TtHub (UCXUSBDEVICE of the high-speed hub whose TT serves
     * this FS/LS device, NULL otherwise) and PortPath (TTHubDepth selects
     * the port on that hub) for HCSPLT.HUBADDR/PRTADDR.
     */
    InterlockedIncrement(&dev->UsbDeviceAddCalls);
    dev->LastDeviceAddSpeed = (ULONG)UcxUsbDeviceInfo->DeviceSpeed;
    Dwc2Trace("UsbDeviceAdd speed %u depth %u: not implemented (skeleton)",
              (ULONG)UcxUsbDeviceInfo->DeviceSpeed, UcxUsbDeviceInfo->PortPath.PortPathDepth);
    WdfWorkItemEnqueue(dev->DiagWorkItem);
    return STATUS_NOT_IMPLEMENTED;
}

_Use_decl_annotations_
VOID
Dwc2EvtControllerReset(
    UCXCONTROLLER UcxController)
{
    UCX_CONTROLLER_RESET_COMPLETE_INFO info;

    /* M5: halt all channels, core soft reset, rebuild FIFO/channel state. */
    UCX_CONTROLLER_RESET_COMPLETE_INFO_INIT(&info, UcxControllerStateLost, TRUE);
    UcxControllerResetComplete(UcxController, &info);
}
