/* SPDX-License-Identifier: MIT */
/*
 * dwc2hcd: diagnostics mirror and boot-loop guard.
 *
 * Everything is written under the service's Parameters key, which can be
 * read over SSH without any USB input device:
 *
 *   reg query HKLM\SYSTEM\CurrentControlSet\Services\dwc2hcd\Parameters
 *
 *   DiagDriverVersion   DWC2_DRIVER_VERSION
 *   DiagStage           highest DWC2_STAGE reached (see dwc2hcd.h)
 *   DiagFailStage       stage that failed, 0x80 guard tripped, 0x81 disabled
 *   DiagStatus          NTSTATUS of that failure
 *   DiagSnpsId          GSNPSID (0x4F54xxxx on a DWC2 core)
 *   DiagHwCfg1..4       GHWCFG1..4
 *   DiagGusbCfg         GUSBCFG after forcing host mode
 *   DiagGintsts, DiagHprt, DiagHcfg, DiagGrxfsiz, DiagGnptxfsiz, DiagHptxfsiz
 *                       live values at flush time (0 if the core is not up)
 *   DiagNumChannels, DiagFifoDepthWords
 *   DiagMmioHigh/Low/Length, DiagIrqRaw, DiagIrqTranslated
 *   DiagIsrCount, DiagDpcCount, DiagPortChangeEvents, DiagRootHubRequests,
 *   DiagUsbDeviceAddCalls, DiagLastDeviceAddSpeed
 *
 * Inputs (REG_DWORD, same key):
 *   DisableHardwareAccess  1 = never touch MMIO (device starts inert)
 *   HwAttempt              set to 1 (and flushed) before the first MMIO
 *                          access, cleared after D0Entry returns. If it is
 *                          still 1 at the next start, the previous attempt
 *                          crashed the machine: hardware access is skipped
 *                          until an operator deletes the value.
 *
 * Copyright (c) 2026 rpi-windows-arm64-drivers contributors.
 */

#include "dwc2hcd.h"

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

VOID
Dwc2DiagDriverEntry(_In_ WDFDRIVER Driver)
{
    WDFKEY key;

    UNREFERENCED_PARAMETER(Driver);
    if (KeGetCurrentIrql() != PASSIVE_LEVEL || !NT_SUCCESS(Dwc2OpenParameters(&key))) {
        return;
    }
    Dwc2PutUlong(key, L"DiagDriverVersion", DWC2_DRIVER_VERSION);
    Dwc2PutUlong(key, L"DiagStage", Dwc2StageDriverEntry);
    Dwc2PutUlong(key, L"DiagFailStage", 0);
    Dwc2PutUlong(key, L"DiagStatus", 0);
    WdfRegistryClose(key);
}

VOID
Dwc2DiagFlush(_In_ PDWC2_DEVICE Dev)
{
    WDFKEY key;
    BOOLEAN live;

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
    Dwc2PutUlong(key, L"DiagGintsts", live ? Dwc2Read(Dev, DWC2_GINTSTS) : 0);
    Dwc2PutUlong(key, L"DiagHprt", live ? Dwc2Read(Dev, DWC2_HPRT) : 0);
    Dwc2PutUlong(key, L"DiagHcfg", live ? Dwc2Read(Dev, DWC2_HCFG) : 0);
    Dwc2PutUlong(key, L"DiagGrxfsiz", live ? Dwc2Read(Dev, DWC2_GRXFSIZ) : 0);
    Dwc2PutUlong(key, L"DiagGnptxfsiz", live ? Dwc2Read(Dev, DWC2_GNPTXFSIZ) : 0);
    Dwc2PutUlong(key, L"DiagHptxfsiz", live ? Dwc2Read(Dev, DWC2_HPTXFSIZ) : 0);
    Dwc2PutUlong(key, L"DiagMmioHigh", (ULONG)((ULONGLONG)Dev->RegsPhysical.QuadPart >> 32));
    Dwc2PutUlong(key, L"DiagMmioLow", (ULONG)Dev->RegsPhysical.QuadPart);
    Dwc2PutUlong(key, L"DiagMmioLength", (ULONG)Dev->RegsLength);
    Dwc2PutUlong(key, L"DiagIrqRaw", Dev->IrqRawVector);
    Dwc2PutUlong(key, L"DiagIrqTranslated", Dev->IrqTranslatedVector);
    Dwc2PutUlong(key, L"DiagIsrCount", (ULONG)Dev->IsrCount);
    Dwc2PutUlong(key, L"DiagDpcCount", (ULONG)Dev->DpcCount);
    Dwc2PutUlong(key, L"DiagPortChangeEvents", (ULONG)Dev->PortChangeEvents);
    Dwc2PutUlong(key, L"DiagRootHubRequests", (ULONG)Dev->RootHubRequests);
    Dwc2PutUlong(key, L"DiagUsbDeviceAddCalls", (ULONG)Dev->UsbDeviceAddCalls);
    Dwc2PutUlong(key, L"DiagLastDeviceAddSpeed", Dev->LastDeviceAddSpeed);
    WdfRegistryClose(key);
}

_Use_decl_annotations_
VOID
Dwc2EvtDiagWorkItem(WDFWORKITEM WorkItem)
{
    Dwc2DiagFlush(Dwc2GetDevice(WdfWorkItemGetParentObject(WorkItem)));
}

static VOID
Dwc2FlushKey(_In_ WDFKEY Key)
{
    /* Make the guard value survive a crash: push it to the hive on disk now. */
    (VOID)ZwFlushKey(WdfRegistryWdmGetHandle(Key));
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
    if (Dwc2GetUlong(key, L"DisableHardwareAccess", &Dev->DisableHardwareAccess) &&
        Dev->DisableHardwareAccess != 0) {
        *Tripped = TRUE;
    } else if (Dwc2GetUlong(key, L"HwAttempt", &attempt) && attempt != 0) {
        Dwc2Trace("HwAttempt=%u left over from a previous start: skipping MMIO", attempt);
        *Tripped = TRUE;
    } else {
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
