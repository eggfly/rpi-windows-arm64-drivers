/* SPDX-License-Identifier: MIT */
/*
 * dwc2hcd: resources, core bring-up (reset, host mode), ISR/DPC shell.
 *
 * The init order follows the DWC2 programming model as also implemented by
 * FreeBSD dwc_otg_init() (BSD-2-Clause, see ../NOTICE.md): soft reset, force
 * host mode, ungate clocks, select FS/LS PHY clock, enable the port
 * interrupt. The code here is written fresh; no FreeBSD code was copied.
 *
 * Copyright (c) 2026 rpi-windows-arm64-drivers contributors.
 */

#include "dwc2hcd.h"

#ifdef ALLOC_PRAGMA
#pragma alloc_text(PAGE, Dwc2EvtPrepareHardware)
#pragma alloc_text(PAGE, Dwc2EvtReleaseHardware)
#endif

static VOID
Dwc2SleepMs(_In_ ULONG Milliseconds)
{
    LARGE_INTEGER interval;

    interval.QuadPart = -10000LL * (LONGLONG)Milliseconds;
    (VOID)KeDelayExecutionThread(KernelMode, FALSE, &interval);
}

/* Poll Offset until (value & Mask) == Want, in 10 us steps. PASSIVE_LEVEL. */
static BOOLEAN
Dwc2Poll(_In_ PDWC2_DEVICE Dev, _In_ ULONG Offset, _In_ ULONG Mask, _In_ ULONG Want,
         _In_ ULONG TimeoutUs)
{
    ULONG waited;

    for (waited = 0; waited <= TimeoutUs; waited += 10) {
        if ((Dwc2Read(Dev, Offset) & Mask) == Want) {
            return TRUE;
        }
        KeStallExecutionProcessor(10);
    }
    return FALSE;
}

