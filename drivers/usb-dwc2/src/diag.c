/* SPDX-License-Identifier: MIT */
/*
 * dwc2hcd: boot gate, safety switches, registry diagnostics mirror and the
 * in-memory trace ring dump.
 *
 * Everything is under the service's Parameters key, readable over SSH
 * without any USB input device (tools\status.ps1 prints it):
 *
 *   HKLM\SYSTEM\CurrentControlSet\Services\dwc2hcd\Parameters
 *
 * Inputs (REG_DWORD):
 *   Session\Enable         (in a VOLATILE subkey "Session", created by
 *                          tools\arm.ps1) 1 = the device may start in this
 *                          boot session. Volatile keys vanish at reboot, so
 *                          after any crash/reboot the driver refuses the
 *                          device in EvtDeviceAdd (problem code 31).
 *   EnableAtBoot           1 = start at every boot without arming (only for
 *                          a build that has proven stable). Default absent.
 *   DisableHardwareAccess  0 = normal operation
 *                          1 = start inert: no register access, interrupt
 *                              not connected; INF default
 *                          2 = arm once: this start may touch the hardware,
 *                              the driver first writes 1 back (flushed).
 *   HwAttempt              set to 1 (flushed) before the first register
 *                          access, cleared after D0Entry. A leftover 1 means
 *                          the previous attempt died: hardware is skipped
 *                          until an operator deletes the value.
 *   ForceFullSpeed         1 (default) = root port limited to full speed
 *                          (HCFG.FSLSSUPP): a HS hub runs as a FS hub, no
 *                          split transactions. 0 = high speed + splits.
 *   PowerOnViaMailbox      1 = before the first register access, switch the
 *                          firmware "USB" power domain on through
 *                          Pi5Mailbox.sys (needs its power extension; see
 *                          src/power.c). Default 0.
 *   ProgramHfir            1 (default) = program HFIR after port enable.
 *   DumpTrace              1 = write the trace ring to DumpPath (default
 *                          C:\pi5setup\usb\dwc2trace.txt) within ~2 s; the
 *                          driver resets it to 0.
 *
 * Outputs: DiagStage/DiagFailStage/DiagStatus (see dwc2hcd.h DWC2_STAGE),
 * core identity (DiagSnpsId, DiagHwCfg1..4, DiagGusbCfg, FIFO sizes), live
 * registers, counters (DiagCnt*), per channel DiagCh<n> (last HCINT,
 * HCCHAR, HCSPLT, uses), DiagPortHist0..15 (HPRT history, newest =
 * DiagPortHistIndex), last error/transfer, UCX port path and TT info.
 *
 * Copyright (c) 2026 rpi-windows-arm64-drivers contributors.
 */

#include "dwc2hcd.h"
#include <ntstrsafe.h>

static NTSTATUS
Dwc2OpenParameters(_Out_ WDFKEY *Key)
{
    return WdfDriverOpenParametersRegistryKey(WdfGetDriver(), KEY_READ | KEY_WRITE,
                                              WDF_NO_OBJECT_ATTRIBUTES, Key);
}

static VOID
Dwc2PutUlong(_In_ WDFKEY Key, _In_ PCWSTR Name, _In_ ULONG Value)
{
    UNICODE_STRING name;

    RtlInitUnicodeString(&name, Name);
    (VOID)WdfRegistryAssignULong(Key, &name, Value);
}

static BOOLEAN
Dwc2GetUlong(_In_ WDFKEY Key, _In_ PCWSTR Name, _Out_ PULONG Value)
{
    UNICODE_STRING name;

    RtlInitUnicodeString(&name, Name);
    *Value = 0;
    return NT_SUCCESS(WdfRegistryQueryULong(Key, &name, Value));
}

VOID
Dwc2DiagStage(_In_ PDWC2_DEVICE Dev, _In_ DWC2_STAGE Stage)
{
    if ((ULONG)Stage > Dev->DiagStage && Stage < Dwc2StageGuardTripped) {
        Dev->DiagStage = (ULONG)Stage;
    }
}

