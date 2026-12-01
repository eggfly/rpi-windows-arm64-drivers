/*
 * PROJECT:     CYW43455 Native 802.11 Miniport (Windows port)
 * LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
 * PURPOSE:     SDIO transport: CMD52/CMD53, backplane window, RAM read/write
 * COPYRIGHT:   Copyright 2026 Ahmed ARIF <arif.ing@outlook.com>
 *              Windows/WDK port 2026, CYW43455 Windows ARM64 port contributors
 *
 * Function routing on Microsoft sdbus:
 *   F0 (CCCR/FBR) and F2 (WLAN FIFO)  -> our own SDBUS interface (FN_2 PDO)
 *   F1 (backplane / SBSDIO registers)   -> cyw43455sdio.sys on FN_1 (IOCTL)
 * Every request is synchronous at PASSIVE_LEVEL, has a bounded retry count
 * (register accesses only, never FIFO data) and records the last failure for
 * the DiagSdioErr / DiagSdioErrInfo registry values.
 */

/* Instantiate GUID_DEVINTERFACE_CYW43455_SDIO_CONTROL in this object only. */
#include <ntddk.h>
#include <ndis.h>
#include <initguid.h>
#include "cyw43455.h"

/* DEVPKEY_Device_Parent {4340a6c5-93fa-4706-972c-7b648008a5a7}, 8 */
static const DEVPROPKEY CywDevpkeyDeviceParent =
{
    {0x4340a6c5, 0x93fa, 0x4706, {0x97, 0x2c, 0x7b, 0x64, 0x80, 0x08, 0xa5, 0xa7}},
    8
};

PVOID
CywAllocate(
    _In_ ULONG Size)
{
    /* Nonpaged, NX, zeroed; physical address is never assumed (< 4 GB is not
     * required): sdbus and the host controller driver own the DMA mapping. */
    return ExAllocatePool2(POOL_FLAG_NON_PAGED, Size, CYW_TAG);
}

VOID
CywFree(
    _In_opt_ PVOID Buffer)
{
    if (Buffer != NULL)
        ExFreePoolWithTag(Buffer, CYW_TAG);
}

static
VOID
CywSdioRecordError(
    _In_ PCYW_ADAPTER Adapter,
    _In_ NTSTATUS Status,
    _In_ UCHAR Function,
    _In_ BOOLEAN Cmd53,
    _In_ BOOLEAN Write,
    _In_ ULONG Address,
    _In_ UCHAR R5)
{
    Adapter->SdioErrorCount++;
    Adapter->LastSdioStatus = Status;
    Adapter->LastSdioInfo = ((ULONG)(Function & 7) << 28) |
                            ((Cmd53 ? 1UL : 0UL) << 27) |
                            ((Write ? 1UL : 0UL) << 26) |
                            ((ULONG)R5 << 17) |
                            (Address & CYW_SD_MAX_ADDRESS);
    if (Adapter->SdioErrorCount <= 16 || (Adapter->SdioErrorCount % 256) == 0)
    {
        CYW_ERR("SDIO F%u %s%s @0x%05lx failed 0x%08lx R5=0x%02x (errors=%lu)",
                Function, Cmd53 ? "CMD53 " : "CMD52 ", Write ? "write" : "read",
                Address, (ULONG)Status, R5, Adapter->SdioErrorCount);
    }
}

/* ------------------------------------------------------------------------ */
/* FN_1 transport discovery                                                 */
/* ------------------------------------------------------------------------ */

