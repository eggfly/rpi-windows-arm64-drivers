/*
 * PROJECT:     CYW43455 SDIO Function Transport (Windows port)
 * LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
 * PURPOSE:     Own one CYW43455 SDIO function PDO and forward CMD52/CMD53 for
 *              it to the NDIS miniport. Legacy layout: this driver on FN_1,
 *              miniport on FN_2. Current default: NOT used (miniport on FN_1
 *              does F0/F1/F2 itself); optional on FN_2 with UseF2Transport=1.
 * COPYRIGHT:   Copyright 2026 Ahmed ARIF <arif.ing@outlook.com>
 *              Windows/WDK port 2026, CYW43455 Windows ARM64 port contributors
 *
 * Port notes (vs. Calamity drivers/network/dd/cyw43455sdio):
 *  - ReactOS SDRF_IO_RW_* requests replaced by SDRF_DEVICE_COMMAND (cywsdcmd.h).
 *  - SDBUS_INTERFACE_STANDARD.InitializeInterface is called at start with
 *    SDIO_FLAG_DO_NOT_MANAGE_IO_ENABLE: the CYW43xx bring-up order (F1 first,
 *    F2 only after firmware download) is driven by the drivers, not sdbus.
 *  - Function-1 card interrupt can be forwarded to the miniport.
 *  - Bounded F1 enable wait (deadline in ms, not loop count), registry
 *    diagnostics (DiagF1*), QUERY_REMOVE/SURPRISE_REMOVAL handling.
 *  - FN_3 is no longer bound here (null driver INF); a FN_3 start is still
 *    accepted and left idle for compatibility with the Calamity INF.
 */

#include <ntddk.h>
#include <initguid.h>       /* instantiate GUID_SDBUS_INTERFACE_STANDARD (sdbus.lib needs it) */
#include <ntddsd.h>
#include "cyw43455sdio_if.h"
#include "cywsdcmd.h"

#define CYWT_TAG                     'cSyC'
#define CYWT_FUNCTION_CONTROL        1
#define CYWT_FUNCTION_COMPANION      3
#define CYWT_CONTROL_BLOCK_SIZE      64     /* F1 (backplane) */
#define CYWT_FUNCTION_RADIO          2
#define CYWT_RADIO_BLOCK_SIZE        512    /* F2 (WLAN FIFO)  */
/* 2026-11-30: the transport may serve F1 *or* F2. Microsoft sdbus enables F2
 * and polls IORdy (~96 s) when the FN_2 PDO starts, but F2 is only ready after
 * the firmware runs, so the NDIS miniport now binds FN_1 (downloads firmware
 * over F1) and this transport binds FN_2 to give it the F2 data path. */
#define CYWT_IS_CONTROL(Fn)          ((Fn) == CYWT_FUNCTION_CONTROL || (Fn) == CYWT_FUNCTION_RADIO)
#define CYWT_CCCR_IO_ENABLE          0x02
#define CYWT_CCCR_IO_READY           0x03
#define CYWT_F1_ENABLE_TIMEOUT_MS    3000

#define CYWT_PRINT(Level, Fmt, ...) \
    DbgPrintEx(DPFLTR_IHVNETWORK_ID, (Level), "cyw43455sdio: " Fmt "\n", __VA_ARGS__)
#define CYWT_ERR(Fmt, ...)  CYWT_PRINT(DPFLTR_ERROR_LEVEL, Fmt, __VA_ARGS__)
#define CYWT_INFO(Fmt, ...) CYWT_PRINT(DPFLTR_INFO_LEVEL, Fmt, __VA_ARGS__)

/* Transport diagnostic stages (DiagF1Stage under the FN_1 driver key) */
#define CYWT_STAGE_ADD_DEVICE        10
#define CYWT_STAGE_SDBUS_OPEN        20
#define CYWT_STAGE_STARTED           25
#define CYWT_STAGE_F1_ENABLED        30
#define CYWT_STAGE_F1_DISABLED       35

/* DEVPKEY_Device_Parent {4340a6c5-93fa-4706-972c-7b648008a5a7}, 8 */
static const DEVPROPKEY CywtDevpkeyDeviceParent =
{
    {0x4340a6c5, 0x93fa, 0x4706, {0x97, 0x2c, 0x7b, 0x64, 0x80, 0x08, 0xa5, 0xa7}},
    8
};

typedef struct _CYWT_EXTENSION
{
    PDEVICE_OBJECT Self;
    PDEVICE_OBJECT PhysicalDevice;
    PDEVICE_OBJECT LowerDevice;
    IO_REMOVE_LOCK RemoveLock;
    SDBUS_INTERFACE_STANDARD SdBus;
    UNICODE_STRING InterfaceName;
    KMUTEX TransferLock;
    volatile LONG OpenCount;
    ULONG FunctionNumber;
    BOOLEAN SdBusOpened;
    BOOLEAN ControlFunctionEnabled;
    BOOLEAN InterfaceEnabled;
    BOOLEAN InterruptRegistered;
    volatile BOOLEAN Started;
    ULONG F1EnableTimeoutMs;

    KSPIN_LOCK InterruptLock;
    PCYW43455_SDIO_INTERRUPT_CALLBACK InterruptCallback;
    PVOID InterruptContext;
    volatile LONG InterruptsSeen;

    CYW43455_SDIO_INFO Info;
} CYWT_EXTENSION, *PCYWT_EXTENSION;

