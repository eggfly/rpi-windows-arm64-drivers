/* SPDX-License-Identifier: MIT */
/*
 * dwc2hcd - Synopsys DWC2 USB 2.0 host controller driver for Windows ARM64
 * (UCX client). Milestones M2-M4 code: slave-mode (PIO) transfer engine,
 * control/bulk/interrupt endpoints, split transactions. NOT TESTED ON
 * HARDWARE (see ../README.md).
 *
 * Copyright (c) 2026 rpi-windows-arm64-drivers contributors.
 */

#pragma once

#include <ntddk.h>
#include <wdf.h>
#include <ucxclass.h>   /* pulls in usb.h, usbspec.h, usbioctl.h, usbdlib.h */

#include "dwc2_regs.h"

#define DWC2_POOL_TAG           '2CWD'
#define DWC2_DRIVER_VERSION     0x00000801u     /* 0.8.1: root port hub depth limit 5 */
#define DWC2_NUM_ROOT_PORTS     1

#define DWC2_MAX_CHANNELS       16
#define DWC2_NO_CHANNEL         0xFF
#define DWC2_TT_SLOT_MAX        8       /* FreeBSD DWC_OTG_TT_SLOT_MAX */
#define DWC2_FRAME_MASK         0x7FF   /* FreeBSD DWC_OTG_FRAME_MASK */
#define DWC2_TIMER_MS           10      /* FreeBSD DWC_OTG_HOST_TIMER_RATE */
#define DWC2_MAX_PACKET_BYTES   1024
#define DWC2_TRACE_ENTRIES      4096    /* power of two */
#define DWC2_PORT_HISTORY       16      /* power of two */

/* USB endpoint types (bmAttributes & 3) */
#define DWC2_EP_CONTROL         0
#define DWC2_EP_ISOCH           1
#define DWC2_EP_BULK            2
#define DWC2_EP_INTERRUPT       3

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
    Dwc2StagePortEnabled = 11,      /* HPRT.PRTENA after a reset */
    Dwc2StageUsbDevice = 12,        /* UCX created a USB device */
    Dwc2StageAddressed = 13,        /* SET_ADDRESS completed at least once */
    Dwc2StageMailboxPower = 0x40,   /* DiagFailStage only: Pi5Mailbox power-on failed */
    Dwc2StageProbeOnly = 0x41,      /* DiagFailStage only: ProbeOnly=1 stopped after reading the IDs */
    Dwc2StageGuardTripped = 0x80,   /* boot-loop guard skipped hardware access */
    Dwc2StageHwDisabled = 0x81      /* DisableHardwareAccess=1 */
} DWC2_STAGE;

typedef struct _DWC2_DEVICE DWC2_DEVICE, *PDWC2_DEVICE;
typedef struct _DWC2_TD DWC2_TD, *PDWC2_TD;
typedef struct _DWC2_ENDPOINT DWC2_ENDPOINT, *PDWC2_ENDPOINT;
typedef struct _DWC2_USBDEV DWC2_USBDEV, *PDWC2_USBDEV;
typedef struct _DWC2_ISO_EP DWC2_ISO_EP, *PDWC2_ISO_EP;

/* Returns TRUE while the TD is still busy (FreeBSD dwc_otg_cmd_t semantics). */
typedef BOOLEAN DWC2_TD_FN(_Inout_ PDWC2_DEVICE Dev, _Inout_ PDWC2_TD Td);
typedef DWC2_TD_FN *PDWC2_TD_FN;

/* channel state values of DWC2_TD.State (FreeBSD DWC_CHAN_ST_*) */
#define DWC2_ST_START           0
#define DWC2_ST_WAIT_ANE        1
#define DWC2_ST_WAIT_S_ANE      2
#define DWC2_ST_WAIT_C_ANE      3
#define DWC2_ST_WAIT_C_PKT      4