VOID
Dwc2DiagFail(_In_ PDWC2_DEVICE Dev, _In_ DWC2_STAGE Stage, _In_ NTSTATUS Status)
{
    Dev->DiagFailStage = (ULONG)Stage;
    Dev->DiagStatus = Status;
}

/*
 * TRUE if Key is volatile: a non-volatile child cannot be created under a
 * volatile key (STATUS_CHILD_MUST_BE_VOLATILE). If the probe succeeds the
 * key is not volatile; the probe is deleted again.
 */
static BOOLEAN
Dwc2KeyIsVolatile(_In_ WDFKEY Key)
{
    OBJECT_ATTRIBUTES oa;
    UNICODE_STRING name;
    HANDLE probe;
    NTSTATUS status;

    RtlInitUnicodeString(&name, L"VolatileProbe");
    InitializeObjectAttributes(&oa, &name, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE,
                               WdfRegistryWdmGetHandle(Key), NULL);
    status = ZwCreateKey(&probe, KEY_ALL_ACCESS, &oa, 0, NULL, REG_OPTION_NON_VOLATILE, NULL);
    if (status == STATUS_CHILD_MUST_BE_VOLATILE) {
        return TRUE;
    }
    if (NT_SUCCESS(status)) {
        (VOID)ZwDeleteKey(probe);
        ZwClose(probe);
    }
    return FALSE;
}

/*
 * EvtDeviceAdd, PASSIVE_LEVEL. See the header comment. Returns 0 (closed),
 * 1 (armed for this session) or 2 (EnableAtBoot).
 *
 * Boot start (0.8, OFF unless EnableAtBoot = 1): a crash-loop guard. Every
 * start through EnableAtBoot increments BootAttempts
 * (flushed) before anything else runs; the driver resets it to 0 after
 * BootStableSeconds (default 120) of running with the controller up. When
 * BootAttempts has reached BootGuardMax (default 2), i.e. that many boot
 * starts in a row died early, the gate stays closed until an operator sets
 * BootAttempts = 0. The volatile Session arm is not counted.
 */
ULONG
Dwc2BootGateOpen(VOID)
{
    WDFKEY key, session;
    UNICODE_STRING name;
    ULONG enable = 0, atBoot = 0, attempts = 0, max = 2;
    ULONG open = 0;

    if (!NT_SUCCESS(Dwc2OpenParameters(&key))) {
        return 0;
    }
    RtlInitUnicodeString(&name, L"Session");
    if (NT_SUCCESS(WdfRegistryOpenKey(key, &name, KEY_READ | KEY_WRITE, WDF_NO_OBJECT_ATTRIBUTES,
                                      &session))) {
        if (Dwc2GetUlong(session, L"Enable", &enable) && enable == 1 && Dwc2KeyIsVolatile(session)) {
            open = 1;
        }
        WdfRegistryClose(session);
    }
    if (open == 0 && Dwc2GetUlong(key, L"EnableAtBoot", &atBoot) && atBoot == 1) {
        (VOID)Dwc2GetUlong(key, L"BootAttempts", &attempts);
        if (!Dwc2GetUlong(key, L"BootGuardMax", &max) || max == 0) {
            max = 2;
        }
        if (attempts >= max) {
            Dwc2PutUlong(key, L"DiagBootGuardTripped", 1);
        } else {
            Dwc2PutUlong(key, L"BootAttempts", attempts + 1);
            Dwc2PutUlong(key, L"DiagBootGuardTripped", 0);
            (VOID)ZwFlushKey(WdfRegistryWdmGetHandle(key));
            open = 2;
        }
    }
    WdfRegistryClose(key);
    return open;
}