DRIVER_INITIALIZE DriverEntry;
static DRIVER_ADD_DEVICE CywtAddDevice;
static DRIVER_UNLOAD CywtUnload;
_Dispatch_type_(IRP_MJ_CREATE) _Dispatch_type_(IRP_MJ_CLOSE) _Dispatch_type_(IRP_MJ_CLEANUP)
static DRIVER_DISPATCH CywtCreateClose;
_Dispatch_type_(IRP_MJ_INTERNAL_DEVICE_CONTROL)
static DRIVER_DISPATCH CywtInternalDeviceControl;
_Dispatch_type_(IRP_MJ_PNP)
static DRIVER_DISPATCH CywtPnp;
_Dispatch_type_(IRP_MJ_POWER)
static DRIVER_DISPATCH CywtPower;
_Dispatch_type_(IRP_MJ_SYSTEM_CONTROL)
static DRIVER_DISPATCH CywtPassThrough;
static DRIVER_DISPATCH CywtUnsupported;
static IO_COMPLETION_ROUTINE CywtSynchronousCompletion;
static IO_COMPLETION_ROUTINE CywtReleaseRemoveLock;

/* ------------------------------------------------------------------------ */
/* Diagnostics (removable: delete this block and the CywtDiag() calls)      */
/* ------------------------------------------------------------------------ */

static
VOID
CywtDiagWriteUlong(
    _In_ PCYWT_EXTENSION Ext,
    _In_ PCWSTR Name,
    _In_ ULONG Value)
{
    HANDLE Key;
    UNICODE_STRING ValueName;
    NTSTATUS Status;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL || Ext->PhysicalDevice == NULL)
        return;

    Status = IoOpenDeviceRegistryKey(Ext->PhysicalDevice, PLUGPLAY_REGKEY_DRIVER,
                                     KEY_SET_VALUE, &Key);
    if (!NT_SUCCESS(Status))
        return;
    RtlInitUnicodeString(&ValueName, Name);
    (VOID)ZwSetValueKey(Key, &ValueName, 0, REG_DWORD, &Value, sizeof(Value));
    ZwClose(Key);
}

static
VOID
CywtDiag(
    _In_ PCYWT_EXTENSION Ext,
    _In_ ULONG Stage,
    _In_ NTSTATUS Status)
{
    if (NT_SUCCESS(Status))
        CYWT_INFO("stage %lu ok", Stage);
    else
        CYWT_ERR("stage %lu failed 0x%08lx", Stage, (ULONG)Status);
    CywtDiagWriteUlong(Ext, L"DiagF1Stage", Stage);
    CywtDiagWriteUlong(Ext, L"DiagF1Status", (ULONG)Status);
    if (!NT_SUCCESS(Status))
        Ext->Info.LastStatus = Status;
}