/* One transfer stage (SETUP, DATA or STATUS); see hcd.c. */
struct _DWC2_TD {
    PDWC2_TD_FN     Func;
    PUCHAR          Buf;            /* system VA of the data (setup packet for SETUP) */
    ULONG           TxBytes;
    ULONG           Offset;         /* bytes done */
    ULONG           Remainder;      /* bytes left */
    ULONG           HcChar;
    ULONG           HcSplt;
    USHORT          Mps;
    UCHAR           Channel;        /* DWC2_NO_CHANNEL if none */
    UCHAR           ErrCnt;
    UCHAR           TmrRes;
    UCHAR           TmrVal;
    UCHAR           EpType;
    UCHAR           TtStartSlot;
    UCHAR           TtCompleteSlot;
    UCHAR           State;
    UCHAR           NakStreak;      /* not in FreeBSD: back-off for NAKing bulk IN */
    BOOLEAN         ErrorAny;
    BOOLEAN         ErrorStall;
    BOOLEAN         AltNext;        /* short packet: continue with the next TD */
    BOOLEAN         ShortPkt;
    BOOLEAN         Toggle;
    BOOLEAN         SetToggle;
    BOOLEAN         GotShort;
    BOOLEAN         TtScheduled;
    BOOLEAN         DidNak;
    BOOLEAN         IsDataStage;
};

/* A transfer (one URB, or the driver's own SET_ADDRESS). */
typedef struct _DWC2_XFER {
    LIST_ENTRY      Link;           /* Dev->ActiveList or Dev->DoneList */
    PDWC2_ENDPOINT  Ep;
    WDFREQUEST      Request;        /* NULL for internal transfers */
    PURB            Urb;
    DWC2_TD         Td[3];
    UCHAR           NumTd;
    UCHAR           Cur;            /* index of the TD being worked on */
    BOOLEAN         Active;         /* on ActiveList */
    BOOLEAN         Done;           /* on DoneList */
    BOOLEAN         Internal;
    BOOLEAN         IsControl;
    BOOLEAN         DataIn;
    UCHAR           Setup[8];
    ULONG           Length;         /* requested data length */
    ULONG           Actual;
    USBD_STATUS     UsbdStatus;
    NTSTATUS        Status;
    ULONG           DeadlineTick;   /* 0 = no timeout, else Dev->Tick10ms value */
    ULONG           Serial;
    BOOLEAN         Canceled;      /* the cancel routine owns the request */
} DWC2_XFER, *PDWC2_XFER;

/* UCXENDPOINT context. */
struct _DWC2_ENDPOINT {
    PDWC2_DEVICE    Dev;
    PDWC2_USBDEV    UsbDev;
    UCXENDPOINT     Ucx;
    WDFQUEUE        Queue;
    UCHAR           EpAddress;      /* bEndpointAddress, 0 for the default endpoint */
    UCHAR           Type;           /* DWC2_EP_* */
    UCHAR           Interval;       /* bInterval */
    UCHAR           Mult;           /* HS high-bandwidth transactions per uframe (1..3) */
    USHORT          Mps;
    BOOLEAN         IsDefault;
    BOOLEAN         Toggle;         /* next data toggle (bulk/interrupt) */
    BOOLEAN         Enabled;
    ULONG           IntervalMs;     /* polling interval in ms (interrupt) */
    DWC2_XFER       Xfer;           /* the in-flight URB (queues are sequential) */
    PDWC2_ISO_EP    Iso;            /* isochronous endpoints only (iso.c), else NULL */
    ULONG           IsoBwNs;        /* reserved FS bus time per frame, 0 when not enabled */
};

/* UCXUSBDEVICE context. */
struct _DWC2_USBDEV {
    PDWC2_DEVICE    Dev;
    UCXUSBDEVICE    Ucx;
    USB_DEVICE_SPEED Speed;
    UCHAR           Address;        /* 0 until EvtUsbDeviceAddress succeeds */
    UCHAR           TtHubAddress;   /* split: USB address of the HS hub with the TT */
    UCHAR           TtPort;         /* split: port on that hub */
    BOOLEAN         UseSplit;
    BOOLEAN         IsHub;
    ULONG           NumberOfTTs;
    ULONG           TTThinkTime;
    ULONG           PortPathDepth;
    ULONG           TTHubDepth;
    ULONG           PortPath[6];
    UCXUSBDEVICE    TtHub;
    PDWC2_ENDPOINT  Ep0;
    DWC2_XFER       AddrXfer;       /* SET_ADDRESS issued by the driver */
    WDFREQUEST      AddrRequest;    /* pending EvtUsbDeviceAddress request */
    UCHAR           PendingAddress;
    ULONG           Serial;
};

