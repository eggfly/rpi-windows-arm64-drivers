/*
 * PROJECT:     CYW43455 Windows port
 * LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
 * PURPOSE:     CMD52/CMD53 and property helpers on top of the real Microsoft
 *              sdbus API (ntddsd.h / sddef.h, sdbus.lib)
 * COPYRIGHT:   Windows/WDK port 2026, CYW43455 Windows ARM64 port contributors
 *
 * Calamity was written against the ReactOS sdbus, which has SDRF_IO_RW_DIRECT
 * / SDRF_IO_RW_EXTENDED request types. Microsoft's sdbus only has
 * SDRF_DEVICE_COMMAND: the function driver builds the SD command descriptor
 * and the 32-bit CMD52/CMD53 argument itself (SD_RW_DIRECT_ARGUMENT /
 * SD_RW_EXTENDED_ARGUMENT). The R5 response comes back in ResponseData:
 * byte 0 = data (CMD52), byte 1 = R5 flags.
 */

#pragma once

#include <ntddsd.h>
#include "cyw43455sdio_if.h"

#define CYW_SD_MAX_ADDRESS      0x1FFFFUL
#define CYW_SD_MAX_BYTE_COUNT   512UL     /* CMD53 byte mode; 512 encodes as 0 */
#define CYW_SD_MAX_BLOCK_COUNT  511UL     /* CMD53 block mode; 0 would mean "infinite" */
#define CYW_SD_MAX_BLOCK_SIZE   2048UL

static __inline
NTSTATUS
CywSdR5ToStatus(
    _In_ NTSTATUS Status,
    _In_ UCHAR R5Flags)
{
    if (!NT_SUCCESS(Status))
        return Status;
    if (R5Flags & CYW_R5_OUT_OF_RANGE)
        return STATUS_INVALID_ADDRESS;
    if (R5Flags & CYW_R5_FUNCTION_NUMBER)
        return STATUS_INVALID_DEVICE_REQUEST;
    if (R5Flags & (CYW_R5_COM_CRC_ERROR | CYW_R5_ILLEGAL_COMMAND | CYW_R5_ERROR))
        return STATUS_DEVICE_PROTOCOL_ERROR;
    return STATUS_SUCCESS;
}

/* CMD52 (IO_RW_DIRECT). Caller must be at <= APC_LEVEL. */
static __inline
NTSTATUS
CywSdCmd52(
    _In_ PVOID InterfaceContext,
    _In_ UCHAR Function,
    _In_ BOOLEAN Write,
    _In_ ULONG Address,
    _In_ UCHAR WriteData,
    _Out_opt_ PUCHAR ReadData,
    _Out_opt_ PUCHAR R5FlagsOut)
{
    SDBUS_REQUEST_PACKET Packet;
    SD_RW_DIRECT_ARGUMENT Argument;
    NTSTATUS Status;
    UCHAR R5Flags = 0;

    if (ReadData != NULL)
        *ReadData = 0;
    if (R5FlagsOut != NULL)
        *R5FlagsOut = 0;
    if (InterfaceContext == NULL || Function > 7 || Address > CYW_SD_MAX_ADDRESS)
        return STATUS_INVALID_PARAMETER;

    RtlZeroMemory(&Packet, sizeof(Packet));
    Argument.u.AsULONG = 0;
    Argument.u.bits.Function = Function;
    Argument.u.bits.Address = Address;
    Argument.u.bits.WriteToDevice = Write ? 1 : 0;
    Argument.u.bits.Data = Write ? WriteData : 0;

    Packet.RequestFunction = SDRF_DEVICE_COMMAND;
    Packet.Parameters.DeviceCommand.CmdDesc.Cmd = SDCMD_IO_RW_DIRECT;
    Packet.Parameters.DeviceCommand.CmdDesc.CmdClass = SDCC_STANDARD;
    Packet.Parameters.DeviceCommand.CmdDesc.TransferDirection = Write ? SDTD_WRITE : SDTD_READ;
    Packet.Parameters.DeviceCommand.CmdDesc.TransferType = SDTT_CMD_ONLY;
    Packet.Parameters.DeviceCommand.CmdDesc.ResponseType = SDRT_5;
    Packet.Parameters.DeviceCommand.Argument = Argument.u.AsULONG;

    Status = SdBusSubmitRequest(InterfaceContext, &Packet);
    if (NT_SUCCESS(Status))
    {
        R5Flags = Packet.ResponseData.AsUCHAR[1];
        if (ReadData != NULL)
            *ReadData = Packet.ResponseData.AsUCHAR[0];
    }
    if (R5FlagsOut != NULL)
        *R5FlagsOut = R5Flags;
    return CywSdR5ToStatus(Status, R5Flags);
}

/*
 * CMD53 (IO_RW_EXTENDED). Length is the total byte count; in block mode it
 * must be a multiple of BlockSize and BlockSize must equal the block length
 * programmed for this function through SDP_FUNCTION_BLOCK_LENGTH, because
 * sdbus programs the host controller from that cached value.
 */