/* Diag work item: clear BootAttempts once a boot start has been stable long enough. */
static VOID
Dwc2BootGuardCheck(_In_ PDWC2_DEVICE Dev)
{
    WDFKEY key;
    ULONG stableS;

    if (Dev->BootStart != 2 || Dev->BootGuardCleared || !Dev->HwReady) {
        return;
    }
    stableS = Dwc2ReadParam(L"BootStableSeconds", 120);
    if ((Dev->Tick10ms - Dev->HwStartTick) / (1000 / DWC2_TIMER_MS) < stableS) {
        return;
    }
    if (NT_SUCCESS(Dwc2OpenParameters(&key))) {
        Dwc2PutUlong(key, L"BootAttempts", 0);
        (VOID)ZwFlushKey(WdfRegistryWdmGetHandle(key));
        WdfRegistryClose(key);
        Dev->BootGuardCleared = TRUE;
    }
}

VOID
Dwc2DiagDriverEntry(VOID)
{
    WDFKEY key;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL || !NT_SUCCESS(Dwc2OpenParameters(&key))) {
        return;
    }
    Dwc2PutUlong(key, L"DiagDriverVersion", DWC2_DRIVER_VERSION);
    Dwc2PutUlong(key, L"DiagStage", Dwc2StageDriverEntry);
    Dwc2PutUlong(key, L"DiagFailStage", 0);
    Dwc2PutUlong(key, L"DiagStatus", 0);
    WdfRegistryClose(key);
}

typedef struct _DWC2_DIAG_COUNTER {
    PCWSTR          Name;
    SIZE_T          Offset;
} DWC2_DIAG_COUNTER;

#define DWC2_WIDE2(x) L ## x
#define DWC2_WIDE(x) DWC2_WIDE2(x)
#define DWC2_CNT(n) { DWC2_WIDE("DiagCnt" #n), FIELD_OFFSET(DWC2_COUNTERS, n) }
static const DWC2_DIAG_COUNTER Dwc2Counters[] = {
    DWC2_CNT(Isr), DWC2_CNT(Dpc), DWC2_CNT(Sof), DWC2_CNT(PortChange), DWC2_CNT(RootHubRequests),
    DWC2_CNT(UsbDeviceAdd), DWC2_CNT(Nak), DWC2_CNT(Ack), DWC2_CNT(Nyet), DWC2_CNT(Stall),
    DWC2_CNT(XactErr), DWC2_CNT(BblErr), DWC2_CNT(FrmOvrun), DWC2_CNT(DataTglErr), DWC2_CNT(ChHltd),
    DWC2_CNT(AhbErr), DWC2_CNT(Ssplit), DWC2_CNT(Csplit), DWC2_CNT(CsplitNyet), DWC2_CNT(SplitMissed),
    DWC2_CNT(RxOverflow), DWC2_CNT(XferStarted), DWC2_CNT(XferOk), DWC2_CNT(XferError),
    DWC2_CNT(XferStall), DWC2_CNT(XferCancelled), DWC2_CNT(XferTimeout), DWC2_CNT(ControlXfers),
    DWC2_CNT(BulkXfers), DWC2_CNT(InterruptXfers), DWC2_CNT(IsochRejected), DWC2_CNT(ChannelBusy),
    DWC2_CNT(FifoBusy), DWC2_CNT(AddressOk), DWC2_CNT(AddressFail), DWC2_CNT(IntTx),
    DWC2_CNT(IntTxNoChange), DWC2_CNT(TraceDumps),
    /* isochronous (iso.c) */
    DWC2_CNT(IsoUrbs), DWC2_CNT(IsoUrbOk), DWC2_CNT(IsoUrbFailed), DWC2_CNT(IsoUrbCancelled),
    DWC2_CNT(IsoNoSlot), DWC2_CNT(IsoBadStart), DWC2_CNT(IsoPktOk), DWC2_CNT(IsoPktErr),
    DWC2_CNT(IsoPktLate), DWC2_CNT(IsoPktMissed), DWC2_CNT(IsoPktOverrun), DWC2_CNT(IsoNoChannel),
    DWC2_CNT(IsoFifoFull), DWC2_CNT(IsoUnderrun), DWC2_CNT(IsoResync), DWC2_CNT(IsoFrameSkip),
    DWC2_CNT(IsoBytesOut), DWC2_CNT(IsoBytesIn), DWC2_CNT(IsoBwReject), DWC2_CNT(IsoArmLate)
};