/* per host channel software state (FreeBSD struct dwc_otg_chan_state + diag) */
typedef struct _DWC2_CHAN {
    BOOLEAN         Allocated;
    BOOLEAN         WaitHalted;
    ULONG           HcInt;          /* accumulated, consumed by the TD functions */
    ULONG           LastHcInt;      /* diagnostics */
    ULONG           LastHcChar;
    ULONG           LastHcSplt;
    ULONG           Uses;
} DWC2_CHAN;

typedef struct _DWC2_COUNTERS {
    volatile LONG   Isr, Dpc, Sof, PortChange, RootHubRequests, UsbDeviceAdd;
    volatile LONG   Nak, Ack, Nyet, Stall, XactErr, BblErr, FrmOvrun, DataTglErr, ChHltd, AhbErr;
    volatile LONG   Ssplit, Csplit, CsplitNyet, SplitMissed, RxOverflow;
    volatile LONG   XferStarted, XferOk, XferError, XferStall, XferCancelled, XferTimeout;
    volatile LONG   ControlXfers, BulkXfers, InterruptXfers, IsochRejected;
    volatile LONG   ChannelBusy, FifoBusy, AddressOk, AddressFail, IntTx, IntTxNoChange;
    volatile LONG   TraceDumps;
    /* isochronous (iso.c) */
    volatile LONG   IsoUrbs, IsoUrbOk, IsoUrbFailed, IsoUrbCancelled, IsoNoSlot, IsoBadStart;
    volatile LONG   IsoPktOk, IsoPktErr, IsoPktLate, IsoPktMissed, IsoPktOverrun;
    volatile LONG   IsoNoChannel, IsoFifoFull, IsoUnderrun, IsoResync, IsoFrameSkip;
    volatile LONG   IsoBytesOut, IsoBytesIn, IsoBwReject;
    volatile LONG   IsoArmLate;
} DWC2_COUNTERS;

typedef struct _DWC2_TRACE_ENTRY {
    ULONG           Tick;           /* HFNUM-derived 125 us count (low 32 bits) */
    USHORT          Code;
    USHORT          Arg0;
    ULONG           Arg1;
    ULONG           Arg2;
} DWC2_TRACE_ENTRY;

struct _DWC2_DEVICE {
    WDFDEVICE       Device;
    UCXCONTROLLER   Controller;
    UCXROOTHUB      RootHub;
    WDFINTERRUPT    Interrupt;          /* NULL in the inert mode */
    WDFSPINLOCK     PortLock;           /* protects PortChange */
    WDFSPINLOCK     CancelLock;         /* request ownership, see xfer.c; taken before the interrupt lock */
    WDFTIMER        PortResetTimer;
    WDFTIMER        HousekeepingTimer;  /* every DWC2_TIMER_MS */
    WDFWORKITEM     DiagWorkItem;

    /* resources */
    volatile UCHAR *Regs;
    SIZE_T          RegsLength;
    PHYSICAL_ADDRESS RegsPhysical;
    ULONG           IrqRawVector;
    ULONG           IrqTranslatedVector;

    /* hardware identity (read in D0Entry) */
    BOOLEAN         HwReady;            /* MMIO usable and interrupts may be serviced */
    ULONG           SnpsId;
    ULONG           HwCfg[4];
    ULONG           GusbCfg;
    ULONG           NumChannels;
    ULONG           FifoDepthWords;
    ULONG           FifoRx, FifoNpTx, FifoPTx;      /* bytes */

    /* root port (software change bits use USB 2.0 hub wPortChange layout) */
    USHORT          PortChange;
    BOOLEAN         PortResetActive;
    ULONG           PortResetPolls;     /* 10 ms polls for PRTENA after the reset */
    ULONG           PortHistory[DWC2_PORT_HISTORY];
    volatile LONG   PortHistoryIndex;

    /* ---- everything below is protected by the interrupt lock ---- */
    ULONG           IrqMask;            /* GINTMSK shadow (FreeBSD sc_irq_mask) */
    ULONG           LastRxStatus;       /* popped GRXSTSP not yet consumed */
    ULONG           CurrentRxBytes;
    ULONG           CurrentRxFifo;
    ULONG           ActiveRxCh;         /* bit per channel expecting RX data */
    USHORT          LastFrameNum;       /* HFNUM & DWC2_FRAME_MASK */
    UCHAR           TmrVal;             /* increments every DWC2_TIMER_MS */
    BOOLEAN         NeedSof;
    BOOLEAN         XferComplete;
    DWC2_CHAN       Chan[DWC2_MAX_CHANNELS];
    LIST_ENTRY      ActiveList;
    LIST_ENTRY      DoneList;
    ULONG           Tick10ms;
    ULONG           FrameExt;           /* software-extended HFNUM (125 us units at HS) */
    USHORT          FrameLast14;
    ULONG           AddressBitmap[4];   /* USB addresses 1..127 */
    ULONG           Bounce[DWC2_MAX_PACKET_BYTES / 4];
    ULONG           LastHcIntAny;