static __inline
NTSTATUS
CywSdCmd53(
    _In_ PVOID InterfaceContext,
    _In_ UCHAR Function,
    _In_ BOOLEAN Write,
    _In_ ULONG Address,
    _In_ BOOLEAN Increment,
    _In_ BOOLEAN BlockMode,
    _In_ ULONG BlockSize,
    _In_ PMDL Mdl,
    _In_ ULONG Length,
    _Out_opt_ PUCHAR R5FlagsOut)
{
    SDBUS_REQUEST_PACKET Packet;
    SD_RW_EXTENDED_ARGUMENT Argument;
    NTSTATUS Status;
    ULONG Count;
    UCHAR R5Flags = 0;

    if (R5FlagsOut != NULL)
        *R5FlagsOut = 0;
    if (InterfaceContext == NULL || Mdl == NULL || Length == 0 ||
        Function > 7 || Address > CYW_SD_MAX_ADDRESS)
    {
        return STATUS_INVALID_PARAMETER;
    }

    if (BlockMode)
    {
        if (BlockSize == 0 || BlockSize > CYW_SD_MAX_BLOCK_SIZE ||
            (Length % BlockSize) != 0)
        {
            return STATUS_INVALID_PARAMETER;
        }
        Count = Length / BlockSize;
        if (Count == 0 || Count > CYW_SD_MAX_BLOCK_COUNT)
            return STATUS_INVALID_PARAMETER;
    }
    else
    {
        if (Length > CYW_SD_MAX_BYTE_COUNT)
            return STATUS_INVALID_PARAMETER;
        Count = (Length == CYW_SD_MAX_BYTE_COUNT) ? 0 : Length;
    }

    if (Increment && Length - 1 > CYW_SD_MAX_ADDRESS - Address)
        return STATUS_INVALID_PARAMETER;

    RtlZeroMemory(&Packet, sizeof(Packet));
    Argument.u.AsULONG = 0;
    Argument.u.bits.Count = Count;
    Argument.u.bits.Address = Address;
    Argument.u.bits.OpCode = Increment ? 1 : 0;
    Argument.u.bits.BlockMode = BlockMode ? 1 : 0;
    Argument.u.bits.Function = Function;
    Argument.u.bits.WriteToDevice = Write ? 1 : 0;

    Packet.RequestFunction = SDRF_DEVICE_COMMAND;
    Packet.Parameters.DeviceCommand.CmdDesc.Cmd = SDCMD_IO_RW_EXTENDED;
    Packet.Parameters.DeviceCommand.CmdDesc.CmdClass = SDCC_STANDARD;
    Packet.Parameters.DeviceCommand.CmdDesc.TransferDirection = Write ? SDTD_WRITE : SDTD_READ;
    Packet.Parameters.DeviceCommand.CmdDesc.TransferType =
        (BlockMode && Count > 1) ? SDTT_MULTI_BLOCK_NO_CMD12 : SDTT_SINGLE_BLOCK;
    Packet.Parameters.DeviceCommand.CmdDesc.ResponseType = SDRT_5;
    Packet.Parameters.DeviceCommand.Argument = Argument.u.AsULONG;
    Packet.Parameters.DeviceCommand.Mdl = Mdl;
    Packet.Parameters.DeviceCommand.Length = Length;

    Status = SdBusSubmitRequest(InterfaceContext, &Packet);
    if (NT_SUCCESS(Status))
        R5Flags = Packet.ResponseData.AsUCHAR[1];
    if (R5FlagsOut != NULL)
        *R5FlagsOut = R5Flags;
    return CywSdR5ToStatus(Status, R5Flags);
}

static __inline
NTSTATUS
CywSdProperty(
    _In_ PVOID InterfaceContext,
    _In_ BOOLEAN Set,
    _In_ SDBUS_PROPERTY Property,
    _Inout_updates_bytes_(Length) PVOID Buffer,
    _In_ ULONG Length)
{
    SDBUS_REQUEST_PACKET Packet;

    if (InterfaceContext == NULL || Buffer == NULL || Length == 0)
        return STATUS_INVALID_PARAMETER;

    RtlZeroMemory(&Packet, sizeof(Packet));
    Packet.RequestFunction = Set ? SDRF_SET_PROPERTY : SDRF_GET_PROPERTY;
    Packet.Parameters.GetSetProperty.Property = Property;
    Packet.Parameters.GetSetProperty.Buffer = Buffer;
    Packet.Parameters.GetSetProperty.Length = Length;
    return SdBusSubmitRequest(InterfaceContext, &Packet);
}

/* Monotonic millisecond clock used for every bounded wait in the drivers. */
static __inline
ULONGLONG
CywNowMs(VOID)
{
    return KeQueryInterruptTime() / 10000ULL;
}

static __inline
VOID
CywSleepMs(
    _In_ ULONG Milliseconds)
{
    LARGE_INTEGER Delay;

    Delay.QuadPart = -10000LL * (LONGLONG)(Milliseconds ? Milliseconds : 1);
    KeDelayExecutionThread(KernelMode, FALSE, &Delay);
}