static
NTSTATUS
CywSdioIoctl(
    _In_ PCYW_ADAPTER Adapter,
    _In_ ULONG IoControlCode,
    _In_reads_bytes_opt_(InputLength) PVOID Input,
    _In_ ULONG InputLength,
    _Out_writes_bytes_opt_(OutputLength) PVOID Output,
    _In_ ULONG OutputLength,
    _Out_opt_ PULONG_PTR Information)
{
    IO_STATUS_BLOCK IoStatus;
    KEVENT Event;
    PIRP Irp;
    NTSTATUS Status;

    if (Information != NULL)
        *Information = 0;
    if (Adapter->SdioControlDeviceObject == NULL)
        return STATUS_DEVICE_NOT_CONNECTED;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;

    KeInitializeEvent(&Event, NotificationEvent, FALSE);
    Irp = IoBuildDeviceIoControlRequest(IoControlCode,
                                        Adapter->SdioControlDeviceObject,
                                        Input, InputLength,
                                        Output, OutputLength,
                                        TRUE, &Event, &IoStatus);
    if (Irp == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    IoGetNextIrpStackLocation(Irp)->FileObject = Adapter->SdioControlFileObject;

    Status = IoCallDriver(Adapter->SdioControlDeviceObject, Irp);
    if (Status == STATUS_PENDING)
    {
        KeWaitForSingleObject(&Event, Executive, KernelMode, FALSE, NULL);
        Status = IoStatus.Status;
    }
    if (Information != NULL && NT_SUCCESS(Status))
        *Information = IoStatus.Information;
    return Status;
}

static
NTSTATUS
CywSdioGetStringProperty(
    _In_ PDEVICE_OBJECT Pdo,
    _In_ const DEVPROPKEY *Key,
    _Out_writes_(Chars) PWCHAR Buffer,
    _In_ ULONG Chars)
{
    DEVPROPTYPE Type = 0;
    ULONG Required = 0;
    NTSTATUS Status;

    RtlZeroMemory(Buffer, Chars * sizeof(WCHAR));
    Status = IoGetDevicePropertyData(Pdo, Key, 0, 0, (Chars - 1) * sizeof(WCHAR),
                                     Buffer, &Required, &Type);
    if (NT_SUCCESS(Status) && Type != DEVPROP_TYPE_STRING)
        Status = STATUS_DEVICE_DATA_ERROR;
    Buffer[Chars - 1] = UNICODE_NULL;
    return Status;
}

static
NTSTATUS
CywSdioTryOpenControl(
    _Inout_ PCYW_ADAPTER Adapter,
    _In_z_ PCWSTR OurParent,
    _Out_ PULONG InterfacesSeen)
{
    PWSTR InterfaceList = NULL;
    PWSTR Cursor;
    NTSTATUS Status;
    PFILE_OBJECT Fallback = NULL;
    PDEVICE_OBJECT FallbackDevice = NULL;

    *InterfacesSeen = 0;
    Status = IoGetDeviceInterfaces(&GUID_DEVINTERFACE_CYW43455_SDIO_CONTROL, NULL, 0,
                                   &InterfaceList);
    if (!NT_SUCCESS(Status))
        return Status;

    Status = STATUS_DEVICE_NOT_CONNECTED;
    for (Cursor = InterfaceList; *Cursor != UNICODE_NULL; Cursor += wcslen(Cursor) + 1)
    {
        UNICODE_STRING InterfaceName;
        PFILE_OBJECT FileObject;
        PDEVICE_OBJECT DeviceObject;
        CYW43455_SDIO_INFO Info;
        ULONG_PTR Information;
        NTSTATUS OpenStatus;
        UNICODE_STRING A, B;

        (*InterfacesSeen)++;
        RtlInitUnicodeString(&InterfaceName, Cursor);
        OpenStatus = IoGetDeviceObjectPointer(&InterfaceName,
                                              FILE_READ_DATA | FILE_WRITE_DATA,
                                              &FileObject, &DeviceObject);
        if (!NT_SUCCESS(OpenStatus))
        {
            Status = OpenStatus;
            continue;
        }

        Adapter->SdioControlFileObject = FileObject;
        Adapter->SdioControlDeviceObject = DeviceObject;
        RtlZeroMemory(&Info, sizeof(Info));
        OpenStatus = CywSdioIoctl(Adapter, IOCTL_CYW43455_SDIO_GET_INFO, NULL, 0,
                                  &Info, sizeof(Info), &Information);
        Adapter->SdioControlFileObject = NULL;
        Adapter->SdioControlDeviceObject = NULL;
        if (!NT_SUCCESS(OpenStatus) || Information < sizeof(Info) ||
            Info.Version != CYW43455_SDIO_TRANSPORT_VERSION)
        {
            /* Wrong or stale transport build: never mix versions. */
            CYW_ERR("transport %ws: GET_INFO 0x%08lx version %lu (want %u)",
                    Cursor, (ULONG)OpenStatus, Info.Version, CYW43455_SDIO_TRANSPORT_VERSION);
            ObDereferenceObject(FileObject);
            Status = NT_SUCCESS(OpenStatus) ? STATUS_REVISION_MISMATCH : OpenStatus;
            continue;
        }

        if (Adapter->RemoteFunction != 0 && Info.FunctionNumber != Adapter->RemoteFunction)
        {
            ObDereferenceObject(FileObject);
            continue;
        }
        Info.ParentInstanceId[CYW43455_SDIO_PARENT_ID_CHARS - 1] = UNICODE_NULL;
        RtlInitUnicodeString(&A, OurParent);
        RtlInitUnicodeString(&B, Info.ParentInstanceId);
        if (A.Length != 0 && RtlEqualUnicodeString(&A, &B, TRUE))
        {
            /* Same SDIO card: siblings under one sdbus parent. */
            if (Fallback != NULL)
                ObDereferenceObject(Fallback);
            Fallback = NULL;
            Adapter->SdioControlFileObject = FileObject;
            Adapter->SdioControlDeviceObject = DeviceObject;
            Adapter->TransportInfo = Info;
            Status = STATUS_SUCCESS;
            break;
        }

        /* Parent property unavailable on either side: remember one candidate. */
        if ((A.Length == 0 || B.Length == 0) && Fallback == NULL)
        {
            Fallback = FileObject;
            FallbackDevice = DeviceObject;
            Adapter->TransportInfo = Info;
        }
        else
        {
            ObDereferenceObject(FileObject);
        }
    }

    if (Adapter->SdioControlFileObject == NULL && Fallback != NULL &&
        *InterfacesSeen == 1)
    {
        CYW_ERR("parent instance id unavailable, using the only FN_1 transport%s", "");
        Adapter->SdioControlFileObject = Fallback;
        Adapter->SdioControlDeviceObject = FallbackDevice;
        Fallback = NULL;
        Status = STATUS_SUCCESS;
    }
    if (Fallback != NULL)
        ObDereferenceObject(Fallback);

    ExFreePool(InterfaceList);
    return Status;
}

static
NTSTATUS
CywSdioOpenControl(
    _Inout_ PCYW_ADAPTER Adapter)
{
    WCHAR OurParent[CYW43455_SDIO_PARENT_ID_CHARS];
    ULONGLONG Deadline;
    ULONG Seen = 0;
    NTSTATUS Status;

    (VOID)CywSdioGetStringProperty(Adapter->Pdo, &CywDevpkeyDeviceParent,
                                   OurParent, RTL_NUMBER_OF(OurParent));

    /* sdbus starts FN_1 and FN_2 independently; give FN_1 time to come up. */
    Deadline = CywNowMs() + Adapter->Config.TransportWaitMs;
    for (;;)
    {
        Status = CywSdioTryOpenControl(Adapter, OurParent, &Seen);
        if (NT_SUCCESS(Status))
            break;
        if (InterlockedCompareExchange(&Adapter->Halting, 0, 0) != 0 ||
            CywNowMs() >= Deadline)
            break;
        CywSleepMs(250);
    }

    if (NT_SUCCESS(Status))
    {
        CYW_INFO("FN_1 transport opened (F1 block %lu, host block %lu, width %lu, clock %lu kHz)",
                 Adapter->TransportInfo.FunctionBlockSize,
                 Adapter->TransportInfo.HostBlockLength,
                 Adapter->TransportInfo.BusWidth,
                 Adapter->TransportInfo.BusClockKHz);
    }
    else
    {
        CYW_ERR("no FN_1 transport after %lu ms (%lu interfaces): 0x%08lx; "
                "is cyw43455sdio.inf installed on SD\\VID_02D0&PID_xxxx&FN_1?",
                Adapter->Config.TransportWaitMs, Seen, (ULONG)Status);
    }
    return Status;
}

static
VOID
CywSdioCloseControl(
    _Inout_ PCYW_ADAPTER Adapter)
{
    if (Adapter->SdioControlFileObject != NULL)
        ObDereferenceObject(Adapter->SdioControlFileObject);
    Adapter->SdioControlFileObject = NULL;
    Adapter->SdioControlDeviceObject = NULL;
}

static
NTSTATUS
CywSdioControlTransferOnce(
    _In_ PCYW_ADAPTER Adapter,
    _In_ BOOLEAN Direct,
    _In_ BOOLEAN Write,
    _In_ BOOLEAN BlockMode,
    _In_ BOOLEAN Increment,
    _In_ ULONG Address,
    _Inout_updates_bytes_(Length) PUCHAR Buffer,
    _In_ ULONG Length,
    _In_ ULONG BlockSize)
{
    PCYW43455_SDIO_TRANSFER Transfer;
    ULONG TransferSize;
    ULONG_PTR Information = 0;
    NTSTATUS Status;

    if (Buffer == NULL || Length == 0 || Length > CYW43455_SDIO_MAX_TRANSFER)
        return STATUS_INVALID_PARAMETER;

    TransferSize = CYW43455_SDIO_TRANSFER_SIZE(Length);
    Transfer = CywAllocate(TransferSize);
    if (Transfer == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    Transfer->Version = CYW43455_SDIO_TRANSPORT_VERSION;
    Transfer->Size = CYW43455_SDIO_TRANSFER_HEADER_SIZE;
    Transfer->Address = Address;
    Transfer->Length = Length;
    Transfer->BlockSize = BlockSize;
    if (Direct)
        Transfer->Flags |= CYW43455_SDIO_TRANSFER_DIRECT;
    if (Write)
    {
        Transfer->Flags |= CYW43455_SDIO_TRANSFER_WRITE;
        RtlCopyMemory(Transfer->Data, Buffer, Length);
    }
    if (BlockMode)
        Transfer->Flags |= CYW43455_SDIO_TRANSFER_BLOCK_MODE;
    if (Increment)
        Transfer->Flags |= CYW43455_SDIO_TRANSFER_INCREMENT;

    Status = CywSdioIoctl(Adapter, IOCTL_CYW43455_SDIO_TRANSFER,
                          Transfer, Write ? TransferSize : CYW43455_SDIO_TRANSFER_HEADER_SIZE,
                          Transfer, TransferSize, &Information);
    if (NT_SUCCESS(Status) && !Write)
    {
        if (Information < TransferSize)
            Status = STATUS_DEVICE_DATA_ERROR;
        else
            RtlCopyMemory(Buffer, Transfer->Data, Length);
    }
    if (!NT_SUCCESS(Status))
    {
        CywSdioRecordError(Adapter, Status, Adapter->RemoteFunction, !Direct, Write,
                           Address, (UCHAR)Transfer->R5Flags);
    }

    CywFree(Transfer);
    return Status;
}

static
NTSTATUS
CywSdioControlTransfer(
    _In_ PCYW_ADAPTER Adapter,
    _In_ BOOLEAN Direct,
    _In_ BOOLEAN Write,
    _In_ BOOLEAN BlockMode,
    _In_ BOOLEAN Increment,
    _In_ ULONG Address,
    _Inout_updates_bytes_(Length) PUCHAR Buffer,
    _In_ ULONG Length,
    _In_ ULONG BlockSize)
{
    NTSTATUS Status;
    ULONG Attempt;

    for (Attempt = 0; ; Attempt++)
    {
        Status = CywSdioControlTransferOnce(Adapter, Direct, Write, BlockMode, Increment,
                                            Address, Buffer, Length, BlockSize);
        if (NT_SUCCESS(Status) || Attempt >= Adapter->Config.SdioRetries ||
            Status == STATUS_INVALID_PARAMETER || Status == STATUS_DEVICE_NOT_READY ||
            Status == STATUS_DEVICE_NOT_CONNECTED || Status == STATUS_DELETE_PENDING ||
            Status == STATUS_NO_SUCH_DEVICE)
        {
            return Status;
        }
    }
}

NTSTATUS
CywSdioOpen(
    _In_ PCYW_ADAPTER Adapter)
{
    NTSTATUS Status;

    if (Adapter == NULL || Adapter->Pdo == NULL || Adapter->SdBusOpened)
        return STATUS_INVALID_PARAMETER;

    Status = SdBusOpenInterface(Adapter->Pdo, &Adapter->SdBus,
                                sizeof(SDBUS_INTERFACE_STANDARD), SDBUS_INTERFACE_VERSION);
    CywDiagStage(Adapter, CYW_DIAG_SDBUS_OPEN, Status);
    if (!NT_SUCCESS(Status))
    {
        CYW_ERR("SdBusOpenInterface failed 0x%08lx", (ULONG)Status);
        return Status;
    }
    Adapter->SdBusOpened = TRUE;

    {
        SDBUS_INTERFACE_PARAMETERS Params;
        UCHAR Function = 0;

        /* Register as a client without interrupts yet; the bring-up order of
         * F1/F2 is ours, so tell sdbus not to touch CCCR IOEx. */
        RtlZeroMemory(&Params, sizeof(Params));
        Params.Size = sizeof(Params);
        Params.SdioFlags = SDIO_FLAG_DO_NOT_MANAGE_IO_ENABLE;
        /* sdbus: "next lower device object in the device stack" */
        Params.TargetObject = Adapter->NextDeviceObject ? Adapter->NextDeviceObject : Adapter->Pdo;
        Params.DeviceGeneratesInterrupts = FALSE;
        if (Adapter->SdBus.InitializeInterface != NULL)
        {
            Status = Adapter->SdBus.InitializeInterface(Adapter->SdBus.Context, &Params);
            if (!NT_SUCCESS(Status))
                CYW_ERR("InitializeInterface(no irq) failed 0x%08lx (continuing)", (ULONG)Status);
        }

        Status = CywSdProperty(Adapter->SdBus.Context, FALSE, SDP_FUNCTION_NUMBER,
                               &Function, sizeof(Function));
        if (NT_SUCCESS(Status) &&
            Function != CYW_SDIO_FUNC_BACKPLANE && Function != CYW_SDIO_FUNC_RADIO)
        {
            CYW_ERR("bound to SDIO function %u, expected 1 or 2 (check INF)", Function);
            Status = STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        if (NT_SUCCESS(Status))
        {
            Adapter->LocalFunction = Function;
            /* 2026-11-30: FN_1 binding accesses F0/F1/F2 itself (as Linux
             * does through one mmc host). Microsoft sdbus enables F2 and waits
             * IORdy when an FN_2 driver starts; the start fails before the
             * firmware runs and sdbus then re-initialises the whole card at
             * 3.3 V, which the CYW43455 (latched at 1.8 V, WL_REG_ON never
             * cycled on Windows) never answers. So FN_2 must have no driver. */
            if (Function == CYW_SDIO_FUNC_BACKPLANE)
                Adapter->RemoteFunction = Adapter->Config.UseF2Transport ?
                                          CYW_SDIO_FUNC_RADIO : 0;
            else
                Adapter->RemoteFunction = CYW_SDIO_FUNC_BACKPLANE;
            CYW_INFO("miniport bound to F%u, F%u via transport", Adapter->LocalFunction,
                     Adapter->RemoteFunction);
        }
        if (!NT_SUCCESS(Status))
        {
            CywDiagStage(Adapter, CYW_DIAG_SDBUS_OPEN, Status);
            goto Fail;
        }
    }

    if (Adapter->LocalFunction == CYW_SDIO_FUNC_BACKPLANE)
    {
        /* F1 is ours: program FBR1 block size through sdbus (so CMD53 block
         * mode uses it) and enable F1. F2 and its transport come later, after
         * the firmware runs (CywSdioEnsureRemote). */
        USHORT Block = CYW_F1_BLOCKSIZE;
        USHORT Readback = 0;

        Status = CywSdProperty(Adapter->SdBus.Context, TRUE, SDP_FUNCTION_BLOCK_LENGTH,
                               &Block, sizeof(Block));
        if (NT_SUCCESS(Status) &&
            NT_SUCCESS(CywSdProperty(Adapter->SdBus.Context, FALSE, SDP_FUNCTION_BLOCK_LENGTH,
                                     &Readback, sizeof(Readback))) && Readback != 0)
        {
            Block = Readback;
        }
        Adapter->F1BlockSize = Block;
        if (NT_SUCCESS(Status))
            Status = CywSdioEnableFunction(Adapter, CYW_SDIO_FUNC_BACKPLANE, 3000);
        CYW_INFO("local F1: block %u, enable 0x%08lx", Block, (ULONG)Status);
    }
    else
    {
        /* Legacy FN_2 binding: opening the transport makes it program F1
         * block size and enable F1. */
        Status = CywSdioOpenControl(Adapter);
        Adapter->F1BlockSize = Adapter->TransportInfo.FunctionBlockSize;
    }
    CywDiagStage(Adapter, CYW_DIAG_F1_ENABLED, Status);
    if (!NT_SUCCESS(Status))
        goto Fail;

    return STATUS_SUCCESS;

Fail:
    if (Adapter->SdBus.InterfaceDereference != NULL)
        Adapter->SdBus.InterfaceDereference(Adapter->SdBus.Context);
    Adapter->SdBusOpened = FALSE;
    RtlZeroMemory(&Adapter->SdBus, sizeof(Adapter->SdBus));
    return Status;
}

VOID
CywSdioClose(
    _In_ PCYW_ADAPTER Adapter)
{
    CywSdioCloseControl(Adapter);
    if (Adapter->SdBusOpened && Adapter->SdBus.InterfaceDereference != NULL)
        Adapter->SdBus.InterfaceDereference(Adapter->SdBus.Context);
    Adapter->SdBusOpened = FALSE;
    RtlZeroMemory(&Adapter->SdBus, sizeof(Adapter->SdBus));
}

/* Card-wide bus settings: only applied when the registry asks for them. */
NTSTATUS
CywSdioApplyBusConfig(
    _In_ PCYW_ADAPTER Adapter)
{
    NTSTATUS Status;
    UCHAR Width;
    ULONG Clock;
    USHORT HostBlock = 0;

    if (!Adapter->SdBusOpened)
        return STATUS_DEVICE_NOT_READY;

    if (Adapter->Config.SdioBusWidth == 1 || Adapter->Config.SdioBusWidth == 4)
    {
        Width = (UCHAR)Adapter->Config.SdioBusWidth;
        Status = CywSdProperty(Adapter->SdBus.Context, TRUE, SDP_BUS_WIDTH,
                               &Width, sizeof(Width));
        CYW_INFO("SDP_BUS_WIDTH=%u -> 0x%08lx", Width, (ULONG)Status);
    }
    if (Adapter->Config.SdioClockKHz != 0)
    {
        Clock = Adapter->Config.SdioClockKHz;
        Status = CywSdProperty(Adapter->SdBus.Context, TRUE, SDP_BUS_CLOCK,
                               &Clock, sizeof(Clock));
        CYW_INFO("SDP_BUS_CLOCK=%lu kHz -> 0x%08lx", Clock, (ULONG)Status);
    }

    Width = 0;
    Clock = 0;
    if (NT_SUCCESS(CywSdProperty(Adapter->SdBus.Context, FALSE, SDP_BUS_WIDTH,
                                 &Width, sizeof(Width))))
        Adapter->BusWidth = Width;
    if (NT_SUCCESS(CywSdProperty(Adapter->SdBus.Context, FALSE, SDP_BUS_CLOCK,
                                 &Clock, sizeof(Clock))))
        Adapter->BusClockKHz = Clock;
    if (NT_SUCCESS(CywSdProperty(Adapter->SdBus.Context, FALSE, SDP_HOST_BLOCK_LENGTH,
                                 &HostBlock, sizeof(HostBlock))))
        Adapter->HostBlockLength = HostBlock;

    CYW_INFO("bus width %lu, clock %lu kHz, host block length %lu",
             Adapter->BusWidth, Adapter->BusClockKHz, Adapter->HostBlockLength);
    return STATUS_SUCCESS;
}

static
NTSTATUS
CywSdioDirectLocal(
    _In_ PCYW_ADAPTER Adapter,
    _In_ UCHAR Function,
    _In_ BOOLEAN Write,
    _In_ ULONG Address,
    _In_ UCHAR WriteValue,
    _Out_opt_ PUCHAR ReadValue)
{
    NTSTATUS Status;
    UCHAR R5 = 0;
    ULONG Attempt;

    for (Attempt = 0; ; Attempt++)
    {
        Status = CywSdCmd52(Adapter->SdBus.Context, Function, Write, Address,
                            WriteValue, ReadValue, &R5);
        if (NT_SUCCESS(Status))
            return Status;
        CywSdioRecordError(Adapter, Status, Function, FALSE, Write, Address, R5);
        if (Attempt >= Adapter->Config.SdioRetries || Status == STATUS_INVALID_PARAMETER)
            return Status;
    }
}

NTSTATUS
CywSdioReadByte(
    _In_ PCYW_ADAPTER Adapter,
    _In_ UCHAR Function,
    _In_ ULONG Address,
    _Out_ PUCHAR Value)
{
    if (Adapter == NULL || !Adapter->SdBusOpened || Value == NULL ||
        Function > CYW_SDIO_MAX_FUNCTION || Address > CYW_SD_MAX_ADDRESS)
    {
        return STATUS_INVALID_PARAMETER;
    }

    *Value = 0;
    if (Adapter->RemoteFunction != 0 && Function == Adapter->RemoteFunction)
        return CywSdioControlTransfer(Adapter, TRUE, FALSE, FALSE, FALSE, Address,
                                      Value, sizeof(*Value), 0);

    return CywSdioDirectLocal(Adapter, Function, FALSE, Address, 0, Value);
}

NTSTATUS
CywSdioWriteByte(
    _In_ PCYW_ADAPTER Adapter,
    _In_ UCHAR Function,
    _In_ ULONG Address,
    _In_ UCHAR Value)
{
    if (Adapter == NULL || !Adapter->SdBusOpened ||
        Function > CYW_SDIO_MAX_FUNCTION || Address > CYW_SD_MAX_ADDRESS)
    {
        return STATUS_INVALID_PARAMETER;
    }

    if (Adapter->RemoteFunction != 0 && Function == Adapter->RemoteFunction)
        return CywSdioControlTransfer(Adapter, TRUE, TRUE, FALSE, FALSE, Address,
                                      &Value, sizeof(Value), 0);

    return CywSdioDirectLocal(Adapter, Function, TRUE, Address, Value, NULL);
}

NTSTATUS
CywRegisterDmaBuf(
    _In_ PCYW_ADAPTER Adapter,
    _In_ PUCHAR Buffer,
    _In_ ULONG Size)
{
    PCYW_DMA_BUF Buf;
    SIZE_T MdlSize;
    ULONG PageCount;

    if (Adapter == NULL || Buffer == NULL || Size == 0 ||
        Adapter->DmaBufCount >= CYW_DMA_BUF_COUNT ||
        (ULONG_PTR)Buffer > MAXULONG_PTR - (Size - 1))
    {
        return STATUS_INVALID_PARAMETER;
    }

    Buf = &Adapter->DmaBufs[Adapter->DmaBufCount];

    PageCount = ADDRESS_AND_SIZE_TO_SPAN_PAGES(Buffer, Size);
    MdlSize = sizeof(MDL) + sizeof(PFN_NUMBER) * (SIZE_T)PageCount;
    if (MdlSize > MAXULONG)
        return STATUS_INTEGER_OVERFLOW;

    Buf->Mdl = CywAllocate((ULONG)MdlSize);
    if (Buf->Mdl == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    Buf->Buffer = Buffer;
    Buf->Size = Size;
    Adapter->DmaBufCount++;
    return STATUS_SUCCESS;
}

VOID
CywFreeDmaBufs(
    _In_ PCYW_ADAPTER Adapter)
{
    ULONG i;

    for (i = 0; i < Adapter->DmaBufCount; i++)
    {
        CywFree(Adapter->DmaBufs[i].Mdl);
        Adapter->DmaBufs[i].Mdl = NULL;
        Adapter->DmaBufs[i].Buffer = NULL;
        Adapter->DmaBufs[i].Size = 0;
    }
    Adapter->DmaBufCount = 0;
}

/* Transfers overwhelmingly target one of the persistent adapter buffers, each
 * of which is serialized by its owning lock. Those reuse a preallocated MDL,
 * re-pointed at the requested range, instead of allocating one per command. */
static
PMDL
CywAcquireMdl(
    _In_ PCYW_ADAPTER Adapter,
    _In_ PUCHAR Buffer,
    _In_ ULONG Length,
    _Out_ PBOOLEAN Owned)
{
    PMDL Mdl;
    ULONG i;
    ULONG_PTR BufferAddress;

    *Owned = FALSE;
    if (Buffer == NULL || Length == 0 ||
        (ULONG_PTR)Buffer > MAXULONG_PTR - (Length - 1))
    {
        return NULL;
    }

    BufferAddress = (ULONG_PTR)Buffer;
    for (i = 0; i < Adapter->DmaBufCount; i++)
    {
        PCYW_DMA_BUF Buf = &Adapter->DmaBufs[i];
        ULONG_PTR RegisteredAddress = (ULONG_PTR)Buf->Buffer;
        SIZE_T Offset;

        if (BufferAddress >= RegisteredAddress)
        {
            Offset = BufferAddress - RegisteredAddress;
            if (Offset <= Buf->Size && Length <= Buf->Size - Offset)
            {
                Mdl = Buf->Mdl;
                MmInitializeMdl(Mdl, Buffer, Length);
                MmBuildMdlForNonPagedPool(Mdl);
                return Mdl;
            }
        }
    }

    Mdl = IoAllocateMdl(Buffer, Length, FALSE, FALSE, NULL);
    if (Mdl != NULL)
        MmBuildMdlForNonPagedPool(Mdl);
    *Owned = TRUE;
    return Mdl;
}

static
NTSTATUS
CywSdioRw(
    _In_ PCYW_ADAPTER Adapter,
    _In_ UCHAR Function,
    _In_ BOOLEAN Write,
    _In_ ULONG Address,
    _In_ PUCHAR Buffer,
    _In_ ULONG Length,
    _In_ BOOLEAN BlockMode,
    _In_ ULONG BlockSize)
{
    PMDL Mdl;
    BOOLEAN OwnedMdl;
    NTSTATUS Status;
    BOOLEAN Increment;
    UCHAR R5 = 0;

    if (Adapter == NULL || !Adapter->SdBusOpened || Buffer == NULL || Length == 0 ||
        Function > CYW_SDIO_MAX_FUNCTION || Address > CYW_SD_MAX_ADDRESS)
    {
        return STATUS_INVALID_PARAMETER;
    }

    /* brcmfmac: F1 uses incrementing addresses (memcpy_toio/fromio),
     * F2 is a FIFO accessed at a fixed address in both directions
     * (sdio_readsb/sdio_writesb). */
    Increment = (Function != CYW_SDIO_FUNC_RADIO);

    if (Adapter->RemoteFunction != 0 && Function == Adapter->RemoteFunction)
    {
        return CywSdioControlTransfer(Adapter, FALSE, Write, BlockMode, Increment,
                                      Address, Buffer, Length,
                                      BlockMode ? BlockSize : 0);
    }

    if (Function != Adapter->LocalFunction && Function == CYW_SDIO_FUNC_RADIO &&
        (BlockMode || Length > CYW_F2_BLOCKSIZE))
    {
        /* F2 FIFO from the FN_1 PDO: fixed address, byte mode, <= 512 B each. */
        ULONG Done = 0;

        while (Done < Length)
        {
            ULONG Chunk = min(Length - Done, (ULONG)CYW_F2_BLOCKSIZE);

            Status = CywSdioRw(Adapter, Function, Write, Address, Buffer + Done,
                               Chunk, FALSE, 0);
            if (!NT_SUCCESS(Status))
                return Status;
            Done += Chunk;
        }
        return STATUS_SUCCESS;
    }

    Mdl = CywAcquireMdl(Adapter, Buffer, Length, &OwnedMdl);
    if (Mdl == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    Status = CywSdCmd53(Adapter->SdBus.Context, Function, Write, Address, Increment,
                        BlockMode, BlockSize, Mdl, Length, &R5);
    if (!NT_SUCCESS(Status))
        CywSdioRecordError(Adapter, Status, Function, TRUE, Write, Address, R5);

    if (OwnedMdl)
        IoFreeMdl(Mdl);
    return Status;
}

NTSTATUS
CywSdioReadBytes(
    _In_ PCYW_ADAPTER Adapter,
    _In_ UCHAR Function,
    _In_ ULONG Address,
    _Out_ PUCHAR Buffer,
    _In_ ULONG Length)
{
    return CywSdioRw(Adapter, Function, FALSE, Address, Buffer, Length, FALSE, 0);
}

NTSTATUS
CywSdioReadBlocks(
    _In_ PCYW_ADAPTER Adapter,
    _In_ UCHAR Function,
    _In_ ULONG Address,
    _Out_ PUCHAR Buffer,
    _In_ ULONG Length,
    _In_ ULONG BlockSize)
{
    return CywSdioRw(Adapter, Function, FALSE, Address, Buffer, Length, TRUE, BlockSize);
}

NTSTATUS
CywSdioWriteBytes(
    _In_ PCYW_ADAPTER Adapter,
    _In_ UCHAR Function,
    _In_ ULONG Address,
    _In_ PUCHAR Buffer,
    _In_ ULONG Length)
{
    return CywSdioRw(Adapter, Function, TRUE, Address, Buffer, Length, FALSE, 0);
}

NTSTATUS
CywSdioWriteBlocks(
    _In_ PCYW_ADAPTER Adapter,
    _In_ UCHAR Function,
    _In_ ULONG Address,
    _In_ PUCHAR Buffer,
    _In_ ULONG Length,
    _In_ ULONG BlockSize)
{
    return CywSdioRw(Adapter, Function, TRUE, Address, Buffer, Length, TRUE, BlockSize);
}

NTSTATUS
CywSdioEnableFunction(
    _In_ PCYW_ADAPTER Adapter,
    _In_ UCHAR Function,
    _In_ ULONG TimeoutMs)
{
    NTSTATUS Status;
    UCHAR Enable;
    UCHAR Ready;
    ULONGLONG Deadline;

    if (Adapter == NULL || Function == 0 || Function > CYW_SDIO_MAX_FUNCTION)
        return STATUS_INVALID_PARAMETER;

    Status = CywSdioReadByte(Adapter, CYW_SDIO_FUNC_BUS, SDIO_CCCR_IOEx, &Enable);
    if (!NT_SUCCESS(Status))
        return Status;

    Enable |= (UCHAR)(1u << Function);
    Status = CywSdioWriteByte(Adapter, CYW_SDIO_FUNC_BUS, SDIO_CCCR_IOEx, Enable);
    if (!NT_SUCCESS(Status))
        return Status;

    Deadline = CywNowMs() + TimeoutMs;
    for (;;)
    {
        Status = CywSdioReadByte(Adapter, CYW_SDIO_FUNC_BUS, SDIO_CCCR_IORx, &Ready);
        if (!NT_SUCCESS(Status))
            return Status;
        if (Ready & (1u << Function))
            return STATUS_SUCCESS;
        if (CywNowMs() >= Deadline || InterlockedCompareExchange(&Adapter->Halting, 0, 0))
            break;
        CywSleepMs(1);
    }

    Enable &= (UCHAR)~(1u << Function);
    (VOID)CywSdioWriteByte(Adapter, CYW_SDIO_FUNC_BUS, SDIO_CCCR_IOEx, Enable);
    return STATUS_IO_TIMEOUT;
}

NTSTATUS
CywSdioDisableFunction(
    _In_ PCYW_ADAPTER Adapter,
    _In_ UCHAR Function)
{
    NTSTATUS Status;
    UCHAR Enable;

    Status = CywSdioReadByte(Adapter, CYW_SDIO_FUNC_BUS, SDIO_CCCR_IOEx, &Enable);
    if (!NT_SUCCESS(Status))
        return Status;
    Enable &= (UCHAR)~(1u << Function);
    return CywSdioWriteByte(Adapter, CYW_SDIO_FUNC_BUS, SDIO_CCCR_IOEx, Enable);
}

/*
 * F2 block size: must go through SDP_FUNCTION_BLOCK_LENGTH so sdbus programs
 * FBR2 *and* uses the same value for CMD53 block transfers on this PDO.
 * Falls back to the host maximum if the host cannot do 512.
 */
NTSTATUS
CywSdioSetBlockSize(
    _In_ PCYW_ADAPTER Adapter,
    _In_ UCHAR Function,
    _In_ ULONG BlockSize)
{
    USHORT Value;
    USHORT Readback = 0;
    NTSTATUS Status;

    if (Adapter == NULL || Function != CYW_SDIO_FUNC_RADIO ||
        BlockSize == 0 || BlockSize > CYW_SD_MAX_BLOCK_SIZE)
    {
        return STATUS_INVALID_PARAMETER;
    }

    if (Adapter->HostBlockLength != 0 && BlockSize > Adapter->HostBlockLength)
        BlockSize = Adapter->HostBlockLength;

    if (Adapter->LocalFunction == CYW_SDIO_FUNC_BACKPLANE && Adapter->RemoteFunction == 0)
    {
        /* FBR2 block size written directly (Linux: F0 0x210/0x211 = 0x00/0x02).
         * Transfers on F2 use byte mode, so this only informs the card. */
        NTSTATUS S2 = CywSdioWriteByte(Adapter, CYW_SDIO_FUNC_BUS, 0x210,
                                       (UCHAR)(BlockSize & 0xFF));
        if (NT_SUCCESS(S2))
            S2 = CywSdioWriteByte(Adapter, CYW_SDIO_FUNC_BUS, 0x211,
                                  (UCHAR)((BlockSize >> 8) & 0xFF));
        if (!NT_SUCCESS(S2))
            return S2;
        Adapter->F2BlockSize = BlockSize;
        CYW_INFO("F2 block size %lu (FBR2 direct, byte-mode transfers)", BlockSize);
        return STATUS_SUCCESS;
    }

    if (Adapter->RemoteFunction == CYW_SDIO_FUNC_RADIO)
    {
        /* F2 lives on the transport's PDO; it programmed FBR2 itself. */
        if (Adapter->SdioControlFileObject == NULL ||
            Adapter->TransportInfo.FunctionNumber != CYW_SDIO_FUNC_RADIO ||
            Adapter->TransportInfo.FunctionBlockSize == 0)
        {
            return STATUS_DEVICE_NOT_READY;
        }
        Adapter->F2BlockSize = Adapter->TransportInfo.FunctionBlockSize;
        CYW_INFO("F2 block size %lu (transport)", Adapter->F2BlockSize);
        return STATUS_SUCCESS;
    }

    Value = (USHORT)BlockSize;
    Status = CywSdProperty(Adapter->SdBus.Context, TRUE, SDP_FUNCTION_BLOCK_LENGTH,
                           &Value, sizeof(Value));
    if (!NT_SUCCESS(Status))
    {
        CYW_ERR("SDP_FUNCTION_BLOCK_LENGTH(%u) failed 0x%08lx", Value, (ULONG)Status);
        return Status;
    }
    if (NT_SUCCESS(CywSdProperty(Adapter->SdBus.Context, FALSE, SDP_FUNCTION_BLOCK_LENGTH,
                                 &Readback, sizeof(Readback))) && Readback != 0)
    {
        Value = Readback;
    }
    Adapter->F2BlockSize = Value;
    CYW_INFO("F2 block size %u", Value);
    return STATUS_SUCCESS;
}

static NTSTATUS
CywBackplaneSetWindowLocked(
    _In_ PCYW_ADAPTER Adapter,
    _In_ ULONG Address)
{
    ULONG Window = Address & SBSDIO_SBWINDOW_MASK;
    NTSTATUS Status;

    if (Window == Adapter->CurrentBackplaneWindow)
        return STATUS_SUCCESS;

    /* A partial programming failure makes the old cached value untrustworthy. */
    Adapter->CurrentBackplaneWindow = MAXULONG;

    Status = CywSdioWriteByte(Adapter, CYW_SDIO_FUNC_BACKPLANE,
                              SBSDIO_FUNC1_SBADDRLOW, (UCHAR)((Window >> 8) & 0x80));
    if (NT_SUCCESS(Status))
        Status = CywSdioWriteByte(Adapter, CYW_SDIO_FUNC_BACKPLANE,
                                  SBSDIO_FUNC1_SBADDRMID, (UCHAR)((Window >> 16) & 0xFF));
    if (NT_SUCCESS(Status))
        Status = CywSdioWriteByte(Adapter, CYW_SDIO_FUNC_BACKPLANE,
                                  SBSDIO_FUNC1_SBADDRHIGH, (UCHAR)((Window >> 24) & 0xFF));

    if (NT_SUCCESS(Status))
        Adapter->CurrentBackplaneWindow = Window;
    return Status;
}

/* Function 2 shares the backplane window with function 1. Keep the chipcommon
 * window selected for the entire FIFO request, as brcmfmac does under its host
 * claim; register access on another thread must not retarget it midway. */
NTSTATUS
CywSdioFifo(
    _In_ PCYW_ADAPTER Adapter,
    _In_ BOOLEAN Write,
    _Inout_updates_bytes_(Length) PUCHAR Buffer,
    _In_ ULONG Length)
{
    ULONG BlockBytes, Rest, BlockSize, Done;
    NTSTATUS Status;

    if (Adapter == NULL || Buffer == NULL || Length == 0 ||
        Length > MAXULONG - (sizeof(ULONG) - 1))
        return STATUS_INVALID_PARAMETER;

    BlockSize = Adapter->F2BlockSize ? Adapter->F2BlockSize : CYW_F2_BLOCKSIZE;

    /* Callers reserve padding for the final word of an SDPCM frame. */
    Length = CYW_ALIGN_UP(Length, sizeof(ULONG));
    KeWaitForSingleObject(&Adapter->BackplaneLock, Executive, KernelMode, FALSE, NULL);
    Status = CywBackplaneSetWindowLocked(Adapter, Adapter->ChipCommonBase ?
                                         Adapter->ChipCommonBase : SI_ENUM_BASE_DEFAULT);
    BlockBytes = Length / BlockSize * BlockSize;
    Done = 0;
    while (NT_SUCCESS(Status) && Done < BlockBytes)
    {
        ULONG Chunk = BlockBytes - Done;

        if (Chunk > CYW_SD_MAX_BLOCK_COUNT * BlockSize)
            Chunk = CYW_SD_MAX_BLOCK_COUNT * BlockSize;
        Status = CywSdioRw(Adapter, CYW_SDIO_FUNC_RADIO, Write,
                           SBSDIO_SB_ACCESS_2_4B_FLAG, Buffer + Done, Chunk,
                           TRUE, BlockSize);
        Done += Chunk;
    }
    Rest = Length - BlockBytes;
    if (NT_SUCCESS(Status) && Rest)
    {
        Status = CywSdioRw(Adapter, CYW_SDIO_FUNC_RADIO, Write,
                           SBSDIO_SB_ACCESS_2_4B_FLAG, Buffer + BlockBytes,
                           Rest, FALSE, 0);
    }
    KeReleaseMutex(&Adapter->BackplaneLock, FALSE);
    return Status;
}

NTSTATUS
CywBackplaneReadl(
    _In_ PCYW_ADAPTER Adapter,
    _In_ ULONG Address,
    _Out_ PULONG Value)
{
    if (Adapter == NULL)
        return STATUS_INVALID_PARAMETER;
    return CywBackplaneReadlSc(Adapter, Address, Value, Adapter->ControlBuffer);
}

NTSTATUS
CywBackplaneWritel(
    _In_ PCYW_ADAPTER Adapter,
    _In_ ULONG Address,
    _In_ ULONG Value)
{
    if (Adapter == NULL)
        return STATUS_INVALID_PARAMETER;
    return CywBackplaneWritelSc(Adapter, Address, Value, Adapter->ControlBuffer);
}

NTSTATUS
CywBackplaneReadlSc(
    _In_ PCYW_ADAPTER Adapter,
    _In_ ULONG Address,
    _Out_ PULONG Value,
    _Inout_ PUCHAR Scratch)
{
    NTSTATUS Status;
    ULONG Offset;

    if (Adapter == NULL || Value == NULL || Scratch == NULL ||
        (Address & SBSDIO_SB_OFT_ADDR_MASK) > SBSDIO_SB_OFT_ADDR_LIMIT - sizeof(ULONG))
    {
        return STATUS_INVALID_PARAMETER;
    }

    *Value = MAXULONG;
    KeWaitForSingleObject(&Adapter->BackplaneLock, Executive, KernelMode, FALSE, NULL);
    Status = CywBackplaneSetWindowLocked(Adapter, Address);
    if (NT_SUCCESS(Status))
    {
        Offset = (Address & SBSDIO_SB_OFT_ADDR_MASK) | SBSDIO_SB_ACCESS_2_4B_FLAG;
        Status = CywSdioReadBytes(Adapter, CYW_SDIO_FUNC_BACKPLANE, Offset, Scratch, 4);
        if (NT_SUCCESS(Status))
            RtlCopyMemory(Value, Scratch, sizeof(ULONG));
    }
    KeReleaseMutex(&Adapter->BackplaneLock, FALSE);
    return Status;
}

NTSTATUS
CywBackplaneWritelSc(
    _In_ PCYW_ADAPTER Adapter,
    _In_ ULONG Address,
    _In_ ULONG Value,
    _Inout_ PUCHAR Scratch)
{
    NTSTATUS Status;
    ULONG Offset;

    if (Adapter == NULL || Scratch == NULL ||
        (Address & SBSDIO_SB_OFT_ADDR_MASK) > SBSDIO_SB_OFT_ADDR_LIMIT - sizeof(ULONG))
    {
        return STATUS_INVALID_PARAMETER;
    }

    KeWaitForSingleObject(&Adapter->BackplaneLock, Executive, KernelMode, FALSE, NULL);
    Status = CywBackplaneSetWindowLocked(Adapter, Address);
    if (NT_SUCCESS(Status))
    {
        RtlCopyMemory(Scratch, &Value, sizeof(ULONG));
        Offset = (Address & SBSDIO_SB_OFT_ADDR_MASK) | SBSDIO_SB_ACCESS_2_4B_FLAG;
        Status = CywSdioWriteBytes(Adapter, CYW_SDIO_FUNC_BACKPLANE, Offset, Scratch, 4);
    }
    KeReleaseMutex(&Adapter->BackplaneLock, FALSE);
    return Status;
}

/* brcmf_sdiod_ramrw(): window-sized chunks, F1 block mode where possible. */
static
NTSTATUS
CywRamRw(
    _In_ PCYW_ADAPTER Adapter,
    _In_ BOOLEAN Write,
    _In_ ULONG Address,
    _Inout_updates_bytes_(Length) PUCHAR Buffer,
    _In_ ULONG Length)
{
    NTSTATUS Status = STATUS_SUCCESS;
    ULONG WindowOffset;
    ULONG Chunk;
    ULONG Transfer;
    ULONG F1Block = Adapter->F1BlockSize ? Adapter->F1BlockSize : CYW_F1_BLOCKSIZE;

    if ((Buffer == NULL && Length != 0) ||
        (Length != 0 && Address > MAXULONG - (Length - 1)))
    {
        return STATUS_INVALID_PARAMETER;
    }

    KeWaitForSingleObject(&Adapter->BackplaneLock, Executive, KernelMode, FALSE, NULL);
    while (Length > 0)
    {
        Status = CywBackplaneSetWindowLocked(Adapter, Address);
        if (!NT_SUCCESS(Status))
            break;

        WindowOffset = Address & SBSDIO_SB_OFT_ADDR_MASK;
        Chunk = SBSDIO_SB_OFT_ADDR_LIMIT - WindowOffset;
        if (Chunk > Length)
            Chunk = Length;

        Transfer = Chunk;
        if (Transfer >= F1Block)
        {
            ULONG Blocks = Transfer / F1Block;

            /* Keep the block count nonzero in the CMD53 argument. The
             * CYW43455 enters R5 error state after a 512-block command. */
            if (Blocks > CYW_SD_MAX_BLOCK_COUNT)
                Blocks = CYW_SD_MAX_BLOCK_COUNT;
            if (Adapter->Config.F1MaxBlocks != 0 && Blocks > Adapter->Config.F1MaxBlocks)
                Blocks = Adapter->Config.F1MaxBlocks;
            Transfer = Blocks * F1Block;
            Status = CywSdioRw(Adapter, CYW_SDIO_FUNC_BACKPLANE, Write,
                               WindowOffset | SBSDIO_SB_ACCESS_2_4B_FLAG,
                               Buffer, Transfer, TRUE, F1Block);
        }
        else if ((Transfer & 3) != 0)
        {
            /* brcmf_sdiod_skbuff_read/write: req_sz = (len + 3) & ~3. The
             * firmware tail (631467 B -> 43 B left) went out as an odd-length
             * byte-mode CMD53 and Microsoft sdbus timed out on it (first FN_1
             * boot, 2026-11-30). Pad through a bounce buffer; for writes the
             * existing RAM contents of the pad bytes are preserved. */
            ULONG Padded = (Transfer + 3) & ~3UL;
            PUCHAR Tmp = CywAllocate(Padded);

            if (Tmp == NULL)
            {
                Status = STATUS_INSUFFICIENT_RESOURCES;
                break;
            }
            RtlZeroMemory(Tmp, Padded);
            if (Write)
                RtlCopyMemory(Tmp, Buffer, Transfer);
            Status = CywSdioRw(Adapter, CYW_SDIO_FUNC_BACKPLANE, Write,
                               WindowOffset | SBSDIO_SB_ACCESS_2_4B_FLAG,
                               Tmp, Padded, FALSE, 0);
            if (NT_SUCCESS(Status) && !Write)
                RtlCopyMemory(Buffer, Tmp, Transfer);
            CywFree(Tmp);
        }
        else
        {
            Status = CywSdioRw(Adapter, CYW_SDIO_FUNC_BACKPLANE, Write,
                               WindowOffset | SBSDIO_SB_ACCESS_2_4B_FLAG,
                               Buffer, Transfer, FALSE, 0);
        }
        if (!NT_SUCCESS(Status))
            break;

        Address += Transfer;
        Buffer += Transfer;
        Length -= Transfer;
    }

    KeReleaseMutex(&Adapter->BackplaneLock, FALSE);
    return Status;
}

NTSTATUS
CywRamWrite(
    _In_ PCYW_ADAPTER Adapter,
    _In_ ULONG Address,
    _In_ PUCHAR Buffer,
    _In_ ULONG Length)
{
    if (Adapter == NULL)
        return STATUS_INVALID_PARAMETER;
    return CywRamRw(Adapter, TRUE, Address, Buffer, Length);
}

NTSTATUS
CywRamRead(
    _In_ PCYW_ADAPTER Adapter,
    _In_ ULONG Address,
    _Out_writes_bytes_(Length) PUCHAR Buffer,
    _In_ ULONG Length)
{
    if (Adapter == NULL)
        return STATUS_INVALID_PARAMETER;
    return CywRamRw(Adapter, FALSE, Address, Buffer, Length);
}

/* ------------------------------------------------------------------------ */
/* Function-1 card interrupt forwarded by the transport                     */
/* ------------------------------------------------------------------------ */

static
VOID
CywTransportInterrupt(
    _In_ PVOID Context)
{
    PCYW_ADAPTER Adapter = Context;

    InterlockedExchange(&Adapter->F1InterruptPending, 1);
    KeSetEvent(&Adapter->BusEvent, IO_NETWORK_INCREMENT, FALSE);
}

NTSTATUS
CywSdioConnectF1Interrupt(
    _In_ PCYW_ADAPTER Adapter)
{
    CYW43455_SDIO_CONNECT_INTERRUPT Connect;
    NTSTATUS Status;

    RtlZeroMemory(&Connect, sizeof(Connect));
    Connect.Version = CYW43455_SDIO_TRANSPORT_VERSION;
    Connect.Size = sizeof(Connect);
    Connect.Callback = CywTransportInterrupt;
    Connect.Context = Adapter;
    Status = CywSdioIoctl(Adapter, IOCTL_CYW43455_SDIO_CONNECT_INTERRUPT,
                          &Connect, sizeof(Connect), NULL, 0, NULL);
    if (NT_SUCCESS(Status))
        InterlockedExchange(&Adapter->F1IntConnected, 1);
    return Status;
}

VOID
CywSdioDisconnectF1Interrupt(
    _In_ PCYW_ADAPTER Adapter)
{
    if (InterlockedExchange(&Adapter->F1IntConnected, 0) != 0)
    {
        (VOID)CywSdioIoctl(Adapter, IOCTL_CYW43455_SDIO_DISCONNECT_INTERRUPT,
                           NULL, 0, NULL, 0, NULL);
    }
    InterlockedExchange(&Adapter->F1InterruptPending, 0);
}

VOID
CywSdioAckF1Interrupt(
    _In_ PCYW_ADAPTER Adapter)
{
    if (InterlockedCompareExchange(&Adapter->F1IntConnected, 0, 0) != 0)
    {
        (VOID)CywSdioIoctl(Adapter, IOCTL_CYW43455_SDIO_ACK_INTERRUPT,
                           NULL, 0, NULL, 0, NULL);
    }
}

NTSTATUS
CywSdioRefreshTransportInfo(
    _In_ PCYW_ADAPTER Adapter)
{
    CYW43455_SDIO_INFO Info;
    ULONG_PTR Information = 0;
    NTSTATUS Status;

    RtlZeroMemory(&Info, sizeof(Info));
    Status = CywSdioIoctl(Adapter, IOCTL_CYW43455_SDIO_GET_INFO, NULL, 0,
                          &Info, sizeof(Info), &Information);
    if (NT_SUCCESS(Status) && Information >= sizeof(Info))
        Adapter->TransportInfo = Info;
    return Status;
}

/* Open the transport for the remote function if not open yet (FN_1 binding:
 * only possible once the firmware runs and sdbus has started the FN_2 PDO). */
NTSTATUS
CywSdioEnsureRemote(
    _In_ PCYW_ADAPTER Adapter)
{
    NTSTATUS Status;

    if (Adapter->SdioControlFileObject != NULL || Adapter->RemoteFunction == 0)
        return STATUS_SUCCESS;
    Status = CywSdioOpenControl(Adapter);
    CYW_INFO("F%u transport open: 0x%08lx", Adapter->RemoteFunction, (ULONG)Status);
    return Status;
}