    /* ISR -> DPC hand-off (port events) */
    volatile LONG   PendingGintsts;
    volatile LONG   PendingHprtChange;

    DWC2_COUNTERS   Cnt;
    volatile LONG   Serial;
    ULONG           LastDeviceAddSpeed;
    ULONG           LastPortPath;       /* packed: depth, ttdepth, path[0..1] */
    ULONG           LastTtInfo;         /* packed: tt hub addr, tt port, numTTs */
    ULONG           LastErrorHcInt;
    ULONG           LastErrorHcChar;
    ULONG           LastErrorHcSplt;
    ULONG           LastXferInfo;       /* packed: addr, ep, type, usbd status low byte */
    ULONG           LastXferUsbd;

    /* trace ring (written at any IRQL) */
    DWC2_TRACE_ENTRY *Trace;
    volatile LONG   TraceIndex;
    LONG            TraceFreeze;            /* 0 running, >0 countdown, <0 frozen */
    ULONG           TraceFreezeOnIsoError;  /* Parameters\\TraceFreezeOnIsoError */

    /* diagnostics / safety */
    ULONG           DiagStage;
    ULONG           DiagFailStage;
    NTSTATUS        DiagStatus;
    ULONG           DisableHardwareAccess;  /* Parameters\DisableHardwareAccess */
    BOOLEAN         Inert;                  /* decided in DeviceAdd: no interrupt, no MMIO */
    ULONG           HousekeepingCount;

    /* policy (Parameters, read in D0Entry) */
    ULONG           ForceFullSpeed;         /* 1 (default): HCFG.FSLSSUPP, root port never goes HS */
    ULONG           PowerOnViaMailbox;      /* 1: switch the USB domain on through Pi5Mailbox first */
    ULONG           ProgramHfir;            /* 1 (default): set HFIR after port enable */
    ULONG           HfirBefore, HfirAfter;
    ULONG           MboxPowerStatus, MboxState, MboxPolls;
    PVOID           MboxLeakedWait;
    ULONG           MailboxIgnoreState;     /* 1: proceed after an accepted SET even if GET says 0 */
    ULONG           MboxIgnored;
    /* isochronous (iso.c), protected by the interrupt lock */
    PDWC2_ISO_EP    IsoEp[8];               /* DWC2_ISO_MAX_EPS registered isochronous endpoints */
    ULONG           IsoLastFrame;           /* FrameExt of the last frame the scheduler ran */
    BOOLEAN         IsoFrameValid;
    ULONG           IsoBwNs;                /* sum of reserved FS bus time per frame */
    ULONG           ProbeOnly;              /* 1: read GSNPSID/GHWCFG only, then stop */
    ULONG           BootStart;              /* Dwc2BootGateOpen result: 1 session arm, 2 EnableAtBoot */
    BOOLEAN         BootGuardCleared;
    ULONG           HwStartTick;            /* Tick10ms when the controller came up */
    ULONG           MailboxOpenWaitMs;      /* wait for Pi5Mailbox to appear (boot start) */         /* a timed-out Pi5Mailbox IRP may still complete into this */
};

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DWC2_DEVICE, Dwc2GetDevice)

/* Context attached to the UCXCONTROLLER and UCXROOTHUB objects. */
typedef struct _DWC2_UCX_CONTEXT {
    PDWC2_DEVICE    Dev;
} DWC2_UCX_CONTEXT, *PDWC2_UCX_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DWC2_UCX_CONTEXT, Dwc2GetUcxContext)
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DWC2_USBDEV, Dwc2GetUsbDev)
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DWC2_ENDPOINT, Dwc2GetEndpoint)

