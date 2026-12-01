/* SPDX-License-Identifier: MIT */
/*
 * dwc2hcd - Synopsys DWC2 USB 2.0 host controller driver for Windows ARM64
 * (UCX client). PHASE 0/1 SKELETON: loads, identifies the core, forces host
 * mode and reports the root port. It does not move any USB data yet.
 *
 * Copyright (c) 2026 rpi-windows-arm64-drivers contributors.
 */

#pragma once

#include <ntddk.h>
#include <wdf.h>
#include <ucxclass.h>   /* pulls in usb.h, usbspec.h, usbioctl.h, usbdlib.h */

#include "dwc2_regs.h"

#define DWC2_POOL_TAG           '2CWD'
#define DWC2_DRIVER_VERSION     0x00000100u     /* 0.1.0 skeleton; mirrored as DiagDriverVersion */
#define DWC2_NUM_ROOT_PORTS     1

/* Stages written to DiagStage (highest reached) / DiagFailStage. */
typedef enum _DWC2_STAGE {
    Dwc2StageNone = 0,
    Dwc2StageDriverEntry = 1,
    Dwc2StageDeviceAdd = 2,
    Dwc2StageUcxObjects = 3,
    Dwc2StagePrepareHardware = 4,   /* MMIO mapped, interrupt found */
    Dwc2StageD0Begin = 5,           /* about to touch MMIO for the first time */
    Dwc2StageCoreId = 6,            /* GSNPSID looked like a DWC2 core */
    Dwc2StageCoreReset = 7,
    Dwc2StageHostMode = 8,          /* GINTSTS.CURMOD == host */
    Dwc2StageInterruptsOn = 9,
    Dwc2StagePortConnected = 10,    /* HPRT.PRTCONNSTS seen set at least once */
    Dwc2StageGuardTripped = 0x80,   /* boot-loop guard skipped hardware access */
    Dwc2StageHwDisabled = 0x81      /* DisableHardwareAccess=1 */
} DWC2_STAGE;

typedef struct _DWC2_DEVICE {
    WDFDEVICE       Device;
    UCXCONTROLLER   Controller;
    UCXROOTHUB      RootHub;
    WDFINTERRUPT    Interrupt;
    WDFSPINLOCK     PortLock;           /* protects PortChange, PendingIntTx */
    WDFTIMER        PortResetTimer;
    WDFWORKITEM     DiagWorkItem;

    /* resources */
    volatile UCHAR *Regs;
    SIZE_T          RegsLength;
    PHYSICAL_ADDRESS RegsPhysical;
    ULONG           IrqRawVector;       /* GSI as seen in the raw resource list */
    ULONG           IrqTranslatedVector;

    /* hardware identity (read in D0Entry) */
    BOOLEAN         HwReady;            /* MMIO usable and interrupts may be serviced */
    ULONG           SnpsId;
    ULONG           HwCfg[4];
    ULONG           GusbCfg;
    ULONG           NumChannels;
    ULONG           FifoDepthWords;

    /* root port (software change bits use USB 2.0 hub wPortChange layout) */
    USHORT          PortChange;
    BOOLEAN         PortResetActive;
    WDFREQUEST      PendingIntTx;       /* parked root hub interrupt transfer */

    /* ISR -> DPC hand-off */
    volatile LONG   PendingGintsts;
    volatile LONG   PendingHprtChange;

    /* counters (diagnostics) */
    volatile LONG   IsrCount;
    volatile LONG   DpcCount;
    volatile LONG   PortChangeEvents;
    volatile LONG   RootHubRequests;
    volatile LONG   UsbDeviceAddCalls;
    ULONG           LastDeviceAddSpeed;

    /* diagnostics */
    ULONG           DiagStage;
    ULONG           DiagFailStage;
    NTSTATUS        DiagStatus;
    ULONG           DisableHardwareAccess;  /* Parameters\DisableHardwareAccess */
} DWC2_DEVICE, *PDWC2_DEVICE;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DWC2_DEVICE, Dwc2GetDevice)

/* Context attached to the UCXCONTROLLER and UCXROOTHUB objects. */
typedef struct _DWC2_UCX_CONTEXT {
    PDWC2_DEVICE    Dev;
} DWC2_UCX_CONTEXT, *PDWC2_UCX_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DWC2_UCX_CONTEXT, Dwc2GetUcxContext)

/* ---- MMIO ---- */
FORCEINLINE ULONG Dwc2Read(_In_ PDWC2_DEVICE Dev, _In_ ULONG Offset)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(Dev->Regs + Offset));
}

FORCEINLINE VOID Dwc2Write(_In_ PDWC2_DEVICE Dev, _In_ ULONG Offset, _In_ ULONG Value)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(Dev->Regs + Offset), Value);
}

/* ---- trace ---- */
#define Dwc2Trace(fmt, ...) \
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL, "dwc2hcd: " fmt "\n", __VA_ARGS__)

/* driver.c */
DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD Dwc2EvtDeviceAdd;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL Dwc2EvtIoDeviceControl;

/* hw.c */
EVT_WDF_DEVICE_PREPARE_HARDWARE Dwc2EvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE Dwc2EvtReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY Dwc2EvtD0Entry;
EVT_WDF_DEVICE_D0_EXIT Dwc2EvtD0Exit;
EVT_WDF_INTERRUPT_ISR Dwc2EvtInterruptIsr;
EVT_WDF_INTERRUPT_DPC Dwc2EvtInterruptDpc;
ULONG Dwc2ReadHprtLocked(_In_ PDWC2_DEVICE Dev);
VOID Dwc2ModifyHprt(_In_ PDWC2_DEVICE Dev, _In_ ULONG SetBits, _In_ ULONG ClearBits, _In_ ULONG W1cBits);

/* controller.c */
NTSTATUS Dwc2CreateUcxController(_In_ PDWC2_DEVICE Dev);
EVT_UCX_CONTROLLER_QUERY_USB_CAPABILITY Dwc2EvtControllerQueryUsbCapability;
EVT_UCX_CONTROLLER_GET_CURRENT_FRAMENUMBER Dwc2EvtControllerGetCurrentFrameNumber;
EVT_UCX_CONTROLLER_USBDEVICE_ADD Dwc2EvtControllerUsbDeviceAdd;
EVT_UCX_CONTROLLER_RESET Dwc2EvtControllerReset;

/* roothub.c */
NTSTATUS Dwc2CreateRootHub(_In_ PDWC2_DEVICE Dev);
VOID Dwc2RootHubPortEvent(_In_ PDWC2_DEVICE Dev, _In_ USHORT ChangeBits);
EVT_WDF_TIMER Dwc2EvtPortResetTimer;

/* diag.c */
VOID Dwc2DiagStage(_In_ PDWC2_DEVICE Dev, _In_ DWC2_STAGE Stage);
VOID Dwc2DiagFail(_In_ PDWC2_DEVICE Dev, _In_ DWC2_STAGE Stage, _In_ NTSTATUS Status);
VOID Dwc2DiagFlush(_In_ PDWC2_DEVICE Dev);
VOID Dwc2DiagDriverEntry(_In_ WDFDRIVER Driver);
NTSTATUS Dwc2GuardBegin(_In_ PDWC2_DEVICE Dev, _Out_ PBOOLEAN Tripped);
VOID Dwc2GuardEnd(_In_ PDWC2_DEVICE Dev);
EVT_WDF_WORKITEM Dwc2EvtDiagWorkItem;