static
ULONG
CywtReadParameter(
    _In_ PCYWT_EXTENSION Ext,
    _In_ PCWSTR Name,
    _In_ ULONG Default)
{
    HANDLE Key;
    UNICODE_STRING ValueName;
    UCHAR Buffer[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    PKEY_VALUE_PARTIAL_INFORMATION Info = (PKEY_VALUE_PARTIAL_INFORMATION)Buffer;
    ULONG Length;
    ULONG Value = Default;
    NTSTATUS Status;

    Status = IoOpenDeviceRegistryKey(Ext->PhysicalDevice, PLUGPLAY_REGKEY_DRIVER,
                                     KEY_QUERY_VALUE, &Key);
    if (!NT_SUCCESS(Status))
        return Default;
    RtlInitUnicodeString(&ValueName, Name);
    Status = ZwQueryValueKey(Key, &ValueName, KeyValuePartialInformation,
                             Info, sizeof(Buffer), &Length);
    if (NT_SUCCESS(Status) && Info->Type == REG_DWORD && Info->DataLength == sizeof(ULONG))
        RtlCopyMemory(&Value, Info->Data, sizeof(ULONG));
    ZwClose(Key);
    return Value;
}

/* ------------------------------------------------------------------------ */

static
NTSTATUS
CywtSynchronousCompletion(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP Irp,
    _In_reads_opt_(_Inexpressible_("varies")) PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    UNREFERENCED_PARAMETER(Irp);

    KeSetEvent((PKEVENT)Context, IO_NO_INCREMENT, FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

static
NTSTATUS
CywtForwardSynchronously(
    _In_ PCYWT_EXTENSION Ext,
    _Inout_ PIRP Irp)
{
    KEVENT Event;
    NTSTATUS Status;

    KeInitializeEvent(&Event, NotificationEvent, FALSE);
    IoCopyCurrentIrpStackLocationToNext(Irp);
    IoSetCompletionRoutine(Irp, CywtSynchronousCompletion, &Event, TRUE, TRUE, TRUE);
    Status = IoCallDriver(Ext->LowerDevice, Irp);
    if (Status == STATUS_PENDING)
    {
        KeWaitForSingleObject(&Event, Executive, KernelMode, FALSE, NULL);
        Status = Irp->IoStatus.Status;
    }
    return Status;
}

static
NTSTATUS
CywtReleaseRemoveLock(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP Irp,
    _In_reads_opt_(_Inexpressible_("varies")) PVOID Context)
{
    PCYWT_EXTENSION Ext = Context;

    UNREFERENCED_PARAMETER(DeviceObject);

    if (Irp->PendingReturned)
        IoMarkIrpPending(Irp);
    IoReleaseRemoveLock(&Ext->RemoveLock, Irp);
    return STATUS_CONTINUE_COMPLETION;
}

static
NTSTATUS
CywtForwardWithRemoveLock(
    _In_ PCYWT_EXTENSION Ext,
    _Inout_ PIRP Irp,
    _In_ BOOLEAN PowerIrp)
{
    IoCopyCurrentIrpStackLocationToNext(Irp);
    IoSetCompletionRoutine(Irp, CywtReleaseRemoveLock, Ext, TRUE, TRUE, TRUE);
    return PowerIrp ? PoCallDriver(Ext->LowerDevice, Irp) :
                      IoCallDriver(Ext->LowerDevice, Irp);
}

/* sdbus card-interrupt callback for function 1 (DISPATCH_LEVEL). */
static SDBUS_CALLBACK_ROUTINE CywtCardInterrupt;

static
VOID
CywtCardInterrupt(
    _In_ PVOID CallbackRoutineContext,
    _In_ ULONG InterruptType)
{
    PCYWT_EXTENSION Ext = CallbackRoutineContext;
    KIRQL OldIrql;
    BOOLEAN Delivered = FALSE;

    UNREFERENCED_PARAMETER(InterruptType);

    InterlockedIncrement(&Ext->InterruptsSeen);
    KeAcquireSpinLock(&Ext->InterruptLock, &OldIrql);
    if (Ext->InterruptCallback != NULL)
    {
        Ext->InterruptCallback(Ext->InterruptContext);
        Delivered = TRUE;
    }
    KeReleaseSpinLock(&Ext->InterruptLock, OldIrql);

    /* Nobody to service it: re-arm so sdbus does not keep card IRQs masked. */
    if (!Delivered && Ext->SdBus.AcknowledgeInterrupt != NULL)
        (VOID)Ext->SdBus.AcknowledgeInterrupt(Ext->SdBus.Context);
}

static
NTSTATUS
CywtInitializeInterface(
    _Inout_ PCYWT_EXTENSION Ext,
    _In_ BOOLEAN Interrupts)
{
    SDBUS_INTERFACE_PARAMETERS Params;
    NTSTATUS Status;

    if (!Ext->SdBusOpened || Ext->SdBus.InitializeInterface == NULL)
        return STATUS_DEVICE_NOT_READY;

    RtlZeroMemory(&Params, sizeof(Params));
    Params.Size = sizeof(Params);
    Params.SdioFlags = SDIO_FLAG_DO_NOT_MANAGE_IO_ENABLE;
    Params.TargetObject = Ext->LowerDevice;
    Params.DeviceGeneratesInterrupts = Interrupts;
    Params.CallbackAtDpcLevel = TRUE;
    Params.CallbackRoutine = Interrupts ? CywtCardInterrupt : NULL;
    Params.CallbackRoutineContext = Interrupts ? Ext : NULL;
    Status = Ext->SdBus.InitializeInterface(Ext->SdBus.Context, &Params);
    if (NT_SUCCESS(Status))
        Ext->InterruptRegistered = Interrupts;
    return Status;
}

static
VOID
CywtDisconnectInterrupt(
    _Inout_ PCYWT_EXTENSION Ext)
{
    KIRQL OldIrql;

    KeAcquireSpinLock(&Ext->InterruptLock, &OldIrql);
    Ext->InterruptCallback = NULL;
    Ext->InterruptContext = NULL;
    KeReleaseSpinLock(&Ext->InterruptLock, OldIrql);

    if (Ext->InterruptRegistered)
        (VOID)CywtInitializeInterface(Ext, FALSE);
}

static
VOID
CywtCloseBus(
    _Inout_ PCYWT_EXTENSION Ext)
{
    if (Ext->SdBusOpened && Ext->SdBus.InterfaceDereference != NULL)
        Ext->SdBus.InterfaceDereference(Ext->SdBus.Context);

    Ext->SdBusOpened = FALSE;
    Ext->InterruptRegistered = FALSE;
    RtlZeroMemory(&Ext->SdBus, sizeof(Ext->SdBus));
}

static
NTSTATUS
CywtDirectByte(
    _In_ PCYWT_EXTENSION Ext,
    _In_ UCHAR Function,
    _In_ BOOLEAN Write,
    _In_ ULONG Address,
    _Inout_ PUCHAR Value,
    _Out_opt_ PUCHAR R5)
{
    return CywSdCmd52(Ext->SdBus.Context, Function, Write, Address, *Value,
                      Write ? NULL : Value, R5);
}

static
NTSTATUS
CywtSetControlFunctionEnabled(
    _Inout_ PCYWT_EXTENSION Ext,
    _In_ BOOLEAN Enable)
{
    UCHAR IoEnable = 0;
    UCHAR IoReady = 0;
    UCHAR FunctionBit = (UCHAR)(1U << Ext->FunctionNumber);
    ULONGLONG Deadline;
    NTSTATUS Status;

    Status = CywtDirectByte(Ext, 0, FALSE, CYWT_CCCR_IO_ENABLE, &IoEnable, NULL);
    if (!NT_SUCCESS(Status))
        return Status;

    if (Enable)
        IoEnable |= FunctionBit;
    else
        IoEnable &= (UCHAR)~FunctionBit;
    Status = CywtDirectByte(Ext, 0, TRUE, CYWT_CCCR_IO_ENABLE, &IoEnable, NULL);
    if (!NT_SUCCESS(Status))
        return Status;

    if (!Enable)
    {
        Ext->ControlFunctionEnabled = FALSE;
        return STATUS_SUCCESS;
    }

    Deadline = CywNowMs() + Ext->F1EnableTimeoutMs;
    for (;;)
    {
        Status = CywtDirectByte(Ext, 0, FALSE, CYWT_CCCR_IO_READY, &IoReady, NULL);
        if (!NT_SUCCESS(Status))
            break;
        if (IoReady & FunctionBit)
        {
            Ext->ControlFunctionEnabled = TRUE;
            return STATUS_SUCCESS;
        }
        if (CywNowMs() >= Deadline)
        {
            Status = STATUS_IO_TIMEOUT;
            break;
        }
        CywSleepMs(1);
    }

    IoEnable &= (UCHAR)~FunctionBit;
    (VOID)CywtDirectByte(Ext, 0, TRUE, CYWT_CCCR_IO_ENABLE, &IoEnable, NULL);
    return Status;
}

static
NTSTATUS
CywtInitializeControlFunction(
    _Inout_ PCYWT_EXTENSION Ext)
{
    USHORT BlockSize = (Ext->FunctionNumber == CYWT_FUNCTION_RADIO) ?
                       CYWT_RADIO_BLOCK_SIZE : CYWT_CONTROL_BLOCK_SIZE;
    USHORT Readback = 0;
    NTSTATUS Status;

    /* Let sdbus program FBRn block size *and* remember it for CMD53. */
    if (Ext->Info.HostBlockLength != 0 && BlockSize > Ext->Info.HostBlockLength)
        BlockSize = (USHORT)Ext->Info.HostBlockLength;
    Status = CywSdProperty(Ext->SdBus.Context, TRUE, SDP_FUNCTION_BLOCK_LENGTH,
                           &BlockSize, sizeof(BlockSize));
    if (!NT_SUCCESS(Status))
    {
        CYWT_ERR("SDP_FUNCTION_BLOCK_LENGTH(%u) failed 0x%08lx", BlockSize, (ULONG)Status);
        return Status;
    }
    if (NT_SUCCESS(CywSdProperty(Ext->SdBus.Context, FALSE, SDP_FUNCTION_BLOCK_LENGTH,
                                 &Readback, sizeof(Readback))))
    {
        Ext->Info.FunctionBlockSize = Readback;
    }

    Status = CywtSetControlFunctionEnabled(Ext, TRUE);
    CywtDiag(Ext, NT_SUCCESS(Status) ? CYWT_STAGE_F1_ENABLED : CYWT_STAGE_STARTED, Status);
    return Status;
}

static
VOID
CywtQueryBusInfo(
    _Inout_ PCYWT_EXTENSION Ext)
{
    USHORT Value16 = 0;
    UCHAR Value8 = 0;
    ULONG Value32 = 0;
    DEVPROPTYPE Type;
    ULONG Required = 0;

    if (NT_SUCCESS(CywSdProperty(Ext->SdBus.Context, FALSE, SDP_BUS_DRIVER_VERSION,
                                 &Value16, sizeof(Value16))))
        Ext->Info.BusDriverVersion = Value16;
    Value16 = 0;
    if (NT_SUCCESS(CywSdProperty(Ext->SdBus.Context, FALSE, SDP_HOST_BLOCK_LENGTH,
                                 &Value16, sizeof(Value16))))
        Ext->Info.HostBlockLength = Value16;
    if (NT_SUCCESS(CywSdProperty(Ext->SdBus.Context, FALSE, SDP_BUS_WIDTH,
                                 &Value8, sizeof(Value8))))
        Ext->Info.BusWidth = Value8;
    if (NT_SUCCESS(CywSdProperty(Ext->SdBus.Context, FALSE, SDP_BUS_CLOCK,
                                 &Value32, sizeof(Value32))))
        Ext->Info.BusClockKHz = Value32;

    RtlZeroMemory(Ext->Info.ParentInstanceId, sizeof(Ext->Info.ParentInstanceId));
    (VOID)IoGetDevicePropertyData(Ext->PhysicalDevice, &CywtDevpkeyDeviceParent, 0, 0,
                                  sizeof(Ext->Info.ParentInstanceId) - sizeof(WCHAR),
                                  Ext->Info.ParentInstanceId, &Required, &Type);

    CYWT_INFO("sdbus ver 0x%lx host-blk %lu width %lu clock %lu",
              Ext->Info.BusDriverVersion, Ext->Info.HostBlockLength,
              Ext->Info.BusWidth, Ext->Info.BusClockKHz);
}

static
NTSTATUS
CywtStartHardware(
    _Inout_ PCYWT_EXTENSION Ext)
{
    UCHAR FunctionNumber = 0;
    NTSTATUS Status;

    Ext->F1EnableTimeoutMs = CywtReadParameter(Ext, L"F1EnableTimeoutMs",
                                               CYWT_F1_ENABLE_TIMEOUT_MS);
    if (Ext->F1EnableTimeoutMs < 10 || Ext->F1EnableTimeoutMs > 30000)
        Ext->F1EnableTimeoutMs = CYWT_F1_ENABLE_TIMEOUT_MS;

    Status = SdBusOpenInterface(Ext->PhysicalDevice, &Ext->SdBus,
                                sizeof(Ext->SdBus), SDBUS_INTERFACE_VERSION);
    CywtDiag(Ext, CYWT_STAGE_SDBUS_OPEN, Status);
    if (!NT_SUCCESS(Status))
        return Status;
    Ext->SdBusOpened = TRUE;

    Status = CywtInitializeInterface(Ext, FALSE);
    if (!NT_SUCCESS(Status))
    {
        /* Not fatal: older sdbus versions accept requests without it. */
        CYWT_ERR("InitializeInterface failed 0x%08lx (continuing)", (ULONG)Status);
    }

    Status = CywSdProperty(Ext->SdBus.Context, FALSE, SDP_FUNCTION_NUMBER,
                           &FunctionNumber, sizeof(FunctionNumber));
    if (!NT_SUCCESS(Status))
        goto Failure;

    if (!CYWT_IS_CONTROL(FunctionNumber) &&
        FunctionNumber != CYWT_FUNCTION_COMPANION)
    {
        Status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto Failure;
    }

    Ext->FunctionNumber = FunctionNumber;
    Ext->Info.FunctionNumber = FunctionNumber;
    CywtQueryBusInfo(Ext);
    Ext->Started = TRUE;
    if (CYWT_IS_CONTROL(FunctionNumber))
    {
        Status = IoSetDeviceInterfaceState(&Ext->InterfaceName, TRUE);
        if (!NT_SUCCESS(Status))
            goto Failure;
        Ext->InterfaceEnabled = TRUE;
    }

    CywtDiag(Ext, CYWT_STAGE_STARTED, STATUS_SUCCESS);
    CYWT_INFO("started function %u", FunctionNumber);
    return STATUS_SUCCESS;

Failure:
    CywtDiag(Ext, CYWT_STAGE_STARTED, Status);
    Ext->Started = FALSE;
    Ext->FunctionNumber = 0;
    CywtCloseBus(Ext);
    return Status;
}

static
VOID
CywtStopHardware(
    _Inout_ PCYWT_EXTENSION Ext,
    _In_ BOOLEAN DeviceGone)
{
    Ext->Started = FALSE;

    KeWaitForSingleObject(&Ext->TransferLock, Executive, KernelMode, FALSE, NULL);
    CywtDisconnectInterrupt(Ext);
    if (Ext->InterfaceEnabled)
    {
        (VOID)IoSetDeviceInterfaceState(&Ext->InterfaceName, FALSE);
        Ext->InterfaceEnabled = FALSE;
    }
    /* After surprise removal the card is gone; touching CCCR would only time out. */
    if (Ext->ControlFunctionEnabled && Ext->SdBusOpened && !DeviceGone)
        (VOID)CywtSetControlFunctionEnabled(Ext, FALSE);
    Ext->ControlFunctionEnabled = FALSE;
    CywtCloseBus(Ext);
    Ext->FunctionNumber = 0;
    KeReleaseMutex(&Ext->TransferLock, FALSE);
}

static
NTSTATUS
CywtValidateTransfer(
    _In_ PCYW43455_SDIO_TRANSFER Transfer,
    _In_ ULONG InputLength,
    _In_ ULONG OutputLength,
    _Out_ PULONG RequiredLength)
{
    ULONG Flags;
    ULONG Count;

    *RequiredLength = 0;
    if (Transfer == NULL ||
        InputLength < CYW43455_SDIO_TRANSFER_HEADER_SIZE ||
        Transfer->Version != CYW43455_SDIO_TRANSPORT_VERSION ||
        Transfer->Size != CYW43455_SDIO_TRANSFER_HEADER_SIZE)
    {
        return STATUS_INVALID_PARAMETER;
    }

    Flags = Transfer->Flags;
    if ((Flags & ~CYW43455_SDIO_TRANSFER_VALID_FLAGS) != 0 ||
        Transfer->Length == 0 ||
        Transfer->Length > CYW43455_SDIO_MAX_TRANSFER ||
        Transfer->Address > CYW_SD_MAX_ADDRESS)
    {
        return STATUS_INVALID_PARAMETER;
    }

    *RequiredLength = CYW43455_SDIO_TRANSFER_SIZE(Transfer->Length);
    if (Flags & CYW43455_SDIO_TRANSFER_WRITE)
    {
        if (InputLength < *RequiredLength)
            return STATUS_BUFFER_TOO_SMALL;
    }
    else if (OutputLength < *RequiredLength)
    {
        return STATUS_BUFFER_TOO_SMALL;
    }

    if (Flags & CYW43455_SDIO_TRANSFER_DIRECT)
    {
        if (Transfer->Length != sizeof(UCHAR) || Transfer->BlockSize != 0 ||
            (Flags & (CYW43455_SDIO_TRANSFER_BLOCK_MODE |
                      CYW43455_SDIO_TRANSFER_INCREMENT)) != 0)
        {
            return STATUS_INVALID_PARAMETER;
        }
        return STATUS_SUCCESS;
    }

    if (Flags & CYW43455_SDIO_TRANSFER_BLOCK_MODE)
    {
        if (Transfer->BlockSize == 0 || Transfer->BlockSize > CYW_SD_MAX_BLOCK_SIZE ||
            (Transfer->Length % Transfer->BlockSize) != 0)
        {
            return STATUS_INVALID_PARAMETER;
        }
        Count = Transfer->Length / Transfer->BlockSize;
    }
    else
    {
        if (Transfer->BlockSize != 0)
            return STATUS_INVALID_PARAMETER;
        Count = Transfer->Length;
    }

    if (Count == 0 ||
        Count > ((Flags & CYW43455_SDIO_TRANSFER_BLOCK_MODE) ?
                     CYW_SD_MAX_BLOCK_COUNT : CYW_SD_MAX_BYTE_COUNT) ||
        ((Flags & CYW43455_SDIO_TRANSFER_INCREMENT) != 0 &&
         Transfer->Length - 1 > CYW_SD_MAX_ADDRESS - Transfer->Address))
    {
        return STATUS_INVALID_PARAMETER;
    }

    return STATUS_SUCCESS;
}

static
NTSTATUS
CywtSubmitTransfer(
    _In_ PCYWT_EXTENSION Ext,
    _Inout_ PCYW43455_SDIO_TRANSFER Transfer)
{
    PMDL Mdl;
    NTSTATUS Status;
    UCHAR R5 = 0;
    BOOLEAN Write = (Transfer->Flags & CYW43455_SDIO_TRANSFER_WRITE) != 0;

    if (Transfer->Flags & CYW43455_SDIO_TRANSFER_DIRECT)
    {
        Status = CywtDirectByte(Ext, (UCHAR)Ext->FunctionNumber, Write,
                                Transfer->Address, &Transfer->Data[0], &R5);
    }
    else
    {
        Mdl = IoAllocateMdl(Transfer->Data, Transfer->Length, FALSE, FALSE, NULL);
        if (Mdl == NULL)
            return STATUS_INSUFFICIENT_RESOURCES;
        MmBuildMdlForNonPagedPool(Mdl);

        Status = CywSdCmd53(Ext->SdBus.Context, (UCHAR)Ext->FunctionNumber, Write,
                            Transfer->Address,
                            (Transfer->Flags & CYW43455_SDIO_TRANSFER_INCREMENT) != 0,
                            (Transfer->Flags & CYW43455_SDIO_TRANSFER_BLOCK_MODE) != 0,
                            Transfer->BlockSize, Mdl, Transfer->Length, &R5);
        IoFreeMdl(Mdl);
    }

    Transfer->R5Flags = R5;
    if (!NT_SUCCESS(Status))
    {
        Ext->Info.LastStatus = Status;
        if (R5 & CYW_R5_ERROR_MASK)
            Ext->Info.LastR5Flags = R5;
    }
    return Status;
}

static
NTSTATUS
CywtCreateClose(
    _In_ PDEVICE_OBJECT DeviceObject,
    _Inout_ PIRP Irp)
{
    PCYWT_EXTENSION Ext = DeviceObject->DeviceExtension;
    PIO_STACK_LOCATION Stack = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS Status;

    Status = IoAcquireRemoveLock(&Ext->RemoveLock, Irp);
    if (NT_SUCCESS(Status))
    {
        if (Stack->MajorFunction == IRP_MJ_CREATE)
        {
            KeWaitForSingleObject(&Ext->TransferLock, Executive, KernelMode, FALSE, NULL);
            if (!Ext->Started || !Ext->SdBusOpened ||
                !CYWT_IS_CONTROL(Ext->FunctionNumber))
            {
                Status = STATUS_DEVICE_NOT_READY;
            }
            else
            {
                if (Ext->OpenCount == 0)
                    Status = CywtInitializeControlFunction(Ext);
                if (NT_SUCCESS(Status))
                {
                    Stack->FileObject->FsContext = Ext;
                    InterlockedIncrement(&Ext->OpenCount);
                }
            }
            KeReleaseMutex(&Ext->TransferLock, FALSE);
        }
        else if (Stack->MajorFunction == IRP_MJ_CLOSE &&
                 Stack->FileObject->FsContext == Ext)
        {
            KeWaitForSingleObject(&Ext->TransferLock, Executive, KernelMode, FALSE, NULL);
            Stack->FileObject->FsContext = NULL;
            if (InterlockedDecrement(&Ext->OpenCount) == 0)
            {
                /* The miniport is gone: never call into it again. */
                CywtDisconnectInterrupt(Ext);
                if (Ext->ControlFunctionEnabled && Ext->SdBusOpened)
                {
                    NTSTATUS DisableStatus = CywtSetControlFunctionEnabled(Ext, FALSE);
                    CywtDiag(Ext, CYWT_STAGE_F1_DISABLED, DisableStatus);
                }
            }
            KeReleaseMutex(&Ext->TransferLock, FALSE);
            Status = STATUS_SUCCESS;
        }
        else
        {
            Status = STATUS_SUCCESS;
        }
        IoReleaseRemoveLock(&Ext->RemoveLock, Irp);
    }

    Irp->IoStatus.Status = Status;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return Status;
}

static
NTSTATUS
CywtInternalDeviceControl(
    _In_ PDEVICE_OBJECT DeviceObject,
    _Inout_ PIRP Irp)
{
    PCYWT_EXTENSION Ext = DeviceObject->DeviceExtension;
    PIO_STACK_LOCATION Stack = IoGetCurrentIrpStackLocation(Irp);
    PVOID Buffer = Irp->AssociatedIrp.SystemBuffer;
    ULONG InLength = Stack->Parameters.DeviceIoControl.InputBufferLength;
    ULONG OutLength = Stack->Parameters.DeviceIoControl.OutputBufferLength;
    ULONG RequiredLength = 0;
    ULONG_PTR Information = 0;
    NTSTATUS Status;

    Status = IoAcquireRemoveLock(&Ext->RemoveLock, Irp);
    if (!NT_SUCCESS(Status))
        goto Complete;

    if (KeGetCurrentIrql() > APC_LEVEL)
    {
        Status = STATUS_INVALID_DEVICE_STATE;
        goto Release;
    }

    switch (Stack->Parameters.DeviceIoControl.IoControlCode)
    {
        case IOCTL_CYW43455_SDIO_TRANSFER:
        {
            PCYW43455_SDIO_TRANSFER Transfer = Buffer;

            Status = CywtValidateTransfer(Transfer, InLength, OutLength, &RequiredLength);
            if (!NT_SUCCESS(Status))
                break;
            KeWaitForSingleObject(&Ext->TransferLock, Executive, KernelMode, FALSE, NULL);
            if (!Ext->Started || !Ext->SdBusOpened ||
                !CYWT_IS_CONTROL(Ext->FunctionNumber))
            {
                Status = STATUS_DEVICE_NOT_READY;
            }
            else
            {
                Status = CywtSubmitTransfer(Ext, Transfer);
            }
            KeReleaseMutex(&Ext->TransferLock, FALSE);
            /* The header (with R5 flags) is always returned when there is room. */
            if (OutLength >= CYW43455_SDIO_TRANSFER_HEADER_SIZE)
            {
                Information = (NT_SUCCESS(Status) &&
                               !(Transfer->Flags & CYW43455_SDIO_TRANSFER_WRITE)) ?
                              RequiredLength : CYW43455_SDIO_TRANSFER_HEADER_SIZE;
            }
            /* Buffered IOCTLs only copy back on success; keep failures cheap. */
            break;
        }

        case IOCTL_CYW43455_SDIO_GET_INFO:
            if (OutLength < sizeof(CYW43455_SDIO_INFO) || Buffer == NULL)
            {
                Status = STATUS_BUFFER_TOO_SMALL;
                break;
            }
            Ext->Info.Version = CYW43455_SDIO_TRANSPORT_VERSION;
            Ext->Info.Size = sizeof(CYW43455_SDIO_INFO);
            Ext->Info.InterruptsSeen = (ULONG)Ext->InterruptsSeen;
            RtlCopyMemory(Buffer, &Ext->Info, sizeof(CYW43455_SDIO_INFO));
            Information = sizeof(CYW43455_SDIO_INFO);
            Status = STATUS_SUCCESS;
            break;

        case IOCTL_CYW43455_SDIO_CONNECT_INTERRUPT:
        {
            PCYW43455_SDIO_CONNECT_INTERRUPT Connect = Buffer;
            KIRQL OldIrql;

            if (InLength < sizeof(*Connect) || Connect == NULL ||
                Connect->Version != CYW43455_SDIO_TRANSPORT_VERSION ||
                Connect->Size != sizeof(*Connect) || Connect->Callback == NULL)
            {
                Status = STATUS_INVALID_PARAMETER;
                break;
            }
            KeWaitForSingleObject(&Ext->TransferLock, Executive, KernelMode, FALSE, NULL);
            if (!Ext->Started || !Ext->SdBusOpened)
            {
                Status = STATUS_DEVICE_NOT_READY;
            }
            else
            {
                KeAcquireSpinLock(&Ext->InterruptLock, &OldIrql);
                Ext->InterruptCallback = Connect->Callback;
                Ext->InterruptContext = Connect->Context;
                KeReleaseSpinLock(&Ext->InterruptLock, OldIrql);
                Status = CywtInitializeInterface(Ext, TRUE);
                if (!NT_SUCCESS(Status))
                {
                    KeAcquireSpinLock(&Ext->InterruptLock, &OldIrql);
                    Ext->InterruptCallback = NULL;
                    Ext->InterruptContext = NULL;
                    KeReleaseSpinLock(&Ext->InterruptLock, OldIrql);
                }
            }
            KeReleaseMutex(&Ext->TransferLock, FALSE);
            break;
        }

        case IOCTL_CYW43455_SDIO_DISCONNECT_INTERRUPT:
            KeWaitForSingleObject(&Ext->TransferLock, Executive, KernelMode, FALSE, NULL);
            CywtDisconnectInterrupt(Ext);
            KeReleaseMutex(&Ext->TransferLock, FALSE);
            Status = STATUS_SUCCESS;
            break;

        case IOCTL_CYW43455_SDIO_ACK_INTERRUPT:
            if (Ext->SdBusOpened && Ext->SdBus.AcknowledgeInterrupt != NULL)
                Status = Ext->SdBus.AcknowledgeInterrupt(Ext->SdBus.Context);
            else
                Status = STATUS_DEVICE_NOT_READY;
            break;

        default:
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;
    }

Release:
    IoReleaseRemoveLock(&Ext->RemoveLock, Irp);

Complete:
    Irp->IoStatus.Status = Status;
    Irp->IoStatus.Information = Information;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return Status;
}

static
NTSTATUS
CywtPnp(
    _In_ PDEVICE_OBJECT DeviceObject,
    _Inout_ PIRP Irp)
{
    PCYWT_EXTENSION Ext = DeviceObject->DeviceExtension;
    PIO_STACK_LOCATION Stack = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS Status;

    Status = IoAcquireRemoveLock(&Ext->RemoveLock, Irp);
    if (!NT_SUCCESS(Status))
    {
        Irp->IoStatus.Status = Status;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return Status;
    }

    switch (Stack->MinorFunction)
    {
        case IRP_MN_START_DEVICE:
            Status = CywtForwardSynchronously(Ext, Irp);
            if (NT_SUCCESS(Status))
                Status = CywtStartHardware(Ext);
            IoReleaseRemoveLock(&Ext->RemoveLock, Irp);
            Irp->IoStatus.Status = Status;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return Status;

        case IRP_MN_QUERY_STOP_DEVICE:
        case IRP_MN_QUERY_REMOVE_DEVICE:
            /* The miniport on FN_2 holds us open; it must go first. */
            if (Ext->OpenCount != 0)
            {
                IoReleaseRemoveLock(&Ext->RemoveLock, Irp);
                Irp->IoStatus.Status = STATUS_DEVICE_BUSY;
                IoCompleteRequest(Irp, IO_NO_INCREMENT);
                return STATUS_DEVICE_BUSY;
            }
            /* sdbus contract: dereference the interface before passing down. */
            CywtStopHardware(Ext, FALSE);
            Irp->IoStatus.Status = STATUS_SUCCESS;
            break;

        case IRP_MN_CANCEL_STOP_DEVICE:
        case IRP_MN_CANCEL_REMOVE_DEVICE:
            Status = CywtForwardSynchronously(Ext, Irp);
            if (NT_SUCCESS(Status) && !Ext->Started)
                (VOID)CywtStartHardware(Ext);
            IoReleaseRemoveLock(&Ext->RemoveLock, Irp);
            Irp->IoStatus.Status = STATUS_SUCCESS;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return STATUS_SUCCESS;

        case IRP_MN_STOP_DEVICE:
            CywtStopHardware(Ext, FALSE);
            Irp->IoStatus.Status = STATUS_SUCCESS;
            break;

        case IRP_MN_SURPRISE_REMOVAL:
            CywtStopHardware(Ext, TRUE);
            Irp->IoStatus.Status = STATUS_SUCCESS;
            break;

        case IRP_MN_QUERY_PNP_DEVICE_STATE:
            if (Ext->OpenCount != 0)
                Irp->IoStatus.Information |= PNP_DEVICE_NOT_DISABLEABLE;
            break;

        case IRP_MN_REMOVE_DEVICE:
            CywtStopHardware(Ext, FALSE);
            IoReleaseRemoveLockAndWait(&Ext->RemoveLock, Irp);
            Irp->IoStatus.Status = STATUS_SUCCESS;
            IoSkipCurrentIrpStackLocation(Irp);
            Status = IoCallDriver(Ext->LowerDevice, Irp);
            IoDetachDevice(Ext->LowerDevice);
            RtlFreeUnicodeString(&Ext->InterfaceName);
            IoDeleteDevice(DeviceObject);
            return Status;

        default:
            break;
    }

    return CywtForwardWithRemoveLock(Ext, Irp, FALSE);
}

static
NTSTATUS
CywtPower(
    _In_ PDEVICE_OBJECT DeviceObject,
    _Inout_ PIRP Irp)
{
    PCYWT_EXTENSION Ext = DeviceObject->DeviceExtension;
    NTSTATUS Status;

    Status = IoAcquireRemoveLock(&Ext->RemoveLock, Irp);
    PoStartNextPowerIrp(Irp);
    if (!NT_SUCCESS(Status))
    {
        Irp->IoStatus.Status = Status;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return Status;
    }

    return CywtForwardWithRemoveLock(Ext, Irp, TRUE);
}

static
NTSTATUS
CywtPassThrough(
    _In_ PDEVICE_OBJECT DeviceObject,
    _Inout_ PIRP Irp)
{
    PCYWT_EXTENSION Ext = DeviceObject->DeviceExtension;
    NTSTATUS Status;

    Status = IoAcquireRemoveLock(&Ext->RemoveLock, Irp);
    if (!NT_SUCCESS(Status))
    {
        Irp->IoStatus.Status = Status;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return Status;
    }

    return CywtForwardWithRemoveLock(Ext, Irp, FALSE);
}

static
NTSTATUS
CywtUnsupported(
    _In_ PDEVICE_OBJECT DeviceObject,
    _Inout_ PIRP Irp)
{
    UNREFERENCED_PARAMETER(DeviceObject);

    Irp->IoStatus.Status = STATUS_INVALID_DEVICE_REQUEST;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_INVALID_DEVICE_REQUEST;
}

static
NTSTATUS
CywtAddDevice(
    _In_ PDRIVER_OBJECT DriverObject,
    _In_ PDEVICE_OBJECT PhysicalDeviceObject)
{
    PCYWT_EXTENSION Ext;
    PDEVICE_OBJECT DeviceObject;
    NTSTATUS Status;

    Status = IoCreateDevice(DriverObject, sizeof(*Ext), NULL, FILE_DEVICE_NETWORK,
                            FILE_DEVICE_SECURE_OPEN, FALSE, &DeviceObject);
    if (!NT_SUCCESS(Status))
        return Status;

    Ext = DeviceObject->DeviceExtension;
    RtlZeroMemory(Ext, sizeof(*Ext));
    Ext->Self = DeviceObject;
    Ext->PhysicalDevice = PhysicalDeviceObject;
    Ext->F1EnableTimeoutMs = CYWT_F1_ENABLE_TIMEOUT_MS;
    IoInitializeRemoveLock(&Ext->RemoveLock, CYWT_TAG, 0, 0);
    KeInitializeMutex(&Ext->TransferLock, 0);
    KeInitializeSpinLock(&Ext->InterruptLock);

    Status = IoRegisterDeviceInterface(PhysicalDeviceObject,
                                       &GUID_DEVINTERFACE_CYW43455_SDIO_CONTROL,
                                       NULL, &Ext->InterfaceName);
    if (!NT_SUCCESS(Status))
    {
        IoDeleteDevice(DeviceObject);
        return Status;
    }

    Status = IoAttachDeviceToDeviceStackSafe(DeviceObject, PhysicalDeviceObject,
                                              &Ext->LowerDevice);
    if (!NT_SUCCESS(Status))
    {
        RtlFreeUnicodeString(&Ext->InterfaceName);
        IoDeleteDevice(DeviceObject);
        return Status;
    }

    DeviceObject->Flags |= DO_BUFFERED_IO;
    if (Ext->LowerDevice->Flags & DO_POWER_PAGABLE)
        DeviceObject->Flags |= DO_POWER_PAGABLE;
    DeviceObject->Flags &= ~DO_DEVICE_INITIALIZING;
    CywtDiag(Ext, CYWT_STAGE_ADD_DEVICE, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

static
VOID
CywtUnload(
    _In_ PDRIVER_OBJECT DriverObject)
{
    UNREFERENCED_PARAMETER(DriverObject);
}

NTSTATUS
DriverEntry(
    _In_ PDRIVER_OBJECT DriverObject,
    _In_ PUNICODE_STRING RegistryPath)
{
    ULONG Index;

    UNREFERENCED_PARAMETER(RegistryPath);

    for (Index = 0; Index <= IRP_MJ_MAXIMUM_FUNCTION; Index++)
        DriverObject->MajorFunction[Index] = CywtUnsupported;
    DriverObject->MajorFunction[IRP_MJ_CREATE] = CywtCreateClose;
    DriverObject->MajorFunction[IRP_MJ_CLOSE] = CywtCreateClose;
    DriverObject->MajorFunction[IRP_MJ_CLEANUP] = CywtCreateClose;
    DriverObject->MajorFunction[IRP_MJ_INTERNAL_DEVICE_CONTROL] = CywtInternalDeviceControl;
    DriverObject->MajorFunction[IRP_MJ_PNP] = CywtPnp;
    DriverObject->MajorFunction[IRP_MJ_POWER] = CywtPower;
    DriverObject->MajorFunction[IRP_MJ_SYSTEM_CONTROL] = CywtPassThrough;
    DriverObject->DriverExtension->AddDevice = CywtAddDevice;
    DriverObject->DriverUnload = CywtUnload;
    CYWT_INFO("DriverEntry%s", "");
    return STATUS_SUCCESS;
}