/* Endpoint queue context: back pointer to the endpoint. */
typedef struct _DWC2_QUEUE_CONTEXT {
    PDWC2_ENDPOINT  Ep;
} DWC2_QUEUE_CONTEXT, *PDWC2_QUEUE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DWC2_QUEUE_CONTEXT, Dwc2GetQueueContext)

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

/* trace ring codes (dumped by diag.c, decoded in tools/README or by hand) */
enum {
    TrIsr = 1,          /* a0=0, a1=gintsts, a2=hfnum */
    TrPort,             /* a1=hprt */
    TrChanStart,        /* a0=ch, a1=hcchar, a2=hcsplt<<? (hctsiz) */
    TrChanInt,          /* a0=ch, a1=hcint, a2=hcchar */
    TrRxStatus,         /* a1=grxstsp */
    TrXferStart,        /* a0=type, a1=serial, a2=addr|ep<<8|len<<16 */
    TrXferDone,         /* a0=type, a1=serial, a2=usbd status */
    TrCancel,           /* a1=serial */
    TrTimeout,          /* a1=serial */
    TrAddress,          /* a0=addr, a1=status */
    TrUcx,              /* a0=callback id, a1, a2 */
    TrSplitMiss,        /* a0=td state, a1=frame, a2=start slot */
    TrError,            /* a0=where, a1, a2 */
    TrIso               /* a0=event (DWC2_ISO_TR_*), a1, a2; see iso.c */
};

FORCEINLINE VOID Dwc2Tr(_In_ PDWC2_DEVICE Dev, _In_ USHORT Code, _In_ ULONG A0, _In_ ULONG A1, _In_ ULONG A2)
{
    DWC2_TRACE_ENTRY *e;
    LONG i;

    if (Dev->Trace == NULL || Dev->TraceFreeze < 0) {
        return;
    }
    if (Dev->TraceFreeze > 0 && --Dev->TraceFreeze == 0) {
        Dev->TraceFreeze = -1;      /* frozen until the next DumpTrace */
    }
    i = InterlockedIncrement(&Dev->TraceIndex) & (DWC2_TRACE_ENTRIES - 1);
    e = &Dev->Trace[i];
    e->Tick = Dev->FrameExt;
    e->Code = Code;
    e->Arg0 = (USHORT)A0;
    e->Arg1 = A1;
    e->Arg2 = A2;
}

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
EVT_WDF_TIMER Dwc2EvtHousekeepingTimer;
ULONG Dwc2ReadHprtLocked(_In_ PDWC2_DEVICE Dev);
VOID Dwc2ModifyHprt(_In_ PDWC2_DEVICE Dev, _In_ ULONG SetBits, _In_ ULONG ClearBits, _In_ ULONG W1cBits);
VOID Dwc2AcquireHw(_In_ PDWC2_DEVICE Dev);
VOID Dwc2ReleaseHw(_In_ PDWC2_DEVICE Dev);
VOID Dwc2PortHistory(_In_ PDWC2_DEVICE Dev, _In_ ULONG Hprt);
VOID Dwc2UpdateFrameExt(_In_ PDWC2_DEVICE Dev);

/* hcd.c (FreeBSD-derived transfer engine; all called with the interrupt lock held) */
VOID Dwc2HcdInitFifo(_In_ PDWC2_DEVICE Dev);
VOID Dwc2HcdPoll(_In_ PDWC2_DEVICE Dev);
VOID Dwc2HcdEnableSof(_In_ PDWC2_DEVICE Dev);
VOID Dwc2HcdTimerTick(_In_ PDWC2_DEVICE Dev);
VOID Dwc2HcdSetupXfer(_In_ PDWC2_DEVICE Dev, _Inout_ PDWC2_XFER Xfer, _In_opt_ PUCHAR Data);
VOID Dwc2HcdStopXfer(_In_ PDWC2_DEVICE Dev, _Inout_ PDWC2_XFER Xfer);
VOID Dwc2HcdHaltAll(_In_ PDWC2_DEVICE Dev);
/* hcd.c helpers shared with iso.c (interrupt lock held) */
VOID Dwc2WriteFifo(_In_ PDWC2_DEVICE Dev, _In_reads_bytes_(Count) const UCHAR *Src, _In_ ULONG Fifo, _In_ ULONG Count);
VOID Dwc2ReadFifo(_In_ PDWC2_DEVICE Dev, _Out_writes_bytes_(Count) PUCHAR Dst, _In_ ULONG Count);
VOID Dwc2CommonRxAck(_In_ PDWC2_DEVICE Dev);
BOOLEAN Dwc2ChannelAlloc(_In_ PDWC2_DEVICE Dev, _Inout_ PDWC2_TD Td, _In_ BOOLEAN IsOut);
VOID Dwc2ChannelFree(_In_ PDWC2_DEVICE Dev, _Inout_ PDWC2_TD Td);
VOID Dwc2StartChannel(_In_ PDWC2_DEVICE Dev, _In_ ULONG Ch, _In_ ULONG Hctsiz, _In_ ULONG Hcsplt, _In_ ULONG Hcchar);

