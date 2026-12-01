/*
 * PROJECT:     CYW43455 SDIO Function Transport (Windows port)
 * LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
 * PURPOSE:     Private interface between the CYW43455 function drivers
 * COPYRIGHT:   Copyright 2026 Ahmed ARIF <arif.ing@outlook.com>
 *              Windows/WDK port 2026, CYW43455 Windows ARM64 port contributors
 *
 * Windows' sdbus.sys exposes every SDIO function as its own PDO and each
 * SDBUS_INTERFACE_STANDARD only talks to the function of the PDO it was
 * opened on (sddef.h: "the bus driver will reject attempts to write into the
 * function space of a different function"); the per-function block length is
 * also cached per PDO. The NDIS miniport therefore owns FN_2 (and CCCR access
 * through function 0) while this small transport owns FN_1 (the backplane)
 * and forwards CMD52/CMD53 for it through an internal IOCTL.
 */

#pragma once

/* {82E34E79-3EE9-44E1-A3D1-407D5D765310}; kept from Calamity/LiberNT */
DEFINE_GUID(GUID_DEVINTERFACE_CYW43455_SDIO_CONTROL,
            0x82e34e79, 0x3ee9, 0x44e1, 0xa3, 0xd1, 0x40, 0x7d, 0x5d, 0x76, 0x53, 0x10);

#define CYW43455_SDIO_TRANSPORT_VERSION     2
#define CYW43455_SDIO_TRANSFER_WRITE        0x00000001
#define CYW43455_SDIO_TRANSFER_DIRECT       0x00000002
#define CYW43455_SDIO_TRANSFER_BLOCK_MODE   0x00000004
#define CYW43455_SDIO_TRANSFER_INCREMENT    0x00000008
#define CYW43455_SDIO_TRANSFER_VALID_FLAGS  0x0000000F
#define CYW43455_SDIO_MAX_TRANSFER          0x10000

typedef struct _CYW43455_SDIO_TRANSFER
{
    ULONG Version;
    ULONG Size;
    ULONG Flags;
    ULONG Address;
    ULONG Length;
    ULONG BlockSize;
    ULONG R5Flags;          /* out: R5 response flags of the last command */
    ULONG Reserved;
    UCHAR Data[ANYSIZE_ARRAY];
} CYW43455_SDIO_TRANSFER, *PCYW43455_SDIO_TRANSFER;

#define CYW43455_SDIO_TRANSFER_HEADER_SIZE ((ULONG)FIELD_OFFSET(CYW43455_SDIO_TRANSFER, Data))
#define CYW43455_SDIO_TRANSFER_SIZE(Length) (CYW43455_SDIO_TRANSFER_HEADER_SIZE + (Length))

#define CYW43455_SDIO_PARENT_ID_CHARS 200

typedef struct _CYW43455_SDIO_INFO
{
    ULONG Version;
    ULONG Size;
    ULONG FunctionNumber;       /* always 1 for the transport we open      */
    ULONG FunctionBlockSize;    /* F1 block length programmed through sdbus */
    ULONG HostBlockLength;      /* SDP_HOST_BLOCK_LENGTH, 0 if unknown      */
    ULONG BusWidth;             /* SDP_BUS_WIDTH, 0 if unknown              */
    ULONG BusClockKHz;          /* SDP_BUS_CLOCK, 0 if unknown              */
    ULONG BusDriverVersion;     /* SDP_BUS_DRIVER_VERSION                   */
    LONG  LastStatus;           /* last failing NTSTATUS                    */
    ULONG LastR5Flags;          /* last nonzero R5 error flags              */
    ULONG InterruptsSeen;
    WCHAR ParentInstanceId[CYW43455_SDIO_PARENT_ID_CHARS];
} CYW43455_SDIO_INFO, *PCYW43455_SDIO_INFO;

/*
 * The miniport may ask the transport to register a function-1 card interrupt
 * callback with sdbus. The transport calls Callback(Context) at <= DISPATCH
 * when sdbus reports the card interrupt. The miniport then services the chip
 * (clears SDIO core intstatus) and calls IOCTL_CYW43455_SDIO_ACK_INTERRUPT,
 * which forwards to SDBUS_INTERFACE_STANDARD.AcknowledgeInterrupt.
 * DISCONNECT is synchronous: when it returns the callback is never called
 * again, so the miniport may free its context afterwards.
 */
typedef VOID CYW43455_SDIO_INTERRUPT_CALLBACK(_In_ PVOID Context);
typedef CYW43455_SDIO_INTERRUPT_CALLBACK *PCYW43455_SDIO_INTERRUPT_CALLBACK;

typedef struct _CYW43455_SDIO_CONNECT_INTERRUPT
{
    ULONG Version;
    ULONG Size;
    PCYW43455_SDIO_INTERRUPT_CALLBACK Callback;
    PVOID Context;
} CYW43455_SDIO_CONNECT_INTERRUPT, *PCYW43455_SDIO_CONNECT_INTERRUPT;

#define IOCTL_CYW43455_SDIO_TRANSFER \
    CTL_CODE(FILE_DEVICE_NETWORK, 0x900, METHOD_BUFFERED, FILE_READ_DATA | FILE_WRITE_DATA)
#define IOCTL_CYW43455_SDIO_GET_INFO \
    CTL_CODE(FILE_DEVICE_NETWORK, 0x901, METHOD_BUFFERED, FILE_READ_DATA)
#define IOCTL_CYW43455_SDIO_CONNECT_INTERRUPT \
    CTL_CODE(FILE_DEVICE_NETWORK, 0x902, METHOD_BUFFERED, FILE_READ_DATA | FILE_WRITE_DATA)
#define IOCTL_CYW43455_SDIO_DISCONNECT_INTERRUPT \
    CTL_CODE(FILE_DEVICE_NETWORK, 0x903, METHOD_BUFFERED, FILE_READ_DATA | FILE_WRITE_DATA)
#define IOCTL_CYW43455_SDIO_ACK_INTERRUPT \
    CTL_CODE(FILE_DEVICE_NETWORK, 0x904, METHOD_BUFFERED, FILE_READ_DATA | FILE_WRITE_DATA)

/* R5 response flag byte (SDIO spec 5.2): bits that indicate a failure */
#define CYW_R5_COM_CRC_ERROR        0x80
#define CYW_R5_ILLEGAL_COMMAND      0x40
#define CYW_R5_ERROR                0x08
#define CYW_R5_FUNCTION_NUMBER      0x02
#define CYW_R5_OUT_OF_RANGE         0x01
#define CYW_R5_ERROR_MASK           (CYW_R5_COM_CRC_ERROR | CYW_R5_ILLEGAL_COMMAND | \
                                     CYW_R5_ERROR | CYW_R5_FUNCTION_NUMBER | \
                                     CYW_R5_OUT_OF_RANGE)
