/*
 * PROJECT:     CYW43xx Native 802.11 Miniport (Windows port)
 * LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
 * PURPOSE:     Staged bring-up diagnostics in the adapter's registry key
 * COPYRIGHT:   Windows/WDK port 2026, CYW43455 Windows ARM64 port contributors
 *
 * REMOVABLE: build with /DCYW_ENABLE_DIAG=0 (build.ps1 -NoDiag) and this file
 * compiles to nothing; every CywDiag* call becomes a no-op macro.
 *
 * Values are written with NdisWriteConfiguration to the network adapter's
 * driver key, i.e.
 *   HKLM\SYSTEM\CurrentControlSet\Control\Class\{4d36e972-e325-11ce-bfc1-08002be10318}\<nnnn>
 *
 *   DiagStage        highest stage completed (see CYW_DIAG_* in cyw43455.h)
 *   DiagFailStage    stage that failed (0 = none)
 *   DiagStatus       NTSTATUS of that failure (0 = none)
 *   DiagChipId       chip id from 0x18000000 (0x4345 for CYW43455)
 *   DiagChipRev      chip revision
 *   DiagFwVersion    firmware "ver" string
 *   DiagClmVersion   firmware "clmver" string (first line)
 *   DiagMac          MAC address in use
 *   DiagSdioErr      NTSTATUS of the last failing SDIO command
 *   DiagSdioErrInfo  (fn<<28)|(cmd53<<27)|(write<<26)|(R5 flags<<17)|address
 *   DiagSdioErrCount number of failing SDIO commands since init
 *   DiagBus          (width<<24)|clock kHz;  DiagF2Block, DiagRamSize, ...
 *   DiagFirmware / DiagNvram / DiagClm   files actually opened
 *   DiagScanCount    BSS entries in the last scan
 *
 * The plain DbgPrintEx trace (DPFLTR_IHVNETWORK_ID) mirrors every stage.
 */

#include "cyw43455.h"

#if CYW_ENABLE_DIAG

static
VOID
CywDiagWriteUlong(
    _In_ NDIS_HANDLE Config,
    _In_ PCWSTR Name,
    _In_ ULONG Value)
{
    NDIS_STATUS Status;
    NDIS_STRING Keyword;
    NDIS_CONFIGURATION_PARAMETER Param;

    RtlInitUnicodeString(&Keyword, Name);
    RtlZeroMemory(&Param, sizeof(Param));
    Param.ParameterType = NdisParameterInteger;
    Param.ParameterData.IntegerData = Value;
    NdisWriteConfiguration(&Status, Config, &Keyword, &Param);
}

static
VOID
CywDiagWriteString(
    _In_ NDIS_HANDLE Config,
    _In_ PCWSTR Name,
    _In_z_ PCWSTR Value)
{
    NDIS_STATUS Status;
    NDIS_STRING Keyword;
    NDIS_CONFIGURATION_PARAMETER Param;

    RtlInitUnicodeString(&Keyword, Name);
    RtlZeroMemory(&Param, sizeof(Param));
    Param.ParameterType = NdisParameterString;
    RtlInitUnicodeString(&Param.ParameterData.StringData, Value);
    NdisWriteConfiguration(&Status, Config, &Keyword, &Param);
}

static
VOID
CywDiagWriteAnsi(
    _In_ NDIS_HANDLE Config,
    _In_ PCWSTR Name,
    _In_z_ PCSTR Value)
{
    WCHAR Wide[128];
    ULONG i;

    for (i = 0; i + 1 < RTL_NUMBER_OF(Wide) && Value[i] != ANSI_NULL; i++)
    {
        CHAR c = Value[i];
        Wide[i] = (c >= 0x20 && c < 0x7F) ? (WCHAR)c : L' ';
    }
    Wide[i] = UNICODE_NULL;
    CywDiagWriteString(Config, Name, Wide);
}