/* ---- isochronous (iso.c) ----
 * Full-speed, non-split isochronous endpoints only (the TypixDeck case with
 * ForceFullSpeed = 1). One packet per (bInterval) frame, scheduled from the
 * SOF interrupt. See iso.c and ../ISO_INTEGRATION.md. */
#define DWC2_ISO_MAX_EPS        8       /* size of DWC2_DEVICE.IsoEp */
#define DWC2_ISO_MAX_URBS       16      /* queued URBs per endpoint */
#define DWC2_ISO_MAX_INFLIGHT   2       /* packets on host channels per endpoint */
#define DWC2_ISO_MAX_PACKETS_FS 255     /* USB driver stack limit for full speed */
#define DWC2_ISO_ASAP_LEAD      2       /* frames between submit and the first OUT packet */
#define DWC2_ISO_START_WINDOW   1024    /* |StartFrame - now| beyond this: BAD_START_FRAME */
#define DWC2_ISO_FS_BUDGET_NS   800000u /* isochronous bus time per 1 ms frame (USB 2.0 allows 90 %) */

typedef struct _DWC2_ISO_URB {
    WDFREQUEST      Request;        /* ownership token, as DWC2_XFER.Request */
    PURB            Urb;
    PUCHAR          Buffer;         /* system VA of the transfer buffer */
    ULONG           Seq;            /* submission order */
    ULONG           StartFrame;     /* FrameExt of packet 0 */
    ULONG           NumPackets;
    ULONG           NextArm;        /* next packet to arm (or to retire as late) */
    ULONG           Resolved;       /* packets with a final status */
    ULONG           InFlight;       /* packets on host channels */
    ULONG           ErrorCount;
    ULONG           Bytes;
    NTSTATUS        Status;
    USBD_STATUS     UsbdStatus;
    UCHAR           State;          /* DWC2_ISO_URB_* */
    BOOLEAN         Canceled;
    BOOLEAN         Claimed;        /* Dwc2IsoCompleteDone is completing it */
} DWC2_ISO_URB, *PDWC2_ISO_URB;

typedef struct _DWC2_ISO_FLIGHT {
    BOOLEAN         Used;
    BOOLEAN         Overrun;
    PDWC2_ISO_URB   Urb;
    ULONG           Packet;
    ULONG           Frame;          /* FrameExt the packet is on the wire */
    ULONG           Len;            /* OUT: bytes written, IN: bytes received */
    DWC2_TD         Td;             /* only Td.Channel is used (hcd.c channel pool) */
} DWC2_ISO_FLIGHT, *PDWC2_ISO_FLIGHT;

struct _DWC2_ISO_EP {
    PDWC2_ENDPOINT  Ep;
    BOOLEAN         In;
    BOOLEAN         NextValid;      /* NextFrame continues the stream (ASAP) */
    BOOLEAN         Starved;        /* underrun already counted */
    BOOLEAN         Streaming;      /* has carried at least one packet since the last resync */
    ULONG           Interval;       /* frames between packets: 2^(bInterval-1) */
    ULONG           NextFrame;
    ULONG           SeqNext;
    DWC2_ISO_URB    Urbs[DWC2_ISO_MAX_URBS];
    DWC2_ISO_FLIGHT Fl[DWC2_ISO_MAX_INFLIGHT];
};

