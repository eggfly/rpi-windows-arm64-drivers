/* SPDX-License-Identifier: MIT */
/*
 * dwc2hcd: DriverEntry, device add, IOCTL pass-through to UCX.
 *
 * Copyright (c) 2026 rpi-windows-arm64-drivers contributors.
 */

#include "dwc2hcd.h"

#ifdef ALLOC_PRAGMA
#pragma alloc_text(INIT, DriverEntry)
#pragma alloc_text(PAGE, Dwc2EvtDeviceAdd)
#endif

_Use_decl_annotations_
NTSTATUS
DriverEntry(
    PDRIVER_OBJECT DriverObject,
    PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG config;
    WDFDRIVER driver;
    NTSTATUS status;

    WDF_DRIVER_CONFIG_INIT(&config, Dwc2EvtDeviceAdd);
    config.DriverPoolTag = DWC2_POOL_TAG;

    status = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &config, &driver);
    if (!NT_SUCCESS(status)) {
        Dwc2Trace("WdfDriverCreate failed %08X", status);
        return status;
    }

    Dwc2DiagDriverEntry(driver);
    Dwc2Trace("DriverEntry version %08X", DWC2_DRIVER_VERSION);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID
Dwc2EvtIoDeviceControl(
    WDFQUEUE Queue,
    WDFREQUEST Request,
    size_t OutputBufferLength,
    size_t InputBufferLength,
    ULONG IoControlCode)
{
    /* UCX owns the controller IOCTL surface (USBVIEW, hub driver). */
    if (!UcxIoDeviceControl(WdfIoQueueGetDevice(Queue), Request,
                            OutputBufferLength, InputBufferLength, IoControlCode)) {
        WdfRequestComplete(Request, STATUS_INVALID_DEVICE_REQUEST);
    }
}

_Use_decl_annotations_
NTSTATUS
Dwc2EvtDeviceAdd(
    WDFDRIVER Driver,
    PWDFDEVICE_INIT DeviceInit)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_IO_QUEUE_CONFIG queueConfig;
    WDF_INTERRUPT_CONFIG interruptConfig;
    WDF_TIMER_CONFIG timerConfig;
    WDF_WORKITEM_CONFIG workConfig;
    WDFDEVICE device;
    PDWC2_DEVICE dev;
    WDFQUEUE queue;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);
    PAGED_CODE();

    /* Must come before WdfDeviceCreate: makes UCX the class extension of this FDO. */
    status = UcxInitializeDeviceInit(DeviceInit);
    if (!NT_SUCCESS(status)) {
        Dwc2Trace("UcxInitializeDeviceInit failed %08X", status);
        return status;
    }

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = Dwc2EvtPrepareHardware;
    pnp.EvtDeviceReleaseHardware = Dwc2EvtReleaseHardware;
    pnp.EvtDeviceD0Entry = Dwc2EvtD0Entry;
    pnp.EvtDeviceD0Exit = Dwc2EvtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, DWC2_DEVICE);
    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status)) {
        Dwc2Trace("WdfDeviceCreate failed %08X", status);
        return status;
    }

    dev = Dwc2GetDevice(device);
    dev->Device = device;
    Dwc2DiagStage(dev, Dwc2StageDeviceAdd);

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueConfig, WdfIoQueueDispatchParallel);
    queueConfig.EvtIoDeviceControl = Dwc2EvtIoDeviceControl;
    status = WdfIoQueueCreate(device, &queueConfig, WDF_NO_OBJECT_ATTRIBUTES, &queue);
    if (!NT_SUCCESS(status)) {
        goto fail;
    }

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = device;
    status = WdfSpinLockCreate(&attributes, &dev->PortLock);
    if (!NT_SUCCESS(status)) {
        goto fail;
    }

    /* The framework connects it after D0Entry and disconnects it before D0Exit. */
    WDF_INTERRUPT_CONFIG_INIT(&interruptConfig, Dwc2EvtInterruptIsr, Dwc2EvtInterruptDpc);
    status = WdfInterruptCreate(device, &interruptConfig, WDF_NO_OBJECT_ATTRIBUTES, &dev->Interrupt);
    if (!NT_SUCCESS(status)) {
        goto fail;
    }

    WDF_TIMER_CONFIG_INIT(&timerConfig, Dwc2EvtPortResetTimer);
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = device;
    status = WdfTimerCreate(&timerConfig, &attributes, &dev->PortResetTimer);
    if (!NT_SUCCESS(status)) {
        goto fail;
    }

    WDF_WORKITEM_CONFIG_INIT(&workConfig, Dwc2EvtDiagWorkItem);
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = device;
    status = WdfWorkItemCreate(&workConfig, &attributes, &dev->DiagWorkItem);
    if (!NT_SUCCESS(status)) {
        goto fail;
    }

    status = Dwc2CreateUcxController(dev);
    if (!NT_SUCCESS(status)) {
        goto fail;
    }

    status = Dwc2CreateRootHub(dev);
    if (!NT_SUCCESS(status)) {
        goto fail;
    }

    Dwc2DiagStage(dev, Dwc2StageUcxObjects);
    Dwc2DiagFlush(dev);
    return STATUS_SUCCESS;

fail:
    Dwc2Trace("DeviceAdd failed %08X", status);
    Dwc2DiagFail(dev, Dwc2StageDeviceAdd, status);
    Dwc2DiagFlush(dev);
    return status;
}
