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

    /*
     * Nothing else here: DriverEntry runs at every boot even when the boot
     * gate (Dwc2EvtDeviceAdd) keeps the device off, so it must stay trivial.
     */
    Dwc2Trace("DriverEntry version %08X", DWC2_DRIVER_VERSION);
    return STATUS_SUCCESS;
}

static EVT_WDF_DEVICE_CONTEXT_CLEANUP Dwc2EvtDeviceCleanup;

_Use_decl_annotations_
static VOID
Dwc2EvtDeviceCleanup(WDFOBJECT Object)
{
    PDWC2_DEVICE dev = Dwc2GetDevice(Object);

    if (dev->Trace != NULL) {
        ExFreePoolWithTag(dev->Trace, DWC2_POOL_TAG);
        dev->Trace = NULL;
    }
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
    ULONG bootStart;

    UNREFERENCED_PARAMETER(Driver);
    PAGED_CODE();

    /*
     * Boot gate, checked before anything else. Without an explicit opt-in
     * (the volatile Parameters\Session\Enable=1 that tools\arm.ps1 creates,
     * which disappears at every reboot, or Parameters\EnableAtBoot=1) the
     * device is refused here and nothing of this driver runs: a build that
     * crashes can never boot-loop the machine. PnP shows problem code 31.
     */
    bootStart = Dwc2BootGateOpen();
    if (bootStart == 0) {
        Dwc2Trace("boot gate closed: device not started (run tools\\arm.ps1)");
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Dwc2DiagDriverEntry();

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
    attributes.EvtCleanupCallback = Dwc2EvtDeviceCleanup;
    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status)) {
        Dwc2Trace("WdfDeviceCreate failed %08X", status);
        return status;
    }

    dev = Dwc2GetDevice(device);
    dev->Device = device;
    dev->BootStart = bootStart;
    InitializeListHead(&dev->ActiveList);
    InitializeListHead(&dev->DoneList);
    dev->TraceIndex = -1;
    dev->PortHistoryIndex = -1;
    dev->Trace = (DWC2_TRACE_ENTRY *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                                     sizeof(DWC2_TRACE_ENTRY) * DWC2_TRACE_ENTRIES,
                                                     DWC2_POOL_TAG);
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
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = device;
    status = WdfSpinLockCreate(&attributes, &dev->CancelLock);
    if (!NT_SUCCESS(status)) {
        goto fail;
    }

    /*
     * In the inert modes (DisableHardwareAccess=1, or a tripped boot-loop
     * guard) the interrupt is not even connected: a powered-off block could
     * hold its level-triggered line in an undefined state, and an unclaimed
     * level interrupt would storm. The framework connects it after D0Entry
     * and disconnects it before D0Exit.
     */
    dev->Inert = Dwc2SafetyInert();
    if (!dev->Inert) {
        WDF_INTERRUPT_CONFIG_INIT(&interruptConfig, Dwc2EvtInterruptIsr, Dwc2EvtInterruptDpc);
        status = WdfInterruptCreate(device, &interruptConfig, WDF_NO_OBJECT_ATTRIBUTES, &dev->Interrupt);
        if (!NT_SUCCESS(status)) {
            goto fail;
        }
    }

    WDF_TIMER_CONFIG_INIT(&timerConfig, Dwc2EvtPortResetTimer);
    timerConfig.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = device;
    status = WdfTimerCreate(&timerConfig, &attributes, &dev->PortResetTimer);
    if (!NT_SUCCESS(status)) {
        goto fail;
    }

    WDF_TIMER_CONFIG_INIT_PERIODIC(&timerConfig, Dwc2EvtHousekeepingTimer, DWC2_TIMER_MS);
    timerConfig.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = device;
    status = WdfTimerCreate(&timerConfig, &attributes, &dev->HousekeepingTimer);
    if (!NT_SUCCESS(status)) {
        goto fail;
    }

    WDF_WORKITEM_CONFIG_INIT(&workConfig, Dwc2EvtDiagWorkItem);
    workConfig.AutomaticSerialization = FALSE;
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