VOID
Dwc2DiagFlush(_In_ PDWC2_DEVICE Dev)
{
    WDFKEY key;
    BOOLEAN live;
    ULONG i;
    WCHAR name[32];

    if (KeGetCurrentIrql() != PASSIVE_LEVEL || !NT_SUCCESS(Dwc2OpenParameters(&key))) {
        return;
    }
    live = Dev->HwReady && Dev->Regs != NULL;

    Dwc2PutUlong(key, L"DiagDriverVersion", DWC2_DRIVER_VERSION);
    Dwc2PutUlong(key, L"DiagStage", Dev->DiagStage);
    Dwc2PutUlong(key, L"DiagFailStage", Dev->DiagFailStage);
    Dwc2PutUlong(key, L"DiagStatus", (ULONG)Dev->DiagStatus);
    Dwc2PutUlong(key, L"DiagSnpsId", Dev->SnpsId);
    Dwc2PutUlong(key, L"DiagHwCfg1", Dev->HwCfg[0]);
    Dwc2PutUlong(key, L"DiagHwCfg2", Dev->HwCfg[1]);
    Dwc2PutUlong(key, L"DiagHwCfg3", Dev->HwCfg[2]);
    Dwc2PutUlong(key, L"DiagHwCfg4", Dev->HwCfg[3]);
    Dwc2PutUlong(key, L"DiagGusbCfg", Dev->GusbCfg);
    Dwc2PutUlong(key, L"DiagNumChannels", Dev->NumChannels);
    Dwc2PutUlong(key, L"DiagFifoDepthWords", Dev->FifoDepthWords);
    Dwc2PutUlong(key, L"DiagFifoRxNpPBytes", (Dev->FifoRx & 0xFFFF) | (Dev->FifoNpTx << 16));
    Dwc2PutUlong(key, L"DiagGintsts", live ? Dwc2Read(Dev, DWC2_GINTSTS) : 0);
    Dwc2PutUlong(key, L"DiagGintmsk", live ? Dwc2Read(Dev, DWC2_GINTMSK) : 0);
    Dwc2PutUlong(key, L"DiagHprt", live ? Dwc2Read(Dev, DWC2_HPRT) : 0);
    Dwc2PutUlong(key, L"DiagHcfg", live ? Dwc2Read(Dev, DWC2_HCFG) : 0);
    Dwc2PutUlong(key, L"DiagHfir", live ? Dwc2Read(Dev, DWC2_HFIR) : 0);
    Dwc2PutUlong(key, L"DiagHfnum", live ? Dwc2Read(Dev, DWC2_HFNUM) : 0);
    Dwc2PutUlong(key, L"DiagGrxfsiz", live ? Dwc2Read(Dev, DWC2_GRXFSIZ) : 0);
    Dwc2PutUlong(key, L"DiagGnptxfsiz", live ? Dwc2Read(Dev, DWC2_GNPTXFSIZ) : 0);
    Dwc2PutUlong(key, L"DiagGnptxsts", live ? Dwc2Read(Dev, DWC2_GNPTXSTS) : 0);
    Dwc2PutUlong(key, L"DiagHptxfsiz", live ? Dwc2Read(Dev, DWC2_HPTXFSIZ) : 0);
    Dwc2PutUlong(key, L"DiagHaint", live ? Dwc2Read(Dev, DWC2_HAINT) : 0);
    Dwc2PutUlong(key, L"DiagMmioHigh", (ULONG)((ULONGLONG)Dev->RegsPhysical.QuadPart >> 32));
    Dwc2PutUlong(key, L"DiagMmioLow", (ULONG)Dev->RegsPhysical.QuadPart);
    Dwc2PutUlong(key, L"DiagMmioLength", (ULONG)Dev->RegsLength);
    Dwc2PutUlong(key, L"DiagIrqRaw", Dev->IrqRawVector);
    Dwc2PutUlong(key, L"DiagIrqTranslated", Dev->IrqTranslatedVector);
    Dwc2PutUlong(key, L"DiagLastDeviceAddSpeed", Dev->LastDeviceAddSpeed);
    Dwc2PutUlong(key, L"DiagLastPortPath", Dev->LastPortPath);
    Dwc2PutUlong(key, L"DiagLastTtInfo", Dev->LastTtInfo);
    Dwc2PutUlong(key, L"DiagLastErrorHcInt", Dev->LastErrorHcInt);
    Dwc2PutUlong(key, L"DiagLastErrorHcChar", Dev->LastErrorHcChar);
    Dwc2PutUlong(key, L"DiagLastErrorHcSplt", Dev->LastErrorHcSplt);
    Dwc2PutUlong(key, L"DiagLastXferInfo", Dev->LastXferInfo);
    Dwc2PutUlong(key, L"DiagLastXferUsbd", Dev->LastXferUsbd);
    Dwc2PutUlong(key, L"DiagIsoBwNs", Dev->IsoBwNs);           /* reserved FS isochronous bus time per frame */
    Dwc2PutUlong(key, L"DiagIsoLastFrame", Dev->IsoLastFrame);
    Dwc2PutUlong(key, L"DiagLastHcInt", Dev->LastHcIntAny);
    Dwc2PutUlong(key, L"DiagIrqMask", Dev->IrqMask);
    Dwc2PutUlong(key, L"DiagForceFullSpeed", Dev->ForceFullSpeed);
    Dwc2PutUlong(key, L"DiagHfirBefore", Dev->HfirBefore);
    Dwc2PutUlong(key, L"DiagHfirAfter", Dev->HfirAfter);
    Dwc2PutUlong(key, L"DiagMboxPower", Dev->MboxPowerStatus);
    Dwc2PutUlong(key, L"DiagMboxState", Dev->MboxState);
    Dwc2PutUlong(key, L"DiagMboxPolls", Dev->MboxPolls);
    Dwc2PutUlong(key, L"DiagMboxIgnored", Dev->MboxIgnored);
    Dwc2PutUlong(key, L"DiagFrameExt", Dev->FrameExt);
    Dwc2PutUlong(key, L"DiagTraceIndex", (ULONG)Dev->TraceIndex);
    Dwc2PutUlong(key, L"DiagPortHistIndex", (ULONG)Dev->PortHistoryIndex & (DWC2_PORT_HISTORY - 1));

    for (i = 0; i < ARRAYSIZE(Dwc2Counters); i++) {
        Dwc2PutUlong(key, Dwc2Counters[i].Name,
                     (ULONG)*(volatile LONG *)((PUCHAR)&Dev->Cnt + Dwc2Counters[i].Offset));
    }
    for (i = 0; i < DWC2_PORT_HISTORY; i++) {
        if (NT_SUCCESS(RtlStringCchPrintfW(name, ARRAYSIZE(name), L"DiagPortHist%u", i))) {
            Dwc2PutUlong(key, name, Dev->PortHistory[i]);
        }
    }
    for (i = 0; i < Dev->NumChannels && i < DWC2_MAX_CHANNELS; i++) {
        if (NT_SUCCESS(RtlStringCchPrintfW(name, ARRAYSIZE(name), L"DiagCh%uHcInt", i))) {
            Dwc2PutUlong(key, name, Dev->Chan[i].LastHcInt);
        }
        if (NT_SUCCESS(RtlStringCchPrintfW(name, ARRAYSIZE(name), L"DiagCh%uHcChar", i))) {
            Dwc2PutUlong(key, name, Dev->Chan[i].LastHcChar);
        }
        if (NT_SUCCESS(RtlStringCchPrintfW(name, ARRAYSIZE(name), L"DiagCh%uHcSplt", i))) {
            Dwc2PutUlong(key, name, Dev->Chan[i].LastHcSplt);
        }
        if (NT_SUCCESS(RtlStringCchPrintfW(name, ARRAYSIZE(name), L"DiagCh%uState", i))) {
            Dwc2PutUlong(key, name, (Dev->Chan[i].Uses & 0xFFFFFF) |
                         ((ULONG)Dev->Chan[i].Allocated << 24) | ((ULONG)Dev->Chan[i].WaitHalted << 25));
        }
    }
    WdfRegistryClose(key);
}