_Use_decl_annotations_
NTSTATUS
Dwc2EvtPrepareHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated)
{
    PDWC2_DEVICE dev = Dwc2GetDevice(Device);
    PCM_PARTIAL_RESOURCE_DESCRIPTOR desc, raw;
    ULONG count, i;
    BOOLEAN haveIrq = FALSE;

    PAGED_CODE();

    count = WdfCmResourceListGetCount(ResourcesTranslated);
    for (i = 0; i < count; i++) {
        desc = WdfCmResourceListGetDescriptor(ResourcesTranslated, i);
        raw = WdfCmResourceListGetDescriptor(ResourcesRaw, i);
        if (desc == NULL) {
            continue;
        }
        switch (desc->Type) {
        case CmResourceTypeMemory:
        case CmResourceTypeMemoryLarge:
            if (dev->Regs == NULL) {
                PHYSICAL_ADDRESS start;
                ULONGLONG length = RtlCmDecodeMemIoResource(desc, (PULONGLONG)&start.QuadPart);

                /* The register map ends at the FIFO windows; 64 KB covers both. */
                if (length < 0x1000) {
                    Dwc2DiagFail(dev, Dwc2StagePrepareHardware, STATUS_DEVICE_CONFIGURATION_ERROR);
                    return STATUS_DEVICE_CONFIGURATION_ERROR;
                }
                dev->Regs = (volatile UCHAR *)MmMapIoSpaceEx(start, (SIZE_T)length,
                                                             PAGE_READWRITE | PAGE_NOCACHE);
                if (dev->Regs == NULL) {
                    Dwc2DiagFail(dev, Dwc2StagePrepareHardware, STATUS_INSUFFICIENT_RESOURCES);
                    return STATUS_INSUFFICIENT_RESOURCES;
                }
                dev->RegsPhysical = start;
                dev->RegsLength = (SIZE_T)length;
            }
            break;
        case CmResourceTypeInterrupt:
            haveIrq = TRUE;
            dev->IrqTranslatedVector = desc->u.Interrupt.Vector;
            if (raw != NULL && raw->Type == CmResourceTypeInterrupt) {
                dev->IrqRawVector = raw->u.Interrupt.Vector;
            }
            break;
        default:
            break;
        }
    }

    if (dev->Regs == NULL || !haveIrq) {
        Dwc2Trace("missing resources: mmio=%p irq=%u", (PVOID)dev->Regs, haveIrq);
        Dwc2DiagFail(dev, Dwc2StagePrepareHardware, STATUS_DEVICE_CONFIGURATION_ERROR);
        Dwc2DiagFlush(dev);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    Dwc2Trace("MMIO %I64X len %Ix, GSI %u", dev->RegsPhysical.QuadPart, dev->RegsLength,
              dev->IrqRawVector);
    Dwc2DiagStage(dev, Dwc2StagePrepareHardware);
    Dwc2DiagFlush(dev);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS
Dwc2EvtReleaseHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesTranslated)
{
    PDWC2_DEVICE dev = Dwc2GetDevice(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);
    PAGED_CODE();

    if (dev->Regs != NULL) {
        MmUnmapIoSpace((PVOID)dev->Regs, dev->RegsLength);
        dev->Regs = NULL;
    }
    return STATUS_SUCCESS;
}

/*
 * Core soft reset: wait for the AHB master to go idle, request CSFTRST,
 * wait for the core to clear it, wait for AHB idle again.
 */
static NTSTATUS
Dwc2CoreReset(_In_ PDWC2_DEVICE Dev)
{
    if (!Dwc2Poll(Dev, DWC2_GRSTCTL, GRSTCTL_AHBIDLE, GRSTCTL_AHBIDLE, 100000)) {
        return STATUS_IO_TIMEOUT;
    }
    Dwc2Write(Dev, DWC2_GRSTCTL, GRSTCTL_CSFTRST);
    if (!Dwc2Poll(Dev, DWC2_GRSTCTL, GRSTCTL_CSFTRST, 0, 100000)) {
        return STATUS_IO_TIMEOUT;
    }
    if (!Dwc2Poll(Dev, DWC2_GRSTCTL, GRSTCTL_AHBIDLE, GRSTCTL_AHBIDLE, 100000)) {
        return STATUS_IO_TIMEOUT;
    }
    Dwc2SleepMs(10);
    return STATUS_SUCCESS;
}

static NTSTATUS
Dwc2CoreInitHost(_In_ PDWC2_DEVICE Dev)
{
    ULONG v;
    NTSTATUS status;

    /* 1. Identify. A powered-off or absent core reads 0 or all ones. */
    Dev->SnpsId = Dwc2Read(Dev, DWC2_GSNPSID);
    Dev->HwCfg[0] = Dwc2Read(Dev, DWC2_GHWCFG1);
    Dev->HwCfg[1] = Dwc2Read(Dev, DWC2_GHWCFG2);
    Dev->HwCfg[2] = Dwc2Read(Dev, DWC2_GHWCFG3);
    Dev->HwCfg[3] = Dwc2Read(Dev, DWC2_GHWCFG4);
    Dwc2Trace("GSNPSID %08X GHWCFG1-4 %08X %08X %08X %08X", Dev->SnpsId,
              Dev->HwCfg[0], Dev->HwCfg[1], Dev->HwCfg[2], Dev->HwCfg[3]);
    if ((Dev->SnpsId & DWC2_SNPSID_MASK) != DWC2_SNPSID_OT) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Dev->NumChannels = GHWCFG2_NUMHSTCHNL(Dev->HwCfg[1]);
    Dev->FifoDepthWords = GHWCFG3_DFIFODEPTH(Dev->HwCfg[2]);
    Dwc2DiagStage(Dev, Dwc2StageCoreId);

    /* 2. Quiesce: global interrupt off, nothing unmasked. */
    Dwc2Write(Dev, DWC2_GAHBCFG, 0);
    Dwc2Write(Dev, DWC2_GINTMSK, 0);

    /* 3. Soft reset (the PHY selection in GUSBCFG survives it). */
    status = Dwc2CoreReset(Dev);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    Dwc2DiagStage(Dev, Dwc2StageCoreReset);

    /*
     * 4. Force host mode. The PHY interface bits were set up by the boot
     * firmware for the on-chip UTMI+ PHY and are left untouched.
     */
    v = Dwc2Read(Dev, DWC2_GUSBCFG);
    v &= ~(GUSBCFG_FORCEDEVMODE | GUSBCFG_HNPCAP | GUSBCFG_SRPCAP);
    v |= GUSBCFG_FORCEHOSTMODE;
    Dwc2Write(Dev, DWC2_GUSBCFG, v);
    Dwc2SleepMs(25);
    if (!Dwc2Poll(Dev, DWC2_GINTSTS, GINTSTS_CURMOD, GINTSTS_CURMOD, 200000)) {
        return STATUS_DEVICE_NOT_READY;
    }
    Dev->GusbCfg = Dwc2Read(Dev, DWC2_GUSBCFG);
    Dwc2DiagStage(Dev, Dwc2StageHostMode);

    /* 5. Ungate PHY/core clocks. */
    Dwc2Write(Dev, DWC2_PCGCCTL, 0);

    /* 6. HS-capable UTMI+ PHY: FS/LS clock is derived from the 30/60 MHz PHY clock. */
    v = Dwc2Read(Dev, DWC2_HCFG);
    v &= ~(HCFG_FSLSPCLKSEL_MASK | HCFG_FSLSSUPP);
    v |= HCFG_FSLSPCLKSEL_30_60;
    Dwc2Write(Dev, DWC2_HCFG, v);

    /*
     * 7. FIFO sizing (GRXFSIZ/GNPTXFSIZ/HPTXFSIZ) and channel setup are M2
     * work; the reset defaults are kept and only reported.
     */

    /* 8. Clear stale status, unmask port + disconnect, global enable (slave mode). */
    Dwc2Write(Dev, DWC2_GINTSTS, 0xFFFFFFFFu);
    Dwc2ModifyHprt(Dev, 0, 0, HPRT_CHANGE_BITS);
    Dwc2Write(Dev, DWC2_GINTMSK, GINT_PRTINT | GINT_DISCONNINT);
    Dwc2Write(Dev, DWC2_GAHBCFG, GAHBCFG_GLBLINTRMSK);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS
Dwc2EvtD0Entry(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE PreviousState)
{
    PDWC2_DEVICE dev = Dwc2GetDevice(Device);
    BOOLEAN tripped = FALSE;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(PreviousState);

    /*
     * Never fail D0Entry because of the hardware: a failed start would only
     * make PnP retry. Leave the controller started but inert and report why.
     */
    status = Dwc2GuardBegin(dev, &tripped);
    if (tripped || !NT_SUCCESS(status)) {
        Dwc2DiagFail(dev, dev->DisableHardwareAccess ? Dwc2StageHwDisabled : Dwc2StageGuardTripped,
                     status);
        Dwc2DiagFlush(dev);
        return STATUS_SUCCESS;
    }
    Dwc2DiagStage(dev, Dwc2StageD0Begin);

    status = Dwc2CoreInitHost(dev);
    if (!NT_SUCCESS(status)) {
        Dwc2Trace("core init failed %08X at stage %u", status, dev->DiagStage);
        Dwc2DiagFail(dev, (DWC2_STAGE)(dev->DiagStage + 1), status);
        Dwc2GuardEnd(dev);  /* we got back, so register access itself is safe */
        Dwc2DiagFlush(dev);
        return STATUS_SUCCESS;
    }

    dev->HwReady = TRUE;
    Dwc2DiagStage(dev, Dwc2StageInterruptsOn);
    if (Dwc2Read(dev, DWC2_HPRT) & HPRT_PRTCONNSTS) {
        Dwc2DiagStage(dev, Dwc2StagePortConnected);
    }
    Dwc2GuardEnd(dev);
    Dwc2DiagFlush(dev);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS
Dwc2EvtD0Exit(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE TargetState)
{
    PDWC2_DEVICE dev = Dwc2GetDevice(Device);

    UNREFERENCED_PARAMETER(TargetState);

    if (dev->HwReady) {
        WdfInterruptAcquireLock(dev->Interrupt);
        dev->HwReady = FALSE;
        Dwc2Write(dev, DWC2_GAHBCFG, 0);
        Dwc2Write(dev, DWC2_GINTMSK, 0);
        WdfInterruptReleaseLock(dev->Interrupt);
    }
    Dwc2DiagFlush(dev);
    return STATUS_SUCCESS;
}

/* HPRT read for callers outside the ISR; returns 0 if the core is not usable. */
ULONG
Dwc2ReadHprtLocked(_In_ PDWC2_DEVICE Dev)
{
    return Dev->HwReady ? Dwc2Read(Dev, DWC2_HPRT) : 0;
}

/*
 * Read-modify-write HPRT without accidentally clearing W1C bits (writing 1
 * to PRTENA disables the port). Serialized against the ISR, which also
 * writes HPRT. Callable at IRQL <= DISPATCH_LEVEL and from D0Entry.
 */
VOID
Dwc2ModifyHprt(_In_ PDWC2_DEVICE Dev, _In_ ULONG SetBits, _In_ ULONG ClearBits, _In_ ULONG W1cBits)
{
    ULONG v;
    BOOLEAN locked = FALSE;

    if (Dev->Regs == NULL) {
        return;
    }
    if (KeGetCurrentIrql() <= DISPATCH_LEVEL && Dev->Interrupt != NULL) {
        WdfInterruptAcquireLock(Dev->Interrupt);
        locked = TRUE;
    }
    v = Dwc2Read(Dev, DWC2_HPRT);
    v &= ~HPRT_W1C_ALL;
    v &= ~ClearBits;
    v |= SetBits | (W1cBits & HPRT_W1C_ALL);
    Dwc2Write(Dev, DWC2_HPRT, v);
    if (locked) {
        WdfInterruptReleaseLock(Dev->Interrupt);
    }
}

_Use_decl_annotations_
BOOLEAN
Dwc2EvtInterruptIsr(
    WDFINTERRUPT Interrupt,
    ULONG MessageID)
{
    PDWC2_DEVICE dev = Dwc2GetDevice(WdfInterruptGetDevice(Interrupt));
    ULONG gintsts, hprt, change;

    UNREFERENCED_PARAMETER(MessageID);

    if (!dev->HwReady) {
        return FALSE;
    }
    gintsts = Dwc2Read(dev, DWC2_GINTSTS) & Dwc2Read(dev, DWC2_GINTMSK);
    if (gintsts == 0) {
        return FALSE;
    }
    InterlockedIncrement(&dev->IsrCount);

    if (gintsts & GINT_PRTINT) {
        /* PRTINT is cleared by acknowledging the HPRT change bits. */
        hprt = Dwc2Read(dev, DWC2_HPRT);
        change = hprt & HPRT_CHANGE_BITS;
        Dwc2Write(dev, DWC2_HPRT, (hprt & ~HPRT_W1C_ALL) | change);
        InterlockedOr(&dev->PendingHprtChange, (LONG)change);
    }
    if (gintsts & GINTSTS_W1C_MASK) {
        Dwc2Write(dev, DWC2_GINTSTS, gintsts & GINTSTS_W1C_MASK);
    }
    InterlockedOr(&dev->PendingGintsts, (LONG)gintsts);

    /* M2+: host channel halts (GINT_HCHINT) and SOF scheduling are handled here. */
    WdfInterruptQueueDpcForIsr(Interrupt);
    return TRUE;
}

_Use_decl_annotations_
VOID
Dwc2EvtInterruptDpc(
    WDFINTERRUPT Interrupt,
    WDFOBJECT AssociatedObject)
{
    PDWC2_DEVICE dev = Dwc2GetDevice(WdfInterruptGetDevice(Interrupt));
    ULONG gintsts, hprtChange;
    USHORT portChange = 0;

    UNREFERENCED_PARAMETER(AssociatedObject);

    InterlockedIncrement(&dev->DpcCount);
    gintsts = (ULONG)InterlockedExchange(&dev->PendingGintsts, 0);
    hprtChange = (ULONG)InterlockedExchange(&dev->PendingHprtChange, 0);

    /* USB 2.0 wPortChange bits: C_CONNECTION 0, C_ENABLE 1, C_OVER_CURRENT 3. */
    if ((hprtChange & HPRT_PRTCONNDET) || (gintsts & GINT_DISCONNINT)) {
        portChange |= 0x0001;
    }
    if (hprtChange & HPRT_PRTENCHNG) {
        portChange |= 0x0002;
    }
    if (hprtChange & HPRT_PRTOVRCURRCHNG) {
        portChange |= 0x0008;
    }
    if (portChange != 0) {
        InterlockedIncrement(&dev->PortChangeEvents);
        Dwc2RootHubPortEvent(dev, portChange);
        WdfWorkItemEnqueue(dev->DiagWorkItem);  /* registry mirror at PASSIVE_LEVEL */
    }
}