VOID
CywDiagFlush(
    _In_ PCYW_ADAPTER Adapter)
{
    NDIS_CONFIGURATION_OBJECT Object;
    NDIS_HANDLE Config = NULL;
    NDIS_STATUS Status;
    WCHAR Mac[18];
    static const WCHAR Hex[] = L"0123456789ABCDEF";
    ULONG i;

    if (Adapter == NULL || !Adapter->Config.DiagEnable ||
        Adapter->MiniportAdapterHandle == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
    {
        return;
    }

    RtlZeroMemory(&Object, sizeof(Object));
    Object.Header.Type = NDIS_OBJECT_TYPE_CONFIGURATION_OBJECT;
    Object.Header.Revision = NDIS_CONFIGURATION_OBJECT_REVISION_1;
    Object.Header.Size = NDIS_SIZEOF_CONFIGURATION_OBJECT_REVISION_1;
    Object.NdisHandle = Adapter->MiniportAdapterHandle;
    Status = NdisOpenConfigurationEx(&Object, &Config);
    if (Status != NDIS_STATUS_SUCCESS || Config == NULL)
        return;

    CywDiagWriteUlong(Config, L"DiagStage", Adapter->DiagStage);
    CywDiagWriteUlong(Config, L"DiagFailStage", Adapter->DiagFailStage);
    CywDiagWriteUlong(Config, L"DiagStatus", (ULONG)Adapter->DiagStatus);
    CywDiagWriteUlong(Config, L"DiagChipId", Adapter->ChipId);
    CywDiagWriteUlong(Config, L"DiagChipRev", Adapter->ChipRev);
    CywDiagWriteUlong(Config, L"DiagSdioErr", (ULONG)Adapter->LastSdioStatus);
    CywDiagWriteUlong(Config, L"DiagSdioErrInfo", Adapter->LastSdioInfo);
    CywDiagWriteUlong(Config, L"DiagSdioErrCount", Adapter->SdioErrorCount);
    CywDiagWriteUlong(Config, L"DiagBus", (Adapter->BusWidth << 24) |
                                          (Adapter->BusClockKHz & 0x00FFFFFF));
    CywDiagWriteUlong(Config, L"DiagF2Block", Adapter->F2BlockSize);
    CywDiagWriteUlong(Config, L"DiagF1Block", Adapter->F1BlockSize);
    CywDiagWriteUlong(Config, L"DiagLocalFunction", Adapter->LocalFunction);
    CywDiagWriteUlong(Config, L"DiagRamBase", Adapter->RamBase);
    CywDiagWriteUlong(Config, L"DiagRamSize", Adapter->RamSize);
    CywDiagWriteUlong(Config, L"DiagSdioCoreRev", Adapter->SdioCoreRev);
    CywDiagWriteUlong(Config, L"DiagPmuRev", Adapter->PmuRev);
    CywDiagWriteUlong(Config, L"DiagSrEnabled", Adapter->SrEnabled ? 1 : 0);
    CywDiagWriteUlong(Config, L"DiagScanCount", Adapter->ScanResultCount);
    CywDiagWriteUlong(Config, L"DiagF1Interrupts", Adapter->TransportInfo.InterruptsSeen);
    CywDiagWriteUlong(Config, L"DiagRxFail", Adapter->RxFailCount);
    CywDiagWriteAnsi(Config, L"DiagFwVersion", Adapter->FwVersion);
    CywDiagWriteAnsi(Config, L"DiagClmVersion", Adapter->ClmVersion);
    CywDiagWriteString(Config, L"DiagFirmware", Adapter->FirmwarePath);
    CywDiagWriteString(Config, L"DiagNvram", Adapter->NvramPath);
    CywDiagWriteString(Config, L"DiagClm", Adapter->ClmPath);
    if (Adapter->DiagStage >= CYW_DIAG_MAC_ADDRESS)
    {
        for (i = 0; i < 6; i++)
        {
            Mac[i * 3] = Hex[Adapter->CurrentAddress[i] >> 4];
            Mac[i * 3 + 1] = Hex[Adapter->CurrentAddress[i] & 0xF];
            Mac[i * 3 + 2] = (i == 5) ? UNICODE_NULL : L'-';
        }
        CywDiagWriteString(Config, L"DiagMac", Mac);
    }
    else
    {
        CywDiagWriteString(Config, L"DiagMac", L"");
    }

    NdisCloseConfiguration(Config);
}

/* 2026-11-30: also mirror the stage trail into the service key. The NDIS
 * driver-key writes above never showed up on the CM5 (NdisOpenConfigurationEx
 * during MiniportInitializeEx), while DiagDriverEntry under the service key
 * works, so this mirror is the reliable view: Services\cyw43455\Diag*. */
static WCHAR CywServicePath[512];
static volatile LONG CywServiceInitCalls;

static
VOID
CywDiagServiceWrite(
    _In_ PCWSTR Name,
    _In_ ULONG Value)
{
    if (CywServicePath[0] == UNICODE_NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    (VOID)RtlWriteRegistryValue(RTL_REGISTRY_ABSOLUTE, CywServicePath, Name,
                                REG_DWORD, &Value, sizeof(Value));
}

/* Trail of OIDs: every SET (any status), plus queries and METHOD requests
 * other than ENUM_BSS_LIST that did not succeed (sizing probes and
 * successful BSS enumerations are left out, as are scan requests). Value
 * DiagOidNN = REG_BINARY { oid, kind 0 q/1 s/2 m, status }, NN wraps at 64.
 * The sets show wlansvc's connect sequence; DiagTrailNext is the next slot.
 * PASSIVE_LEVEL only. */
static volatile LONG CywOidTrailIndex;

VOID
CywDiagOid(
    _In_ ULONG Oid,
    _In_ ULONG Kind,
    _In_ NDIS_STATUS Status)
{
    WCHAR Name[16];
    ULONG Value[3];
    LONG Index;

    if (Status == NDIS_STATUS_SUCCESS && Kind == 0)
        return;
    if (Kind == 2 && Oid == OID_DOT11_ENUM_BSS_LIST &&
        (Status == NDIS_STATUS_SUCCESS || Status == NDIS_STATUS_BUFFER_TOO_SHORT))
        return;
    if (Oid == OID_DOT11_SCAN_REQUEST && Status == NDIS_STATUS_PENDING)
        return;
    if (CywServicePath[0] == UNICODE_NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    Index = (InterlockedIncrement(&CywOidTrailIndex) - 1) % 64;
    Name[0] = L'D'; Name[1] = L'i'; Name[2] = L'a'; Name[3] = L'g';
    Name[4] = L'O'; Name[5] = L'i'; Name[6] = L'd';
    Name[7] = (WCHAR)(L'0' + Index / 10); Name[8] = (WCHAR)(L'0' + Index % 10);
    Name[9] = UNICODE_NULL;
    Value[0] = Oid; Value[1] = Kind; Value[2] = (ULONG)Status;
    (VOID)RtlWriteRegistryValue(RTL_REGISTRY_ABSOLUTE, CywServicePath, Name,
                                REG_BINARY, Value, sizeof(Value));
    CywDiagServiceWrite(L"DiagTrailNext", (ULONG)((Index + 1) % 64));
}

#define CYW_DIAG_LINE 112

static
VOID
CywDiagAppend(
    _Inout_updates_(CYW_DIAG_LINE) PWCHAR Out,
    _Inout_ PULONG Pos,
    _In_opt_z_ PCWSTR Wide,
    _In_opt_z_ PCSTR Narrow)
{
    while (*Pos < CYW_DIAG_LINE - 1)
    {
        WCHAR C = Wide ? *Wide : (WCHAR)(UCHAR)(Narrow ? *Narrow : 0);
        if (C == 0)
            break;
        Out[(*Pos)++] = C;
        if (Wide) Wide++; else Narrow++;
    }
}

static
VOID
CywDiagAppendDec(
    _Inout_updates_(CYW_DIAG_LINE) PWCHAR Out,
    _Inout_ PULONG Pos,
    _In_ LONG Value)
{
    WCHAR Tmp[12];
    ULONG N = 0;
    ULONG U = (Value < 0) ? (ULONG)(-Value) : (ULONG)Value;

    do
    {
        Tmp[N++] = (WCHAR)(L'0' + U % 10);
        U /= 10;
    } while (U != 0 && N < RTL_NUMBER_OF(Tmp));
    if (Value < 0 && *Pos < CYW_DIAG_LINE - 1)
        Out[(*Pos)++] = L'-';
    while (N != 0 && *Pos < CYW_DIAG_LINE - 1)
        Out[(*Pos)++] = Tmp[--N];
}

/* Snapshot of the BSS cache as ENUM_BSS_LIST reports it: DiagBss00..15 =
 * "ssid ch=N rssi=-NN khz=N ie=N age=Ns cap=0xNNNN". PASSIVE_LEVEL only. */
VOID
CywDiagBssSnapshot(
    _In_ PCYW_ADAPTER Adapter)
{
    typedef struct { CHAR Ssid[33]; ULONG Ch; LONG Rssi; ULONG Mhz; ULONG Ie; ULONG Age; USHORT Cap; } SNAP;
    SNAP *Snap;
    ULONG Count, i, j, k;
    LARGE_INTEGER Now;
    WCHAR Name[12];
    WCHAR Wide[CYW_DIAG_LINE];

    if (CywServicePath[0] == UNICODE_NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    Snap = CywAllocate(16 * sizeof(SNAP));
    if (Snap == NULL)
        return;
    RtlZeroMemory(Snap, 16 * sizeof(SNAP));
    NdisGetCurrentSystemTime(&Now);
    NdisAcquireSpinLock(&Adapter->Lock);
    Count = min(Adapter->BssCount, 16UL);
    for (i = 0; i < Count; i++)
    {
        PCYW_BSS B = &Adapter->Bss[i];
        ULONG L = min(B->SsidLength, 32UL);
        RtlCopyMemory(Snap[i].Ssid, B->Ssid, L);
        Snap[i].Ch = B->ChannelNumber;
        Snap[i].Rssi = B->Rssi;
        Snap[i].Mhz = B->ChCenterFrequency;
        Snap[i].Ie = B->IeLength;
        Snap[i].Age = (ULONG)(((ULONG64)Now.QuadPart - B->HostTimestamp) / 10000000ULL);
        Snap[i].Cap = B->CapabilityInformation;
    }
    NdisReleaseSpinLock(&Adapter->Lock);

    for (i = 0; i < 16; i++)
    {
        Name[0] = L'D'; Name[1] = L'i'; Name[2] = L'a'; Name[3] = L'g';
        Name[4] = L'B'; Name[5] = L's'; Name[6] = L's';
        Name[7] = (WCHAR)(L'0' + i / 10); Name[8] = (WCHAR)(L'0' + i % 10);
        Name[9] = UNICODE_NULL;
        if (i >= Count)
        {
            (VOID)RtlDeleteRegistryValue(RTL_REGISTRY_ABSOLUTE, CywServicePath, Name);
            continue;
        }
        for (j = 0; Snap[i].Ssid[j] != 0; j++)
        {
            if (Snap[i].Ssid[j] < 0x20 || Snap[i].Ssid[j] > 0x7E)
                Snap[i].Ssid[j] = '?';
        }
        k = 0;
        CywDiagAppend(Wide, &k, NULL, Snap[i].Ssid);
        CywDiagAppend(Wide, &k, L" ch=", NULL);
        CywDiagAppendDec(Wide, &k, (LONG)Snap[i].Ch);
        CywDiagAppend(Wide, &k, L" rssi=", NULL);
        CywDiagAppendDec(Wide, &k, Snap[i].Rssi);
        CywDiagAppend(Wide, &k, L" khz=", NULL);
        CywDiagAppendDec(Wide, &k, (LONG)(Snap[i].Mhz * 1000));
        CywDiagAppend(Wide, &k, L" ie=", NULL);
        CywDiagAppendDec(Wide, &k, (LONG)Snap[i].Ie);
        CywDiagAppend(Wide, &k, L" age=", NULL);
        CywDiagAppendDec(Wide, &k, (LONG)Snap[i].Age);
        CywDiagAppend(Wide, &k, L"s cap=", NULL);
        CywDiagAppendDec(Wide, &k, (LONG)Snap[i].Cap);
        Wide[k] = UNICODE_NULL;
        (VOID)RtlWriteRegistryValue(RTL_REGISTRY_ABSOLUTE, CywServicePath, Name,
                                    REG_SZ, Wide, (k + 1) * sizeof(WCHAR));
    }
    CywFree(Snap);
}

/* One named DWORD under Services\cyw43455 (PASSIVE_LEVEL only). */
VOID
CywDiagValue(
    _In_ PCWSTR Name,
    _In_ ULONG Value)
{
    CywDiagServiceWrite(Name, Value);
}

VOID
CywDiagInitCalled(
    VOID)
{
    CywDiagServiceWrite(L"DiagInitCalls", (ULONG)InterlockedIncrement(&CywServiceInitCalls));
    CywDiagServiceWrite(L"DiagSvcStage", 0);
    CywDiagServiceWrite(L"DiagSvcFailStage", 0);
    CywDiagServiceWrite(L"DiagSvcStatus", 0);
}

static
VOID
CywDiagServiceMirror(
    _In_ PCYW_ADAPTER Adapter)
{
    CywDiagServiceWrite(L"DiagSvcStage", Adapter->DiagStage);
    CywDiagServiceWrite(L"DiagSvcFailStage", Adapter->DiagFailStage);
    CywDiagServiceWrite(L"DiagSvcStatus", (ULONG)Adapter->DiagStatus);
    CywDiagServiceWrite(L"DiagSvcChipId", Adapter->ChipId);
    CywDiagServiceWrite(L"DiagSvcChipRev", Adapter->ChipRev);
    CywDiagServiceWrite(L"DiagSvcLocalFn", Adapter->LocalFunction);
    CywDiagServiceWrite(L"DiagSvcNative80211", Adapter->Native80211Status);
    CywDiagServiceWrite(L"DiagSvcSdioErr", (ULONG)Adapter->LastSdioStatus);
    CywDiagServiceWrite(L"DiagSvcSdioErrInfo", Adapter->LastSdioInfo);
    CywDiagServiceWrite(L"DiagSvcSdioErrCount", Adapter->SdioErrorCount);
    CywDiagServiceWrite(L"DiagSvcF1Block", Adapter->F1BlockSize);
    CywDiagServiceWrite(L"DiagSvcF2Block", Adapter->F2BlockSize);
    CywDiagServiceWrite(L"DiagSvcRamBase", Adapter->RamBase);
}

VOID
CywDiagStage(
    _In_ PCYW_ADAPTER Adapter,
    _In_ ULONG Stage,
    _In_ NTSTATUS Status)
{
    if (Adapter == NULL)
        return;

    if (NT_SUCCESS(Status))
    {
        if (Stage > Adapter->DiagStage)
            Adapter->DiagStage = Stage;
        CYW_INFO("diag stage %lu ok", Stage);
    }
    else
    {
        Adapter->DiagFailStage = Stage;
        Adapter->DiagStatus = Status;
        CYW_ERR("diag stage %lu FAILED 0x%08lx (last SDIO err 0x%08lx info 0x%08lx, %lu errors)",
                Stage, (ULONG)Status, (ULONG)Adapter->LastSdioStatus,
                Adapter->LastSdioInfo, Adapter->SdioErrorCount);
    }
    CywDiagFlush(Adapter);
    CywDiagServiceMirror(Adapter);
}

VOID
CywDiagDriverEntry(
    _In_ PUNICODE_STRING RegistryPath,
    _In_ NTSTATUS Status)
{
    WCHAR Path[512];
    ULONG Value = (ULONG)Status;
    USHORT Chars;

    CYW_INFO("DriverEntry: NdisMRegisterMiniportDriver 0x%08lx", Value);
    if (RegistryPath == NULL || RegistryPath->Buffer == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
    {
        return;
    }
    Chars = RegistryPath->Length / sizeof(WCHAR);
    if (Chars >= RTL_NUMBER_OF(Path))
        return;
    RtlCopyMemory(Path, RegistryPath->Buffer, Chars * sizeof(WCHAR));
    Path[Chars] = UNICODE_NULL;
    RtlCopyMemory(CywServicePath, Path, (Chars + 1) * sizeof(WCHAR));
    (VOID)RtlWriteRegistryValue(RTL_REGISTRY_ABSOLUTE, Path, L"DiagDriverEntry",
                                REG_DWORD, &Value, sizeof(Value));
}

#endif /* CYW_ENABLE_DIAG */