PDWC2_ISO_EP Dwc2IsoAlloc(VOID);
VOID Dwc2IsoFree(_In_opt_ PDWC2_ISO_EP Iso);
NTSTATUS Dwc2IsoAttach(_In_ PDWC2_DEVICE Dev, _Inout_ PDWC2_ENDPOINT Ep, _In_ PDWC2_ISO_EP Iso);
VOID Dwc2IsoDetach(_In_opt_ PDWC2_DEVICE Dev, _Inout_ PDWC2_ENDPOINT Ep);
VOID Dwc2IsoSubmit(_In_ PDWC2_DEVICE Dev, _In_ PDWC2_ENDPOINT Ep, _In_ WDFREQUEST Request, _In_ PURB Urb);
VOID Dwc2IsoRun(_In_ PDWC2_DEVICE Dev);                    /* hcd.c Dwc2HcdPoll, interrupt lock held */
VOID Dwc2IsoCompleteDone(_In_ PDWC2_DEVICE Dev);           /* <= DISPATCH_LEVEL, no lock held */
VOID Dwc2IsoFailAll(_In_ PDWC2_DEVICE Dev, _In_ NTSTATUS Status, _In_ USBD_STATUS UsbdStatus);
NTSTATUS Dwc2IsoEndpointsConfigure(_In_ PDWC2_DEVICE Dev, _Inout_ PENDPOINTS_CONFIGURE Cfg);
EVT_UCX_ENDPOINT_GET_ISOCH_TRANSFER_PATH_DELAYS Dwc2IsoEvtGetPathDelays;

/* xfer.c */
EVT_WDF_IO_QUEUE_IO_INTERNAL_DEVICE_CONTROL Dwc2EvtEndpointIoInternalDeviceControl;
VOID Dwc2XferFinishLocked(_In_ PDWC2_DEVICE Dev, _Inout_ PDWC2_XFER Xfer, _In_ NTSTATUS Status, _In_ USBD_STATUS UsbdStatus);
VOID Dwc2XferCompleteDone(_In_ PDWC2_DEVICE Dev);
VOID Dwc2XferFailAll(_In_ PDWC2_DEVICE Dev, _In_ NTSTATUS Status, _In_ USBD_STATUS UsbdStatus);
VOID Dwc2XferCheckTimeouts(_In_ PDWC2_DEVICE Dev);

/* usbdevice.c */
EVT_UCX_CONTROLLER_USBDEVICE_ADD Dwc2EvtControllerUsbDeviceAdd;
VOID Dwc2AddressComplete(_In_ PDWC2_DEVICE Dev, _Inout_ PDWC2_USBDEV UsbDev, _In_ NTSTATUS Status);

/* controller.c */
NTSTATUS Dwc2CreateUcxController(_In_ PDWC2_DEVICE Dev);
EVT_UCX_CONTROLLER_QUERY_USB_CAPABILITY Dwc2EvtControllerQueryUsbCapability;
EVT_UCX_CONTROLLER_GET_CURRENT_FRAMENUMBER Dwc2EvtControllerGetCurrentFrameNumber;
EVT_UCX_CONTROLLER_RESET Dwc2EvtControllerReset;

/* roothub.c */
NTSTATUS Dwc2CreateRootHub(_In_ PDWC2_DEVICE Dev);
VOID Dwc2RootHubPortEvent(_In_ PDWC2_DEVICE Dev, _In_ USHORT ChangeBits);
EVT_WDF_TIMER Dwc2EvtPortResetTimer;

/* diag.c */
VOID Dwc2DiagStage(_In_ PDWC2_DEVICE Dev, _In_ DWC2_STAGE Stage);
VOID Dwc2DiagFail(_In_ PDWC2_DEVICE Dev, _In_ DWC2_STAGE Stage, _In_ NTSTATUS Status);
VOID Dwc2DiagFlush(_In_ PDWC2_DEVICE Dev);
VOID Dwc2DiagDriverEntry(VOID);
ULONG Dwc2BootGateOpen(VOID);
BOOLEAN Dwc2SafetyInert(VOID);
ULONG Dwc2ReadParam(_In_ PCWSTR Name, _In_ ULONG Default);
VOID Dwc2ProgramHfir(_In_ PDWC2_DEVICE Dev);

/* power.c */
NTSTATUS Dwc2PowerOnViaMailbox(_In_ PDWC2_DEVICE Dev);
NTSTATUS Dwc2GuardBegin(_In_ PDWC2_DEVICE Dev, _Out_ PBOOLEAN Tripped);
VOID Dwc2GuardEnd(_In_ PDWC2_DEVICE Dev);
EVT_WDF_WORKITEM Dwc2EvtDiagWorkItem;