/*
 * Write the trace ring as text: one line per entry, oldest first:
 *   <tick125us> <code> <a0> <a1 hex> <a2 hex>
 * Codes: see the Tr* enum in dwc2hcd.h.
 */
static NTSTATUS
Dwc2DumpTrace(_In_ PDWC2_DEVICE Dev, _In_ PCUNICODE_STRING Path)
{
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    HANDLE file;
    CHAR line[96];
    PCHAR buffer;
    SIZE_T used = 0, cap = 64 * 1024;
    LONG start, i;
    NTSTATUS status;

    if (Dev->Trace == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }
    buffer = (PCHAR)ExAllocatePool2(POOL_FLAG_PAGED, cap, DWC2_POOL_TAG);
    if (buffer == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    InitializeObjectAttributes(&oa, (PUNICODE_STRING)Path, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    status = ZwCreateFile(&file, GENERIC_WRITE | SYNCHRONIZE, &oa, &iosb, NULL, FILE_ATTRIBUTE_NORMAL, 0,
                          FILE_OVERWRITE_IF, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0);
    if (!NT_SUCCESS(status)) {
        ExFreePoolWithTag(buffer, DWC2_POOL_TAG);
        return status;
    }
    start = Dev->TraceIndex + 1;
    for (i = 0; i < DWC2_TRACE_ENTRIES; i++) {
        DWC2_TRACE_ENTRY e = Dev->Trace[(start + i) & (DWC2_TRACE_ENTRIES - 1)];
        size_t n;

        if (e.Code == 0) {
            continue;
        }
        if (!NT_SUCCESS(RtlStringCbPrintfA(line, sizeof(line), "%10u %2u %5u %08X %08X\r\n",
                                           e.Tick, (ULONG)e.Code, (ULONG)e.Arg0, e.Arg1, e.Arg2)) ||
            !NT_SUCCESS(RtlStringCbLengthA(line, sizeof(line), &n))) {
            continue;
        }
        if (used + n > cap) {
            status = ZwWriteFile(file, NULL, NULL, NULL, &iosb, buffer, (ULONG)used, NULL, NULL);
            used = 0;
            if (!NT_SUCCESS(status)) {
                break;
            }
        }
        RtlCopyMemory(buffer + used, line, n);
        used += n;
    }
    if (NT_SUCCESS(status) && used != 0) {
        status = ZwWriteFile(file, NULL, NULL, NULL, &iosb, buffer, (ULONG)used, NULL, NULL);
    }
    ZwClose(file);
    ExFreePoolWithTag(buffer, DWC2_POOL_TAG);
    return status;
}

static VOID
Dwc2DiagCheckDumpRequest(_In_ PDWC2_DEVICE Dev)
{
    WDFKEY key;
    ULONG want = 0;
    DECLARE_CONST_UNICODE_STRING(defaultPath, L"\\??\\C:\\pi5setup\\usb\\dwc2trace.txt");
    NTSTATUS status;

    if (!NT_SUCCESS(Dwc2OpenParameters(&key))) {
        return;
    }
    if (Dwc2GetUlong(key, L"DumpTrace", &want) && want != 0) {
        Dwc2PutUlong(key, L"DumpTrace", 0);
        status = Dwc2DumpTrace(Dev, &defaultPath);
        Dev->TraceFreeze = 0;   /* re-arm the freeze-on-iso-error capture */
        InterlockedIncrement(&Dev->Cnt.TraceDumps);
        Dwc2PutUlong(key, L"DiagTraceDumpStatus", (ULONG)status);
    }
    WdfRegistryClose(key);
}

_Use_decl_annotations_
VOID
Dwc2EvtDiagWorkItem(WDFWORKITEM WorkItem)
{
    PDWC2_DEVICE dev = Dwc2GetDevice(WdfWorkItemGetParentObject(WorkItem));

    Dwc2DiagFlush(dev);
    Dwc2DiagCheckDumpRequest(dev);
    Dwc2BootGuardCheck(dev);
}

static VOID
Dwc2FlushKey(_In_ WDFKEY Key)
{
    /* Make the guard value survive a crash: push it to the hive on disk now. */
    (VOID)ZwFlushKey(WdfRegistryWdmGetHandle(Key));
}

/*
 * Called from DeviceAdd (PASSIVE_LEVEL): TRUE when this start must not touch
 * the hardware at all (mode 1, unreadable key, or a leftover HwAttempt).
 */
/* PASSIVE_LEVEL: a REG_DWORD under Parameters, or Default if absent. */
ULONG
Dwc2ReadParam(_In_ PCWSTR Name, _In_ ULONG Default)
{
    WDFKEY key;
    ULONG v;

    if (!NT_SUCCESS(Dwc2OpenParameters(&key))) {
        return Default;
    }
    if (!Dwc2GetUlong(key, Name, &v)) {
        v = Default;
    }
    WdfRegistryClose(key);
    return v;
}

BOOLEAN
Dwc2SafetyInert(VOID)
{
    WDFKEY key;
    ULONG mode = 1, attempt = 0;

    if (!NT_SUCCESS(Dwc2OpenParameters(&key))) {
        return TRUE;
    }
    if (!Dwc2GetUlong(key, L"DisableHardwareAccess", &mode)) {
        mode = 1;   /* missing value: fail safe */
    }
    (VOID)Dwc2GetUlong(key, L"HwAttempt", &attempt);
    WdfRegistryClose(key);
    return mode == 1 || attempt != 0;
}

NTSTATUS
Dwc2GuardBegin(_In_ PDWC2_DEVICE Dev, _Out_ PBOOLEAN Tripped)
{
    WDFKEY key;
    ULONG attempt = 0;
    NTSTATUS status;

    *Tripped = FALSE;
    status = Dwc2OpenParameters(&key);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    if (!Dwc2GetUlong(key, L"DisableHardwareAccess", &Dev->DisableHardwareAccess)) {
        Dev->DisableHardwareAccess = 1;
    }
    if (Dev->DisableHardwareAccess == 1) {
        *Tripped = TRUE;
    } else if (Dwc2GetUlong(key, L"HwAttempt", &attempt) && attempt != 0) {
        Dwc2Trace("HwAttempt=%u left over from a previous start: skipping MMIO", attempt);
        *Tripped = TRUE;
    } else {
        if (Dev->DisableHardwareAccess == 2) {
            /* arm-once: disarm before the first register access */
            Dwc2PutUlong(key, L"DisableHardwareAccess", 1);
        }
        Dwc2PutUlong(key, L"HwAttempt", 1);
        Dwc2FlushKey(key);
    }
    WdfRegistryClose(key);
    return STATUS_SUCCESS;
}

VOID
Dwc2GuardEnd(_In_ PDWC2_DEVICE Dev)
{
    WDFKEY key;

    UNREFERENCED_PARAMETER(Dev);
    if (NT_SUCCESS(Dwc2OpenParameters(&key))) {
        Dwc2PutUlong(key, L"HwAttempt", 0);
        Dwc2FlushKey(key);
        WdfRegistryClose(key);
    }
}
