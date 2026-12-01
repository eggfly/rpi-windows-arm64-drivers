/*
 * PROJECT:     CYW43xx Native 802.11 Miniport (Windows port)
 * LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
 * PURPOSE:     Chip recognition, firmware download and bring-up
 * COPYRIGHT:   Copyright 2026 Ahmed ARIF <arif.ing@outlook.com>
 *              Windows/WDK port 2026, CYW43455 Windows ARM64 port contributors
 *
 * The following pieces are ports of the Linux brcmfmac driver and keep its
 * ISC license notice (Copyright (c) 2010-2016 Broadcom Corporation; see
 * LICENSE.brcmfmac-ISC):
 *   - firmware name table      (sdio.c brcmf_sdio_fwnames)
 *   - TCM RAM size / base      (chip.c brcmf_chip_tcm_ramsize/_rambase)
 *   - PMU / SR detection       (chip.c brcmf_chip_get_pmu/_sr_capable)
 *   - KSO, CARDCTRL, PMU reload (sdio.c brcmf_sdio_probe_attach/_kso_init)
 *   - SR init, F2 bring-up order (sdio.c brcmf_sdio_firmware_callback/_sr_init)
 *   - NVRAM parser             (firmware.c brcmf_fw_nvram_strip & states)
 *   - CLM download             (common.c brcmf_c_download_blob)
 *   - preinit dcmds            (common.c brcmf_c_preinit_dcmds)
 */

#include "cyw43455.h"

#define CY_DEFAULT_F2_WATERMARK_      0x08
#define CYW_SDIO_DEVICE_ID_43455      0xA9BF
#define CYW_CC_CAP_PMU                0x10000000
#define SBSDIO_FUNC1_SDIOPULLUP       0x1000F
#define CYW_INVALID_RAMBASE           MAXULONG

static const UCHAR CywDefaultMac[6] = {0x00, 0x90, 0x4c, 0xc5, 0x12, 0x38};

/*
 * brcmfmac brcmf_sdio_fwnames (ISC), restricted to the CM3/CR4 SDIO chips
 * this port's bring-up code handles. RevMask bit N matches chip revision N.
 */
static const CYW_CHIP_DESC CywChipTable[] =
{
    /* ChipId  RevMask      firmware base name          CPU               RamBase   */
    { 43430,   0x00000001, L"brcmfmac43430a0-sdio",    CywCpuCoreArmCm3, 0,        CY_DEFAULT_F2_WATERMARK_, 0, FALSE },
    { 43430,   0x00000002, L"brcmfmac43430-sdio",      CywCpuCoreArmCm3, 0,        CY_DEFAULT_F2_WATERMARK_, 0, FALSE },
    { 43430,   0xFFFFFFFC, L"brcmfmac43430b0-sdio",    CywCpuCoreArmCm3, 0,        CY_DEFAULT_F2_WATERMARK_, 0, FALSE },
    { 43439,   0xFFFFFFFF, L"brcmfmac43439-sdio",      CywCpuCoreArmCm3, 0,        CY_DEFAULT_F2_WATERMARK_, 0, FALSE },
    { 0x4345,  0x00000200, L"brcmfmac43456-sdio",      CywCpuCoreArmCr4, 0x198000, CY_DEFAULT_F2_WATERMARK_, 0, FALSE },
    { 0x4345,  0xFFFFFDC0, L"brcmfmac43455-sdio",      CywCpuCoreArmCr4, 0x198000, CY_DEFAULT_F2_WATERMARK_, 0, FALSE },
    { 43454,   0x00000040, L"brcmfmac43455-sdio",      CywCpuCoreArmCr4, 0x198000, CY_DEFAULT_F2_WATERMARK_, 0, FALSE },
};

/* ------------------------------------------------------------------------ */
/* Files                                                                    */
/* ------------------------------------------------------------------------ */

static
NTSTATUS
CywReadFile(
    _In_z_ PCWSTR Path,
    _In_ ULONG MaxSize,
    _Outptr_result_bytebuffer_(*Size) PUCHAR *Buffer,
    _Out_ PULONG Size)
{
    UNICODE_STRING FileName;
    OBJECT_ATTRIBUTES ObjectAttributes;
    IO_STATUS_BLOCK IoStatus;
    FILE_STANDARD_INFORMATION FileInfo;
    HANDLE Handle;
    NTSTATUS Status;
    PUCHAR Data;
    ULONG Length;

    *Buffer = NULL;
    *Size = 0;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;

    RtlInitUnicodeString(&FileName, Path);
    InitializeObjectAttributes(&ObjectAttributes, &FileName,
                               OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);

    Status = ZwCreateFile(&Handle, GENERIC_READ | SYNCHRONIZE, &ObjectAttributes,
                          &IoStatus, NULL, FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ,
                          FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE,
                          NULL, 0);
    if (!NT_SUCCESS(Status))
        return Status;

    Status = ZwQueryInformationFile(Handle, &IoStatus, &FileInfo, sizeof(FileInfo),
                                    FileStandardInformation);
    if (!NT_SUCCESS(Status) || FileInfo.EndOfFile.HighPart != 0 ||
        FileInfo.EndOfFile.LowPart == 0 || FileInfo.EndOfFile.LowPart > MaxSize)
    {
        ZwClose(Handle);
        return NT_SUCCESS(Status) ? STATUS_FILE_INVALID : Status;
    }

    Length = FileInfo.EndOfFile.LowPart;
    Data = CywAllocate(ALIGN_UP_ULONG(Length) + sizeof(ULONG));
    if (Data == NULL)
    {
        ZwClose(Handle);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    Status = ZwReadFile(Handle, NULL, NULL, NULL, &IoStatus, Data, Length, NULL, NULL);
    ZwClose(Handle);
    if (!NT_SUCCESS(Status) || IoStatus.Information != Length)
    {
        CywFree(Data);
        return NT_SUCCESS(Status) ? STATUS_END_OF_FILE : Status;
    }

    *Buffer = Data;
    *Size = Length;
    return STATUS_SUCCESS;
}

static
BOOLEAN
CywIsMissingFile(
    _In_ NTSTATUS Status)
{
    return Status == STATUS_OBJECT_NAME_NOT_FOUND ||
           Status == STATUS_OBJECT_PATH_NOT_FOUND ||
           Status == STATUS_NO_SUCH_FILE;
}

static
NTSTATUS
CywBuildPath(
    _Out_writes_(CYW_FW_PATH_CHARS) PWCHAR Path,
    _In_z_ PCWSTR Directory,
    _In_z_ PCWSTR Base,
    _In_opt_z_ PCWSTR Board,
    _In_z_ PCWSTR Extension)
{
    UNICODE_STRING Out;
    NTSTATUS Status;
    SIZE_T DirLen = wcslen(Directory);

    Out.Buffer = Path;
    Out.Length = 0;
    Out.MaximumLength = (USHORT)((CYW_FW_PATH_CHARS - 1) * sizeof(WCHAR));
    Path[0] = UNICODE_NULL;

    Status = RtlAppendUnicodeToString(&Out, Directory);
    if (NT_SUCCESS(Status) && DirLen != 0 && Directory[DirLen - 1] != L'\\')
        Status = RtlAppendUnicodeToString(&Out, L"\\");
    if (NT_SUCCESS(Status))
        Status = RtlAppendUnicodeToString(&Out, Base);
    if (NT_SUCCESS(Status) && Board != NULL && Board[0] != UNICODE_NULL)
    {
        Status = RtlAppendUnicodeToString(&Out, L".");
        if (NT_SUCCESS(Status))
            Status = RtlAppendUnicodeToString(&Out, Board);
    }
    if (NT_SUCCESS(Status))
        Status = RtlAppendUnicodeToString(&Out, Extension);
    Path[Out.Length / sizeof(WCHAR)] = UNICODE_NULL;
    return Status;
}

/*
 * brcmfmac lookup order: "<base>.<board_type><ext>" then "<base><ext>".
 * On success Path holds the file actually opened (for DiagFirmware etc.).
 */
static
NTSTATUS
CywLoadFirmwareFile(
    _In_ PCYW_ADAPTER Adapter,
    _In_z_ PCWSTR Extension,
    _In_ ULONG MaxSize,
    _Out_writes_(CYW_FW_PATH_CHARS) PWCHAR Path,
    _Outptr_result_bytebuffer_(*Size) PUCHAR *Buffer,
    _Out_ PULONG Size)
{
    PCWSTR Base = Adapter->Config.FirmwareBase[0] != UNICODE_NULL ?
                  Adapter->Config.FirmwareBase : Adapter->ChipDesc->FirmwareBase;
    NTSTATUS Status = STATUS_OBJECT_NAME_NOT_FOUND;

    *Buffer = NULL;
    *Size = 0;
    if (Adapter->Config.BoardType[0] != UNICODE_NULL)
    {
        Status = CywBuildPath(Path, Adapter->Config.FirmwareDirectory, Base,
                              Adapter->Config.BoardType, Extension);
        if (NT_SUCCESS(Status))
            Status = CywReadFile(Path, MaxSize, Buffer, Size);
        if (NT_SUCCESS(Status) || !CywIsMissingFile(Status))
            goto Done;
    }

    Status = CywBuildPath(Path, Adapter->Config.FirmwareDirectory, Base, NULL, Extension);
    if (NT_SUCCESS(Status))
        Status = CywReadFile(Path, MaxSize, Buffer, Size);

Done:
    if (NT_SUCCESS(Status))
        CYW_INFO("loaded %ws (%lu bytes)", Path, *Size);
    else
        CYW_ERR("cannot load %ws: 0x%08lx", Path, (ULONG)Status);
    return Status;
}

/* ------------------------------------------------------------------------ */
/* Clocks                                                                   */
/* ------------------------------------------------------------------------ */

static
NTSTATUS
CywClockRequest(
    _In_ PCYW_ADAPTER Adapter,
    _In_ UCHAR Request,
    _In_ UCHAR AvailMask,
    _In_ ULONG TimeoutMilliseconds)
{
    NTSTATUS Status;
    UCHAR Csr = 0;
    ULONGLONG Deadline;

    if ((Request & ~(SBSDIO_CSR_MASK | SBSDIO_FORCE_HW_CLKREQ_OFF)) != 0 ||
        (AvailMask & ~SBSDIO_AVAIL_MASK) != 0 || TimeoutMilliseconds == 0)
    {
        return STATUS_INVALID_PARAMETER;
    }

    Status = CywSdioWriteByte(Adapter, CYW_SDIO_FUNC_BACKPLANE,
                              SBSDIO_FUNC1_CHIPCLKCSR, Request);
    if (!NT_SUCCESS(Status))
        return Status;

    Deadline = CywNowMs() + TimeoutMilliseconds;
    for (;;)
    {
        Status = CywSdioReadByte(Adapter, CYW_SDIO_FUNC_BACKPLANE,
                                 SBSDIO_FUNC1_CHIPCLKCSR, &Csr);
        if (!NT_SUCCESS(Status))
            return Status;
        if ((Csr & AvailMask) == AvailMask)
            return STATUS_SUCCESS;
        if (CywNowMs() >= Deadline)
            break;
        CywSleepMs(1);
    }

    CYW_ERR("clock request 0x%02x: timeout, CHIPCLKCSR=0x%02x", Request, Csr);
    return STATUS_IO_TIMEOUT;
}

/* ------------------------------------------------------------------------ */
/* Recognition                                                              */
/* ------------------------------------------------------------------------ */

static
ULONG
CywSdioDeviceIdFromHardwareId(
    _In_ PCYW_ADAPTER Adapter)
{
    WCHAR Ids[256];
    ULONG Result = 0;
    PWCHAR p;
    ULONG i;
    NTSTATUS Status;

    RtlZeroMemory(Ids, sizeof(Ids));
    Status = IoGetDeviceProperty(Adapter->Pdo, DevicePropertyHardwareID,
                                 sizeof(Ids) - 2 * sizeof(WCHAR), Ids, &i);
    if (!NT_SUCCESS(Status))
        return 0;

    p = wcsstr(Ids, L"PID_");
    if (p == NULL)
        return 0;
    p += 4;
    for (i = 0; i < 4; i++)
    {
        WCHAR c = p[i];
        ULONG v;
        if (c >= L'0' && c <= L'9') v = c - L'0';
        else if (c >= L'a' && c <= L'f') v = c - L'a' + 10;
        else if (c >= L'A' && c <= L'F') v = c - L'A' + 10;
        else return 0;
        Result = (Result << 4) | v;
    }
    return Result;
}

NTSTATUS
CywChipRecognize(
    _In_ PCYW_ADAPTER Adapter)
{
    NTSTATUS Status;
    ULONG RegData = 0;
    UCHAR Csr = 0;
    ULONG i;
    ULONG SdioDeviceId;

    /* brcmf_sdio_probe_attach / buscoreprep: PLL off, request ALP only. */
    Status = CywClockRequest(Adapter, SBSDIO_FORCE_HW_CLKREQ_OFF | SBSDIO_ALP_AVAIL_REQ,
                             SBSDIO_ALP_AVAIL, Adapter->Config.ClockTimeoutMs);
    if (!NT_SUCCESS(Status))
    {
        CywDiagStage(Adapter, CYW_DIAG_ALP_READY, Status);
        return Status;
    }

    Status = CywSdioReadByte(Adapter, CYW_SDIO_FUNC_BACKPLANE, SBSDIO_FUNC1_CHIPCLKCSR, &Csr);
    if (!NT_SUCCESS(Status))
        return Status;
    if ((Csr & ~SBSDIO_AVAIL_MASK) != (SBSDIO_FORCE_HW_CLKREQ_OFF | SBSDIO_ALP_AVAIL_REQ))
    {
        CYW_ERR("ChipClkCSR access: read 0x%02x", Csr);
        CywDiagStage(Adapter, CYW_DIAG_ALP_READY, STATUS_DEVICE_DATA_ERROR);
        return STATUS_DEVICE_DATA_ERROR;
    }

    Status = CywSdioWriteByte(Adapter, CYW_SDIO_FUNC_BACKPLANE, SBSDIO_FUNC1_CHIPCLKCSR,
                              SBSDIO_FORCE_HW_CLKREQ_OFF | SBSDIO_FORCE_ALP);
    if (!NT_SUCCESS(Status))
        return Status;
    KeStallExecutionProcessor(65);

    /* Also, disable the extra SDIO pull-ups (brcmfmac). */
    (VOID)CywSdioWriteByte(Adapter, CYW_SDIO_FUNC_BACKPLANE, SBSDIO_FUNC1_SDIOPULLUP, 0);

    Status = CywBackplaneReadl(Adapter, SI_ENUM_BASE_DEFAULT, &RegData);
    if (!NT_SUCCESS(Status))
    {
        CywDiagStage(Adapter, CYW_DIAG_CHIP_ID, Status);
        return Status;
    }

    Adapter->ChipId = RegData & CID_ID_MASK;
    Adapter->ChipRev = (RegData & CID_REV_MASK) >> CID_REV_SHIFT;
    CYW_INFO("F1 signature read @0x%08lx=0x%08lx: chip %lu (0x%04lx) rev %lu",
             (ULONG)SI_ENUM_BASE_DEFAULT, RegData, Adapter->ChipId, Adapter->ChipId,
             Adapter->ChipRev);

    Adapter->ChipDesc = NULL;
    for (i = 0; i < RTL_NUMBER_OF(CywChipTable); i++)
    {
        if (CywChipTable[i].ChipId == Adapter->ChipId &&
            Adapter->ChipRev < 32 &&
            (CywChipTable[i].RevMask & (1UL << Adapter->ChipRev)) != 0)
        {
            Adapter->ChipDesc = &CywChipTable[i];
            break;
        }
    }
    if (Adapter->ChipDesc == NULL)
    {
        CYW_ERR("unsupported chip 0x%04lx rev %lu", Adapter->ChipId, Adapter->ChipRev);
        CywDiagStage(Adapter, CYW_DIAG_CHIP_ID, STATUS_DEVICE_CONFIGURATION_ERROR);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    Adapter->CpuCoreType = Adapter->ChipDesc->CpuCore;
    Adapter->RamBase = Adapter->ChipDesc->RamBase;
    Adapter->RamSize = 0;

    /* brcmf_sdio_firmware_callback keys the watermark on the SDIO device id
     * (func1->device), not on the chip id: PID 0xA9BF gets the 43455 values,
     * PID 0x4345 (CM5, Pi 5) uses the default watermark like Linux does. */
    SdioDeviceId = CywSdioDeviceIdFromHardwareId(Adapter);
    Adapter->F2Watermark = Adapter->ChipDesc->F2Watermark;
    Adapter->UseExtendedWatermark = Adapter->ChipDesc->F2WatermarkEnable;
    Adapter->MesBusyCtrl = Adapter->ChipDesc->MesBusyCtrl;
    if (SdioDeviceId == CYW_SDIO_DEVICE_ID_43455)
    {
        Adapter->F2Watermark = CY_43455_F2_WATERMARK;
        Adapter->UseExtendedWatermark = TRUE;
        Adapter->MesBusyCtrl = CY_43455_MES_WATERMARK | SBSDIO_MESBUSYCTRL_ENAB;
    }
    CYW_INFO("SDIO device id 0x%04lx: F2 watermark 0x%02x%s", SdioDeviceId,
             Adapter->F2Watermark, Adapter->UseExtendedWatermark ? " (extended)" : "");

    CywDiagStage(Adapter, CYW_DIAG_CHIP_ID, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

/* brcmf_chip_tcm_ramsize() (ISC) */
static
NTSTATUS
CywChipGetTcmSize(
    _In_ PCYW_ADAPTER Adapter)
{
    ULONG CoreCap = 0, Nab, Nbb, Total, Index, BankInfo = 0, BlockSize;
    ULONGLONG MemSize = 0;
    NTSTATUS Status;

    if (Adapter->Cr4CoreBase == 0)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    Status = CywBackplaneReadl(Adapter, Adapter->Cr4CoreBase + ARMCR4_CAP, &CoreCap);
    if (!NT_SUCCESS(Status))
        return Status;

    Nab = (CoreCap & ARMCR4_TCBANB_MASK) >> ARMCR4_TCBANB_SHIFT;
    Nbb = (CoreCap & ARMCR4_TCBBNB_MASK) >> ARMCR4_TCBBNB_SHIFT;
    Total = Nab + Nbb;
    if (Total == 0 || Total > 64)
        return STATUS_DEVICE_DATA_ERROR;

    for (Index = 0; Index < Total; Index++)
    {
        Status = CywBackplaneWritel(Adapter, Adapter->Cr4CoreBase + ARMCR4_BANKIDX, Index);
        if (NT_SUCCESS(Status))
            Status = CywBackplaneReadl(Adapter, Adapter->Cr4CoreBase + ARMCR4_BANKINFO,
                                      &BankInfo);
        if (!NT_SUCCESS(Status))
            return Status;
        BlockSize = ARMCR4_BSZ_MULT;
        if (BankInfo & ARMCR4_BLK_1K_MASK)
            BlockSize >>= 3;
        MemSize += ((ULONGLONG)(BankInfo & ARMCR4_BSZ_MASK) + 1) * BlockSize;
    }

    if (MemSize == 0 || MemSize > CYW_CHIP_MAX_MEMSIZE)
        return STATUS_DEVICE_DATA_ERROR;
    Adapter->RamSize = (ULONG)MemSize;
    return STATUS_SUCCESS;
}

/* brcmf_chip_setup + brcmf_chip_get_pmu + brcmf_chip_sr_capable (ISC) */
static
NTSTATUS
CywChipSetupPmu(
    _In_ PCYW_ADAPTER Adapter)
{
    NTSTATUS Status;
    ULONG Value = 0;
    ULONG PmuBase;

    if (Adapter->ChipCommonBase == 0)
        Adapter->ChipCommonBase = SI_ENUM_BASE_DEFAULT;

    Status = CywBackplaneReadl(Adapter, Adapter->ChipCommonBase + CC_CAPABILITIES,
                               &Adapter->ChipCaps);
    if (NT_SUCCESS(Status))
        Status = CywBackplaneReadl(Adapter, Adapter->ChipCommonBase + CC_CAPABILITIES_EXT,
                                   &Adapter->ChipCapsExt);
    if (!NT_SUCCESS(Status))
        return Status;

    /* Separate PMU core only when chipcommon rev >= 35 and AOB present. */
    if (!(Adapter->ChipCommonRev >= 35 && (Adapter->ChipCapsExt & CC_CAP_EXT_AOB_PRESENT) &&
          Adapter->PmuBase != 0))
    {
        Adapter->PmuBase = Adapter->ChipCommonBase;
    }
    PmuBase = Adapter->PmuBase;

    Adapter->PmuRev = 0;
    if (Adapter->ChipCaps & CYW_CC_CAP_PMU)
    {
        Status = CywBackplaneReadl(Adapter, PmuBase + PMU_CAPABILITIES, &Value);
        if (!NT_SUCCESS(Status))
            return Status;
        Adapter->PmuRev = Value & PMU_CAP_REV_MASK;
    }

    Adapter->SrCapable = FALSE;
    if (Adapter->PmuRev >= 17)
    {
        switch (Adapter->ChipId)
        {
            case 0x4345:
            case 43454:
                /* explicitly check SR engine enable bit in PMU chipcontrol 3 */
                Status = CywBackplaneWritel(Adapter, PmuBase + PMU_CHIPCONTROL_ADDR, 3);
                if (NT_SUCCESS(Status))
                    Status = CywBackplaneReadl(Adapter, PmuBase + PMU_CHIPCONTROL_DATA, &Value);
                if (NT_SUCCESS(Status))
                    Adapter->SrCapable = (Value & 0x4) != 0;
                break;
            case 43430:
            case 43439:
                Status = CywBackplaneReadl(Adapter, Adapter->ChipCommonBase + CC_SR_CONTROL1,
                                           &Value);
                if (NT_SUCCESS(Status))
                    Adapter->SrCapable = (Value != 0);
                break;
            default:
                break;
        }
    }

    CYW_INFO("ccrev %lu caps 0x%08lx capsext 0x%08lx pmu@0x%08lx rev %lu sdiorev %lu SR %u",
             Adapter->ChipCommonRev, Adapter->ChipCaps, Adapter->ChipCapsExt, PmuBase,
             Adapter->PmuRev, Adapter->SdioCoreRev, Adapter->SrCapable);
    return STATUS_SUCCESS;
}

/* brcmf_sdio_probe_attach tail: KSO, WLAN reset on card reset, PMU reload */
static
NTSTATUS
CywChipAttachSetup(
    _In_ PCYW_ADAPTER Adapter)
{
    NTSTATUS Status;
    UCHAR Value = 0;
    ULONG Pmu = 0;

    /* brcmf_sdio_kso_init: KSO bit exists from SDIO core rev 12 */
    if (Adapter->SdioCoreRev >= 12)
    {
        Status = CywSdioReadByte(Adapter, CYW_SDIO_FUNC_BACKPLANE, SBSDIO_FUNC1_SLEEPCSR, &Value);
        if (!NT_SUCCESS(Status))
            return Status;
        if (!(Value & SBSDIO_FUNC1_SLEEPCSR_KSO_MASK))
        {
            Value |= SBSDIO_FUNC1_SLEEPCSR_KSO_EN;
            Status = CywSdioWriteByte(Adapter, CYW_SDIO_FUNC_BACKPLANE,
                                      SBSDIO_FUNC1_SLEEPCSR, Value);
            if (!NT_SUCCESS(Status))
                return Status;
        }
    }

    /* Drive strength: brcmfmac only tunes 4330/4334/4335/4339/43143/43362;
     * none of the chips in our table, so nothing to do here. */

    /* Set card control so an SDIO card reset does a WLAN backplane reset. */
    Status = CywSdioReadByte(Adapter, CYW_SDIO_FUNC_BUS, SDIO_CCCR_BRCM_CARDCTRL, &Value);
    if (NT_SUCCESS(Status))
    {
        Value |= SDIO_CCCR_BRCM_CARDCTRL_WLANRESET;
        Status = CywSdioWriteByte(Adapter, CYW_SDIO_FUNC_BUS, SDIO_CCCR_BRCM_CARDCTRL, Value);
    }
    if (!NT_SUCCESS(Status))
    {
        /* sdbus may refuse vendor CCCR writes from a function PDO; not fatal. */
        CYW_ERR("CCCR CARDCTRL WLANRESET failed 0x%08lx (continuing)", (ULONG)Status);
    }

    /* Set PMUControl so a backplane reset does PMU state reload. */
    Status = CywBackplaneReadl(Adapter, Adapter->PmuBase + PMU_CONTROL, &Pmu);
    if (!NT_SUCCESS(Status))
        return Status;
    Pmu |= (PMU_CTL_RES_RELOAD << PMU_CTL_RES_SHIFT);
    return CywBackplaneWritel(Adapter, Adapter->PmuBase + PMU_CONTROL, Pmu);
}

/* ------------------------------------------------------------------------ */
/* NVRAM parser -- port of brcmfmac firmware.c (ISC)                        */
/* ------------------------------------------------------------------------ */

typedef enum _CYW_NV_STATE { NvIdle, NvKey, NvValue, NvComment, NvEnd } CYW_NV_STATE;

typedef struct _CYW_NV_PARSER
{
    CYW_NV_STATE State;
    const UCHAR *Data;
    ULONG DataLen;
    PUCHAR Nvram;
    ULONG NvramLen;
    ULONG Pos;
    ULONG Entry;
    BOOLEAN BoardrevFound;
    BOOLEAN StripMac;
} CYW_NV_PARSER, *PCYW_NV_PARSER;

#define CYW_NV_DEFAULT_BOARDREV "boardrev=0xff"
#define CYW_NV_MACADDR_LEN      (7 + 6 * 3)     /* "macaddr=xx:xx:xx:xx:xx:xx" */

static BOOLEAN CywIsNvramChar(CHAR c) { return c != '#' && c >= 0x20 && c < 0x7F; }
static BOOLEAN CywIsWhitespace(CHAR c) { return c == ' ' || c == '\r' || c == '\n' || c == '\t'; }

static
BOOLEAN
CywNvKeyIs(
    _In_ PCYW_NV_PARSER Nvp,
    _In_z_ PCSTR Key)
{
    SIZE_T Len = strlen(Key);
    return Nvp->Entry + Len <= Nvp->DataLen &&
           RtlCompareMemory(&Nvp->Data[Nvp->Entry], Key, Len) == Len;
}

static
CYW_NV_STATE
CywNvStep(
    _Inout_ PCYW_NV_PARSER Nvp)
{
    CHAR c = (CHAR)Nvp->Data[Nvp->Pos];
    ULONG Len;

    switch (Nvp->State)
    {
        case NvIdle:
            if (c == '\n' || c == '#')
                return NvComment;
            if (CywIsWhitespace(c) || c == '\0')
            {
                Nvp->Pos++;
                return NvIdle;
            }
            if (CywIsNvramChar(c))
            {
                Nvp->Entry = Nvp->Pos;
                return NvKey;
            }
            Nvp->Pos++;     /* ignoring invalid character */
            return NvIdle;

        case NvKey:
            if (c == '=')
            {
                CYW_NV_STATE Next = NvValue;

                if (CywNvKeyIs(Nvp, "RAW1"))
                    Next = NvComment;
                if (CywNvKeyIs(Nvp, "boardrev"))
                    Nvp->BoardrevFound = TRUE;
                /* strip macaddr if a platform/registry MAC overrides it */
                if (Nvp->StripMac && CywNvKeyIs(Nvp, "macaddr"))
                    Next = NvComment;
                Nvp->Pos++;
                return Next;
            }
            if (!CywIsNvramChar(c) || c == ' ')
                return NvComment;   /* '=' expected, skip invalid key entry */
            Nvp->Pos++;
            return NvKey;

        case NvValue:
            if (!CywIsNvramChar(c))
            {
                Len = Nvp->Pos - Nvp->Entry;
                if (Nvp->NvramLen + Len + 1 >= CYW_NVRAM_MAX_SIZE)
                    return NvEnd;
                RtlCopyMemory(&Nvp->Nvram[Nvp->NvramLen], &Nvp->Data[Nvp->Entry], Len);
                Nvp->NvramLen += Len;
                Nvp->Nvram[Nvp->NvramLen++] = '\0';
                return NvIdle;
            }
            Nvp->Pos++;
            return NvValue;

        case NvComment:
            while (Nvp->Pos < Nvp->DataLen && Nvp->Data[Nvp->Pos] != '\n' &&
                   Nvp->Data[Nvp->Pos] != '\0')
            {
                Nvp->Pos++;
            }
            if (Nvp->Pos >= Nvp->DataLen)
                return NvEnd;
            Nvp->Pos++;
            return NvIdle;

        default:
            return NvEnd;
    }
}

static
NTSTATUS
CywNvramStrip(
    _In_reads_bytes_(DataLen) const UCHAR *Data,
    _In_ ULONG DataLen,
    _In_opt_ const UCHAR *Mac,
    _Outptr_result_bytebuffer_(*OutLen) PUCHAR *Out,
    _Out_ PULONG OutLen)
{
    CYW_NV_PARSER Nvp;
    ULONG Size;
    ULONG Padded;
    ULONG Token;
    static const CHAR Hex[] = "0123456789abcdef";

    *Out = NULL;
    *OutLen = 0;
    RtlZeroMemory(&Nvp, sizeof(Nvp));

    Nvp.Data = Data;
    Nvp.DataLen = DataLen > CYW_NVRAM_MAX_SIZE ? CYW_NVRAM_MAX_SIZE : DataLen;
    Size = Nvp.DataLen + sizeof(CYW_NV_DEFAULT_BOARDREV) + CYW_NV_MACADDR_LEN + 1 +
           1 + 3 + sizeof(ULONG);
    Nvp.Nvram = CywAllocate(Size);
    if (Nvp.Nvram == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    Nvp.StripMac = (Mac != NULL);

    /* The data buffer from CywReadFile has a NUL guard after the file. */
    while (Nvp.Pos < Nvp.DataLen)
    {
        Nvp.State = CywNvStep(&Nvp);
        if (Nvp.State == NvEnd)
            break;
    }
    /* A value that runs to end-of-file without a newline is still complete. */
    if (Nvp.State == NvValue && Nvp.Pos >= Nvp.DataLen)
    {
        ULONG Len = Nvp.Pos - Nvp.Entry;
        if (Nvp.NvramLen + Len + 1 < CYW_NVRAM_MAX_SIZE)
        {
            RtlCopyMemory(&Nvp.Nvram[Nvp.NvramLen], &Nvp.Data[Nvp.Entry], Len);
            Nvp.NvramLen += Len;
            Nvp.Nvram[Nvp.NvramLen++] = '\0';
        }
    }

    if (Nvp.NvramLen == 0)
    {
        CywFree(Nvp.Nvram);
        return STATUS_DEVICE_DATA_ERROR;
    }

    /* brcmf_fw_add_defaults */
    if (!Nvp.BoardrevFound)
    {
        RtlCopyMemory(&Nvp.Nvram[Nvp.NvramLen], CYW_NV_DEFAULT_BOARDREV,
                      sizeof(CYW_NV_DEFAULT_BOARDREV) - 1);
        Nvp.NvramLen += sizeof(CYW_NV_DEFAULT_BOARDREV) - 1;
        Nvp.Nvram[Nvp.NvramLen++] = '\0';
    }

    /* brcmf_fw_add_macaddr */
    if (Mac != NULL)
    {
        ULONG i;
        PUCHAR p = &Nvp.Nvram[Nvp.NvramLen];

        RtlCopyMemory(p, "macaddr=", 8);
        p += 8;
        for (i = 0; i < 6; i++)
        {
            *p++ = (UCHAR)Hex[Mac[i] >> 4];
            *p++ = (UCHAR)Hex[Mac[i] & 0xF];
            *p++ = (UCHAR)((i == 5) ? '\0' : ':');
        }
        Nvp.NvramLen += CYW_NV_MACADDR_LEN + 1;
    }

    /* roundup(len + 1, 4), zero padded, then the length token */
    Padded = CYW_ALIGN_UP(Nvp.NvramLen + 1, 4);
    while (Nvp.NvramLen < Padded)
        Nvp.Nvram[Nvp.NvramLen++] = '\0';
    Token = Padded / 4;
    Token = (~Token << 16) | (Token & 0x0000FFFF);
    RtlCopyMemory(&Nvp.Nvram[Padded], &Token, sizeof(Token));

    *Out = Nvp.Nvram;
    *OutLen = Padded + sizeof(Token);
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------------ */
/* Download                                                                 */
/* ------------------------------------------------------------------------ */

/* brcmf_sdio_verifymemory: read back and compare in bounded chunks */
static
NTSTATUS
CywVerifyMemory(
    _In_ PCYW_ADAPTER Adapter,
    _In_ ULONG Address,
    _In_reads_bytes_(Length) const UCHAR *Expected,
    _In_ ULONG Length)
{
    const ULONG ChunkSize = 32 * 1024;
    PUCHAR Chunk;
    ULONG Offset = 0;
    NTSTATUS Status = STATUS_SUCCESS;

    Chunk = CywAllocate(ChunkSize);
    if (Chunk == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    while (Offset < Length)
    {
        ULONG Len = min(ChunkSize, Length - Offset);
        SIZE_T Same;

        Status = CywRamRead(Adapter, Address + Offset, Chunk, Len);
        if (!NT_SUCCESS(Status))
            break;
        Same = RtlCompareMemory(Chunk, Expected + Offset, Len);
        if (Same != Len)
        {
            CYW_ERR("download verify mismatch at 0x%08lx", Address + Offset + (ULONG)Same);
            Status = STATUS_DATA_ERROR;
            break;
        }
        Offset += Len;
    }

    CywFree(Chunk);
    return Status;
}

static
NTSTATUS
CywDownloadNvram(
    _In_ PCYW_ADAPTER Adapter,
    _In_ ULONG FirmwareSize)
{
    NTSTATUS Status;
    PUCHAR Raw = NULL;
    PUCHAR Vars = NULL;
    ULONG RawSize = 0;
    ULONG VarsSize = 0;
    ULONG NvramAddress;

    Status = CywLoadFirmwareFile(Adapter, L".txt", CYW_NVRAM_MAX_SIZE * 4,
                                 Adapter->NvramPath, &Raw, &RawSize);
    if (!NT_SUCCESS(Status))
        return Status;
    Raw[RawSize] = '\0';

    Status = CywNvramStrip(Raw, RawSize,
                           Adapter->Config.HaveMacOverride ? Adapter->Config.MacOverride : NULL,
                           &Vars, &VarsSize);
    CywFree(Raw);
    if (!NT_SUCCESS(Status))
        return Status;

    if (Adapter->RamSize < VarsSize ||
        Adapter->RamBase > MAXULONG - Adapter->RamSize)
    {
        Status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto Cleanup;
    }
    /* brcmf_sdio_download_nvram: at the very top of RAM */
    NvramAddress = Adapter->RamBase + Adapter->RamSize - VarsSize;
    if (FirmwareSize > NvramAddress - Adapter->RamBase)
    {
        CYW_ERR("firmware (%lu) and NVRAM (%lu) overlap in %lu bytes of RAM",
                FirmwareSize, VarsSize, Adapter->RamSize);
        Status = STATUS_BUFFER_OVERFLOW;
        goto Cleanup;
    }

    Status = CywRamWrite(Adapter, NvramAddress, Vars, VarsSize);
    if (NT_SUCCESS(Status) && Adapter->Config.VerifyDownload)
        Status = CywVerifyMemory(Adapter, NvramAddress, Vars, VarsSize);
    CYW_INFO("NVRAM %lu bytes at 0x%08lx: 0x%08lx", VarsSize, NvramAddress, (ULONG)Status);

Cleanup:
    CywFree(Vars);
    return Status;
}

NTSTATUS
CywChipDownloadFirmware(
    _In_ PCYW_ADAPTER Adapter)
{
    NTSTATUS Status;
    PUCHAR FwImage = NULL;
    ULONG FwSize = 0;

    if (Adapter->RamSize == 0 || Adapter->ChipDesc == NULL)
        return STATUS_INVALID_PARAMETER;

    Status = CywLoadFirmwareFile(Adapter, L".bin", Adapter->RamSize,
                                 Adapter->FirmwarePath, &FwImage, &FwSize);
    if (!NT_SUCCESS(Status))
    {
        CywDiagStage(Adapter, CYW_DIAG_FW_DOWNLOADED, Status);
        return Status;
    }

    if (FwSize < sizeof(Adapter->RstVec) || FwSize > Adapter->RamSize ||
        Adapter->RamBase > MAXULONG - FwSize)
    {
        CywFree(FwImage);
        CywDiagStage(Adapter, CYW_DIAG_FW_DOWNLOADED, STATUS_INVALID_IMAGE_FORMAT);
        return STATUS_INVALID_IMAGE_FORMAT;
    }

    RtlCopyMemory(&Adapter->RstVec, FwImage, sizeof(Adapter->RstVec));

    Status = CywRamWrite(Adapter, Adapter->RamBase, FwImage, FwSize);
    if (NT_SUCCESS(Status) && Adapter->Config.VerifyDownload)
        Status = CywVerifyMemory(Adapter, Adapter->RamBase, FwImage, FwSize);
    CywFree(FwImage);
    CYW_INFO("firmware %lu bytes at 0x%08lx (rstvec 0x%08lx): 0x%08lx",
             FwSize, Adapter->RamBase, Adapter->RstVec, (ULONG)Status);
    CywDiagStage(Adapter, CYW_DIAG_FW_DOWNLOADED, Status);
    if (!NT_SUCCESS(Status))
        return Status;

    Status = CywDownloadNvram(Adapter, FwSize);
    CywDiagStage(Adapter, CYW_DIAG_NVRAM_DOWNLOADED, Status);
    return Status;
}

/* ------------------------------------------------------------------------ */
/* AXI EROM core enumeration and core reset (Calamity, unchanged logic)      */
/* ------------------------------------------------------------------------ */

#define CYW_EROM_MAX_DESCRIPTORS 4096

static
ULONG
CywEromDescriptorType(
    _In_ ULONG Descriptor)
{
    ULONG Type = Descriptor & DMP_DESC_TYPE_MSK;

    if ((Type & ~DMP_DESC_ADDRSIZE_GT32) == DMP_DESC_ADDRESS)
    {
        return DMP_DESC_ADDRESS;
    }
    return Type;
}

static
NTSTATUS
CywEromReadDescriptor(
    _In_ PCYW_ADAPTER Adapter,
    _Inout_ PULONG EromAddress,
    _Inout_ PULONG Remaining,
    _Out_ PULONG Descriptor)
{
    NTSTATUS Status;

    if (Adapter == NULL || EromAddress == NULL || Remaining == NULL ||
        Descriptor == NULL || *Remaining == 0 || (*EromAddress & 3) != 0 ||
        *EromAddress > MAXULONG - sizeof(ULONG))
    {
        return STATUS_DEVICE_DATA_ERROR;
    }

    Status = CywBackplaneReadl(Adapter, *EromAddress, Descriptor);
    if (NT_SUCCESS(Status))
    {
        *EromAddress += sizeof(ULONG);
        (*Remaining)--;
    }
    return Status;
}

static
NTSTATUS
CywEromGetCoreBases(
    _In_ PCYW_ADAPTER Adapter,
    _Inout_ PULONG EromAddress,
    _Inout_ PULONG Remaining,
    _Out_ PULONG RegisterBase,
    _Out_ PULONG WrapperBase)
{
    NTSTATUS Status;
    ULONG Descriptor;
    ULONG DescriptorType;
    ULONG AddressHigh;
    ULONG SizeDescriptor;
    ULONG SizeType;
    ULONG SlaveType;
    ULONG WrapperType;

    *RegisterBase = 0;
    *WrapperBase = 0;

    Status = CywEromReadDescriptor(Adapter, EromAddress, Remaining,
                                   &Descriptor);
    if (!NT_SUCCESS(Status))
    {
        return Status;
    }

    DescriptorType = CywEromDescriptorType(Descriptor);
    if (DescriptorType == DMP_DESC_MASTER_PORT)
    {
        WrapperType = DMP_SLAVE_TYPE_MWRAP;
    }
    else if (DescriptorType == DMP_DESC_ADDRESS)
    {
        *EromAddress -= sizeof(ULONG);
        WrapperType = DMP_SLAVE_TYPE_SWRAP;
    }
    else
    {
        *EromAddress -= sizeof(ULONG);
        return STATUS_NOT_FOUND;
    }

    while (*Remaining != 0)
    {
        do
        {
            Status = CywEromReadDescriptor(Adapter, EromAddress, Remaining,
                                           &Descriptor);
            if (!NT_SUCCESS(Status))
            {
                return Status;
            }
            DescriptorType = CywEromDescriptorType(Descriptor);
            if (DescriptorType == DMP_DESC_EOT)
            {
                *EromAddress -= sizeof(ULONG);
                return STATUS_SUCCESS;
            }
        } while (DescriptorType != DMP_DESC_ADDRESS &&
                 DescriptorType != DMP_DESC_COMPONENT);

        if (DescriptorType == DMP_DESC_COMPONENT)
        {
            *EromAddress -= sizeof(ULONG);
            return STATUS_SUCCESS;
        }

        AddressHigh = 0;
        if (Descriptor & DMP_DESC_ADDRSIZE_GT32)
        {
            Status = CywEromReadDescriptor(Adapter, EromAddress, Remaining,
                                           &AddressHigh);
            if (!NT_SUCCESS(Status))
            {
                return Status;
            }
        }

        SizeType = (Descriptor & DMP_SLAVE_SIZE_TYPE) >>
                   DMP_SLAVE_SIZE_TYPE_S;
        if (SizeType == DMP_SLAVE_SIZE_DESC)
        {
            Status = CywEromReadDescriptor(Adapter, EromAddress, Remaining,
                                           &SizeDescriptor);
            if (!NT_SUCCESS(Status))
            {
                return Status;
            }
            if (SizeDescriptor & DMP_DESC_ADDRSIZE_GT32)
            {
                Status = CywEromReadDescriptor(Adapter, EromAddress,
                                               Remaining, &SizeDescriptor);
                if (!NT_SUCCESS(Status))
                {
                    return Status;
                }
            }
        }

        if (AddressHigh != 0 ||
            (SizeType != DMP_SLAVE_SIZE_4K &&
             SizeType != DMP_SLAVE_SIZE_8K))
        {
            continue;
        }

        SlaveType = (Descriptor & DMP_SLAVE_TYPE) >> DMP_SLAVE_TYPE_S;
        if (*RegisterBase == 0 && SlaveType == DMP_SLAVE_TYPE_SLAVE)
        {
            *RegisterBase = Descriptor & DMP_SLAVE_ADDR_BASE;
        }
        if (*WrapperBase == 0 && SlaveType == WrapperType)
        {
            *WrapperBase = Descriptor & DMP_SLAVE_ADDR_BASE;
        }
        if (*RegisterBase != 0 && *WrapperBase != 0)
        {
            return STATUS_SUCCESS;
        }
    }

    return STATUS_DEVICE_DATA_ERROR;
}

static
NTSTATUS
CywChipEnumerateCores(
    _In_ PCYW_ADAPTER Adapter)
{
    NTSTATUS Status;
    ULONG EromAddress;
    ULONG Remaining = CYW_EROM_MAX_DESCRIPTORS;
    ULONG Descriptor;
    ULONG DescriptorB;
    ULONG DescriptorType;
    ULONG CoreId;
    ULONG CoreRev;
    ULONG MasterWrappers;
    ULONG SlaveWrappers;
    ULONG RegisterBase;
    ULONG WrapperBase;
    BOOLEAN FoundEnd = FALSE;

    if (Adapter == NULL)
    {
        return STATUS_INVALID_PARAMETER;
    }

    Adapter->Cm3WrapBase = 0;
    Adapter->Cr4WrapBase = 0;
    Adapter->D11WrapBase = 0;
    Adapter->SocramCoreBase = 0;
    Adapter->SocramWrapBase = 0;
    Adapter->SocramCoreRev = 0;
    Adapter->SdioCoreBase = 0;
    Adapter->SdioCoreRev = 0;
    Adapter->Cr4CoreBase = 0;
    Adapter->ChipCommonBase = 0;
    Adapter->ChipCommonRev = 0;
    Adapter->PmuBase = 0;

    Status = CywBackplaneReadl(Adapter, SI_ENUM_BASE_DEFAULT + CC_EROMPTR,
                               &EromAddress);
    if (!NT_SUCCESS(Status))
    {
        return Status;
    }
    if (EromAddress == 0 || (EromAddress & 3) != 0)
    {
        return STATUS_DEVICE_DATA_ERROR;
    }

    while (Remaining != 0)
    {
        Status = CywEromReadDescriptor(Adapter, &EromAddress, &Remaining,
                                       &Descriptor);
        if (!NT_SUCCESS(Status))
        {
            return Status;
        }

        DescriptorType = CywEromDescriptorType(Descriptor);
        if (DescriptorType == DMP_DESC_EOT)
        {
            FoundEnd = TRUE;
            break;
        }
        if (!(Descriptor & DMP_DESC_VALID) ||
            DescriptorType == DMP_DESC_EMPTY ||
            DescriptorType != DMP_DESC_COMPONENT)
        {
            continue;
        }

        CoreId = (Descriptor & DMP_COMP_PARTNUM) >> DMP_COMP_PARTNUM_S;
        Status = CywEromReadDescriptor(Adapter, &EromAddress, &Remaining,
                                       &DescriptorB);
        if (!NT_SUCCESS(Status))
        {
            return Status;
        }
        if (!(DescriptorB & DMP_DESC_VALID) ||
            CywEromDescriptorType(DescriptorB) != DMP_DESC_COMPONENT)
        {
            return STATUS_DEVICE_DATA_ERROR;
        }

        MasterWrappers = (DescriptorB & DMP_COMP_NUM_MWRAP) >>
                         DMP_COMP_NUM_MWRAP_S;
        SlaveWrappers = (DescriptorB & DMP_COMP_NUM_SWRAP) >>
                        DMP_COMP_NUM_SWRAP_S;
        CoreRev = (DescriptorB & DMP_COMP_REVISION) >>
                  DMP_COMP_REVISION_S;
        if (MasterWrappers + SlaveWrappers == 0)
        {
            continue;
        }

        Status = CywEromGetCoreBases(Adapter, &EromAddress, &Remaining,
                                     &RegisterBase, &WrapperBase);
        if (Status == STATUS_NOT_FOUND)
        {
            continue;
        }
        if (!NT_SUCCESS(Status))
        {
            return Status;
        }

        if (CoreId == BCMA_CORE_CHIPCOMMON)
        {
            if (Adapter->ChipCommonBase == 0 && RegisterBase != 0)
            {
                Adapter->ChipCommonBase = RegisterBase;
                Adapter->ChipCommonRev = CoreRev;
            }
        }
        else if (CoreId == BCMA_CORE_PMU)
        {
            if (Adapter->PmuBase == 0 && RegisterBase != 0)
                Adapter->PmuBase = RegisterBase;
        }
        else if (CoreId == BCMA_CORE_ARM_CM3)
        {
            if (WrapperBase == 0 || Adapter->Cm3WrapBase != 0)
            {
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            }
            Adapter->Cm3WrapBase = WrapperBase;
        }
        else if (CoreId == BCMA_CORE_ARM_CR4)
        {
            if (WrapperBase == 0 || Adapter->Cr4WrapBase != 0)
            {
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            }
            Adapter->Cr4WrapBase = WrapperBase;
            Adapter->Cr4CoreBase = RegisterBase;
        }
        else if (CoreId == BCMA_CORE_80211)
        {
            if (WrapperBase != 0 && Adapter->D11WrapBase == 0)
            {
                Adapter->D11WrapBase = WrapperBase;
            }
        }
        else if (CoreId == BCMA_CORE_INTERNAL_MEM)
        {
            if (RegisterBase == 0 || WrapperBase == 0 ||
                Adapter->SocramCoreBase != 0)
            {
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            }
            Adapter->SocramCoreBase = RegisterBase;
            Adapter->SocramWrapBase = WrapperBase;
            Adapter->SocramCoreRev = CoreRev;
        }
        else if (CoreId == BCMA_CORE_SDIO_DEV)
        {
            if (RegisterBase == 0 || Adapter->SdioCoreBase != 0)
            {
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            }
            Adapter->SdioCoreBase = RegisterBase;
            Adapter->SdioCoreRev = CoreRev;
        }
    }

    if (!FoundEnd || Adapter->SdioCoreBase == 0)
    {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    if (Adapter->CpuCoreType == CywCpuCoreArmCm3)
    {
        if (Adapter->Cm3WrapBase == 0 || Adapter->D11WrapBase == 0 ||
            Adapter->SocramCoreBase == 0 || Adapter->SocramWrapBase == 0)
        {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    }
    else if (Adapter->CpuCoreType == CywCpuCoreArmCr4)
    {
        if (Adapter->Cr4WrapBase == 0)
        {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    }
    else
    {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    return STATUS_SUCCESS;
}

static
NTSTATUS
CywChipDisableCore(
    _In_ PCYW_ADAPTER Adapter,
    _In_ ULONG WrapBase,
    _In_ ULONG Prereset,
    _In_ ULONG Reset)
{
    NTSTATUS Status;
    ULONG Value;
    ULONG Count;

    if (Adapter == NULL || WrapBase == 0 ||
        WrapBase > MAXULONG - BCMA_RESET_CTL)
    {
        return STATUS_INVALID_PARAMETER;
    }

    Status = CywBackplaneReadl(Adapter, WrapBase + BCMA_RESET_CTL, &Value);
    if (!NT_SUCCESS(Status))
    {
        return Status;
    }

    if (!(Value & BCMA_RESET_CTL_RESET))
    {
        Status = CywBackplaneWritel(Adapter, WrapBase + BCMA_IOCTL,
                                    Prereset | SICF_FGC | SICF_CLOCK_EN);
        if (NT_SUCCESS(Status))
        {
            Status = CywBackplaneReadl(Adapter, WrapBase + BCMA_IOCTL,
                                       &Value);
        }
        if (NT_SUCCESS(Status))
        {
            Status = CywBackplaneWritel(Adapter, WrapBase + BCMA_RESET_CTL,
                                        BCMA_RESET_CTL_RESET);
        }
        if (!NT_SUCCESS(Status))
        {
            return Status;
        }

        KeStallExecutionProcessor(10);
        for (Count = 0; Count < 30; Count++)
        {
            Status = CywBackplaneReadl(Adapter,
                                       WrapBase + BCMA_RESET_CTL, &Value);
            if (!NT_SUCCESS(Status))
            {
                return Status;
            }
            if (Value & BCMA_RESET_CTL_RESET)
            {
                break;
            }
            KeStallExecutionProcessor(10);
        }
        if (!(Value & BCMA_RESET_CTL_RESET))
        {
            return STATUS_DEVICE_NOT_READY;
        }
    }

    Status = CywBackplaneWritel(Adapter, WrapBase + BCMA_IOCTL,
                                Reset | SICF_FGC | SICF_CLOCK_EN);
    if (NT_SUCCESS(Status))
    {
        Status = CywBackplaneReadl(Adapter, WrapBase + BCMA_IOCTL, &Value);
    }
    return Status;
}

static
NTSTATUS
CywChipResetCore(
    _In_ PCYW_ADAPTER Adapter,
    _In_ ULONG WrapBase,
    _In_ ULONG Prereset,
    _In_ ULONG Reset,
    _In_ ULONG Postreset)
{
    NTSTATUS Status;
    ULONG Value;
    ULONG Count;

    Status = CywChipDisableCore(Adapter, WrapBase, Prereset, Reset);
    if (!NT_SUCCESS(Status))
    {
        return Status;
    }

    for (Count = 0; Count <= 50; Count++)
    {
        Status = CywBackplaneReadl(Adapter, WrapBase + BCMA_RESET_CTL,
                                   &Value);
        if (!NT_SUCCESS(Status))
        {
            return Status;
        }
        if (!(Value & BCMA_RESET_CTL_RESET))
        {
            break;
        }
        if (Count == 50)
        {
            return STATUS_DEVICE_NOT_READY;
        }

        Status = CywBackplaneWritel(Adapter, WrapBase + BCMA_RESET_CTL, 0);
        if (!NT_SUCCESS(Status))
        {
            return Status;
        }
        KeStallExecutionProcessor(50);
    }

    Status = CywBackplaneWritel(Adapter, WrapBase + BCMA_IOCTL,
                                Postreset | SICF_CLOCK_EN);
    if (NT_SUCCESS(Status))
    {
        Status = CywBackplaneReadl(Adapter, WrapBase + BCMA_IOCTL, &Value);
    }
    if (NT_SUCCESS(Status))
    {
        KeStallExecutionProcessor(10);
    }
    return Status;
}

static
NTSTATUS
CywChipIsCoreUp(
    _In_ PCYW_ADAPTER Adapter,
    _In_ ULONG WrapBase,
    _Out_ PBOOLEAN IsUp)
{
    NTSTATUS Status;
    ULONG Ioctl;
    ULONG Reset;

    if (Adapter == NULL || WrapBase == 0 || IsUp == NULL ||
        WrapBase > MAXULONG - BCMA_RESET_CTL)
    {
        return STATUS_INVALID_PARAMETER;
    }

    Status = CywBackplaneReadl(Adapter, WrapBase + BCMA_IOCTL, &Ioctl);
    if (!NT_SUCCESS(Status))
    {
        return Status;
    }
    Status = CywBackplaneReadl(Adapter, WrapBase + BCMA_RESET_CTL, &Reset);
    if (!NT_SUCCESS(Status))
    {
        return Status;
    }

    *IsUp = ((Ioctl & (SICF_FGC | SICF_CLOCK_EN)) == SICF_CLOCK_EN &&
             !(Reset & BCMA_RESET_CTL_RESET));
    return STATUS_SUCCESS;
}

static
NTSTATUS
CywChipSetPassiveCm3(
    _In_ PCYW_ADAPTER Adapter)
{
    NTSTATUS Status;

    if (Adapter == NULL || Adapter->Cm3WrapBase == 0 ||
        Adapter->D11WrapBase == 0 || Adapter->SocramCoreBase == 0 ||
        Adapter->SocramWrapBase == 0)
    {
        return STATUS_INVALID_PARAMETER;
    }

    Status = CywChipDisableCore(Adapter, Adapter->Cm3WrapBase, 0, 0);
    if (!NT_SUCCESS(Status))
    {
        return Status;
    }

    Status = CywChipResetCore(Adapter, Adapter->D11WrapBase,
                              D11_BCMA_IOCTL_PHYRESET |
                              D11_BCMA_IOCTL_PHYCLOCKEN,
                              D11_BCMA_IOCTL_PHYCLOCKEN,
                              D11_BCMA_IOCTL_PHYCLOCKEN);
    if (!NT_SUCCESS(Status))
    {
        return Status;
    }

    Status = CywChipResetCore(Adapter, Adapter->SocramWrapBase, 0, 0, 0);
    if (!NT_SUCCESS(Status))
    {
        return Status;
    }

    Status = CywBackplaneWritel(Adapter,
                               Adapter->SocramCoreBase + SOCRAM_BANKIDX,
                               3);
    if (!NT_SUCCESS(Status))
    {
        return Status;
    }
    return CywBackplaneWritel(Adapter,
                              Adapter->SocramCoreBase + SOCRAM_BANKPDA,
                              0);
}

static
NTSTATUS
CywChipGetSocramSize(
    _In_ PCYW_ADAPTER Adapter)
{
    NTSTATUS Status;
    BOOLEAN IsUp;
    ULONG CoreInfo;
    ULONG BankCount;
    ULONG BankSize;
    ULONG LastSegmentSize;
    ULONG Index;
    ULONGLONG RamSize = 0;

    if (Adapter == NULL || Adapter->SocramCoreBase == 0 ||
        Adapter->SocramWrapBase == 0 || Adapter->SocramCoreRev < 4)
    {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    Status = CywChipIsCoreUp(Adapter, Adapter->SocramWrapBase, &IsUp);
    if (!NT_SUCCESS(Status))
    {
        return Status;
    }
    if (!IsUp)
    {
        Status = CywChipResetCore(Adapter, Adapter->SocramWrapBase,
                                  0, 0, 0);
        if (!NT_SUCCESS(Status))
        {
            return Status;
        }
    }

    Status = CywBackplaneReadl(Adapter,
                               Adapter->SocramCoreBase + SOCRAM_COREINFO,
                               &CoreInfo);
    if (!NT_SUCCESS(Status))
    {
        return Status;
    }

    BankCount = (CoreInfo & SRCI_SRNB_MASK) >> SRCI_SRNB_SHIFT;
    if (Adapter->SocramCoreRev <= 7 || Adapter->SocramCoreRev == 12)
    {
        BankSize = CoreInfo & SRCI_SRBSZ_MASK;
        LastSegmentSize = (CoreInfo & SRCI_LSS_MASK) >> SRCI_LSS_SHIFT;
        if (BankCount == 0 || BankSize + SR_BSZ_BASE >= 32 ||
            LastSegmentSize + SR_BSZ_BASE > 32)
        {
            return STATUS_DEVICE_DATA_ERROR;
        }
        if (LastSegmentSize != 0)
        {
            BankCount--;
        }
        RamSize = (ULONGLONG)BankCount << (BankSize + SR_BSZ_BASE);
        if (LastSegmentSize != 0)
        {
            RamSize += 1ULL << ((LastSegmentSize - 1) + SR_BSZ_BASE);
        }
    }
    else
    {
        if (Adapter->SocramCoreRev >= 23)
        {
            BankCount = (CoreInfo & (SRCI_SRNB_MASK |
                                     SRCI_SRNB_MASK_EXT)) >>
                        SRCI_SRNB_SHIFT;
        }
        if (BankCount == 0)
        {
            return STATUS_DEVICE_DATA_ERROR;
        }

        for (Index = 0; Index < BankCount; Index++)
        {
            Status = CywBackplaneWritel(Adapter,
                                       Adapter->SocramCoreBase +
                                       SOCRAM_BANKIDX,
                                       (SOCRAM_MEMTYPE_RAM <<
                                        SOCRAM_BANKIDX_MEMTYPE_SHIFT) |
                                       Index);
            if (!NT_SUCCESS(Status))
            {
                return Status;
            }
            Status = CywBackplaneReadl(Adapter,
                                      Adapter->SocramCoreBase +
                                      SOCRAM_BANKINFO,
                                      &BankSize);
            if (!NT_SUCCESS(Status))
            {
                return Status;
            }
            RamSize += ((BankSize & SOCRAM_BANKINFO_SZMASK) + 1ULL) *
                       SOCRAM_BANKINFO_SZBASE;
            if (RamSize > CYW_CHIP_MAX_MEMSIZE)
            {
                return STATUS_DEVICE_DATA_ERROR;
            }
        }
    }

    if (RamSize == 0 || RamSize > CYW_CHIP_MAX_MEMSIZE)
    {
        return STATUS_DEVICE_DATA_ERROR;
    }

    Adapter->RamSize = (ULONG)RamSize;
    return STATUS_SUCCESS;
}

static
NTSTATUS
CywChipSetActive(
    _In_ PCYW_ADAPTER Adapter,
    _In_ ULONG Rstvec)
{
    NTSTATUS Status;
    BOOLEAN IsUp;

    if (Adapter == NULL || Adapter->ControlBuffer == NULL)
    {
        return STATUS_INVALID_PARAMETER;
    }

    if (Adapter->CpuCoreType == CywCpuCoreArmCm3)
    {
        Status = CywChipIsCoreUp(Adapter, Adapter->SocramWrapBase, &IsUp);
        if (!NT_SUCCESS(Status))
        {
            return Status;
        }
        if (!IsUp)
        {
            return STATUS_DEVICE_NOT_READY;
        }

        Status = CywBackplaneWritel(Adapter,
                                   Adapter->SdioCoreBase + SD_REG_INTSTATUS,
                                   MAXULONG);
        if (!NT_SUCCESS(Status))
        {
            return Status;
        }
        return CywChipResetCore(Adapter, Adapter->Cm3WrapBase, 0, 0, 0);
    }

    if (Adapter->CpuCoreType == CywCpuCoreArmCr4 &&
        Adapter->Cr4WrapBase != 0)
    {
        /* brcmf_sdio_buscore_activate(): clear all SDIO core interrupts first */
        Status = CywBackplaneWritel(Adapter,
                                   Adapter->SdioCoreBase + SD_REG_INTSTATUS,
                                   MAXULONG);
        if (!NT_SUCCESS(Status))
        {
            return Status;
        }
        ((PULONG)Adapter->ControlBuffer)[0] = Rstvec;
        Status = CywRamWrite(Adapter, 0, Adapter->ControlBuffer,
                             sizeof(Rstvec));
        if (!NT_SUCCESS(Status))
        {
            return Status;
        }

        return CywChipResetCore(Adapter, Adapter->Cr4WrapBase,
                                ARMCR4_BCMA_IOCTL_CPUHALT, 0, 0);
    }

    return STATUS_DEVICE_CONFIGURATION_ERROR;
}

static
BOOLEAN
CywIsValidEthernetAddress(
    _In_reads_(CYW_ADDRESS_LENGTH) const UCHAR *Address)
{
    UCHAR Nonzero = 0;
    ULONG Index;

    if (Address == NULL || (Address[0] & 1) != 0)
    {
        return FALSE;
    }

    for (Index = 0; Index < CYW_ADDRESS_LENGTH; Index++)
    {
        Nonzero |= Address[Index];
    }
    return Nonzero != 0;
}


/* brcmf_c_download_blob (ISC): 1400-byte chunks, clmload_status on failure */
static
NTSTATUS
CywDownloadClm(
    _In_ PCYW_ADAPTER Adapter)
{
    NTSTATUS Status;
    PUCHAR Blob = NULL;
    ULONG BlobSize = 0;
    PCYW_DLOAD_DATA Chunk;
    ULONG HdrSize = FIELD_OFFSET(CYW_DLOAD_DATA, Data);
    ULONG Offset;
    ULONG ClmStatus = 0;

    Status = CywLoadFirmwareFile(Adapter, L".clm_blob", CYW_FILE_MAX_SIZE,
                                 Adapter->ClmPath, &Blob, &BlobSize);
    if (!NT_SUCCESS(Status))
    {
        if (CywIsMissingFile(Status))
        {
            /* brcmfmac: "no clm_blob available, device may have limited
             * channels available" -- not fatal. */
            Adapter->ClmPath[0] = UNICODE_NULL;
            return STATUS_SUCCESS;
        }
        return Status;
    }

    Chunk = CywAllocate(HdrSize + CYW_CLM_CHUNK_LEN);
    if (Chunk == NULL)
    {
        CywFree(Blob);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    Offset = 0;
    while (Offset < BlobSize)
    {
        ULONG Len = BlobSize - Offset;
        ULONG Flag = CYW_DLOAD_HANDLER_VER << CYW_DLOAD_FLAG_VER_SHIFT;

        if (Len > CYW_CLM_CHUNK_LEN)
            Len = CYW_CLM_CHUNK_LEN;
        if (Offset == 0)
            Flag |= CYW_DL_BEGIN;
        if (Offset + Len == BlobSize)
            Flag |= CYW_DL_END;

        Chunk->Flag = (USHORT)Flag;
        Chunk->DloadType = CYW_DL_TYPE_CLM;
        Chunk->Len = Len;
        Chunk->Crc = 0;
        RtlCopyMemory(Chunk->Data, Blob + Offset, Len);

        Status = CywFilIovarSet(Adapter, "clmload", Chunk, HdrSize + Len);
        if (!NT_SUCCESS(Status))
            break;
        Offset += Len;
    }

    if (!NT_SUCCESS(Status))
    {
        if (NT_SUCCESS(CywFilIovarGet(Adapter, "clmload_status", &ClmStatus, sizeof(ClmStatus))))
            CYW_ERR("clmload failed at %lu/%lu: clmload_status=%lu", Offset, BlobSize, ClmStatus);
        Status = STATUS_IO_DEVICE_ERROR;
    }

    CywFree(Chunk);
    CywFree(Blob);
    return Status;
}

static
NTSTATUS
CywSetCountry(
    _In_ PCYW_ADAPTER Adapter,
    _In_z_ PCSTR Alpha2,
    _In_ LONG Rev)
{
    CYW_COUNTRY_LE Cc;

    if (Alpha2 == NULL || Alpha2[0] == ANSI_NULL || Alpha2[1] == ANSI_NULL ||
        Alpha2[2] != ANSI_NULL)
    {
        return STATUS_INVALID_PARAMETER;
    }

    RtlZeroMemory(&Cc, sizeof(Cc));
    Cc.Rev = Rev;
    Cc.CountryAbbrev[0] = Alpha2[0];
    Cc.CountryAbbrev[1] = Alpha2[1];
    Cc.Ccode[0] = Alpha2[0];
    Cc.Ccode[1] = Alpha2[1];
    return CywFilIovarSet(Adapter, "country", &Cc, sizeof(Cc));
}

static
VOID
CywGetStringIovar(
    _In_ PCYW_ADAPTER Adapter,
    _In_z_ PCSTR Name,
    _Out_writes_(Chars) PCHAR Out,
    _In_ ULONG Chars)
{
    CHAR Buffer[256];
    ULONG i;

    Out[0] = ANSI_NULL;
    RtlZeroMemory(Buffer, sizeof(Buffer));
    if (!NT_SUCCESS(CywFilIovarGet(Adapter, Name, Buffer, sizeof(Buffer))))
        return;
    Buffer[sizeof(Buffer) - 1] = ANSI_NULL;
    for (i = 0; i + 1 < Chars && Buffer[i] != ANSI_NULL && Buffer[i] != '\n'; i++)
        Out[i] = Buffer[i];
    Out[i] = ANSI_NULL;
}

static
VOID
CywGenerateMac(
    _In_ PCYW_ADAPTER Adapter,
    _Out_writes_(6) PUCHAR Mac)
{
    ULONG Seed;
    ULONG i;

    if (CywLoadGeneratedMac(Adapter, Mac))
        return;

    {
        LARGE_INTEGER Now;
        KeQuerySystemTimePrecise(&Now);
        Seed = (ULONG)KeQueryInterruptTime() ^ (ULONG)(ULONG_PTR)Adapter ^
               (ULONG)KeQueryPerformanceCounter(NULL).LowPart ^ Now.LowPart ^ Now.HighPart;
    }
    if (Seed == 0)
        Seed = 0x2545F491;
    for (i = 0; i < 6; i++)
    {
        /* xorshift32; only needs to be unpredictable enough to avoid clashes */
        Seed ^= Seed << 13;
        Seed ^= Seed >> 17;
        Seed ^= Seed << 5;
        Mac[i] = (UCHAR)(Seed >> 11);
    }
    Mac[0] = (UCHAR)((Mac[0] & 0xFE) | 0x02);   /* unicast, locally administered */
    CywPersistGeneratedMac(Adapter, Mac);
}

/* MAC policy: registry MacAddress (injected into NVRAM) > chip/NVRAM value;
 * brcmfmac replaces the Broadcom default 00:90:4c:c5:12:38 with a random
 * address -- we keep the generated one stable in the registry. NDIS
 * NetworkAddress, when set, only changes the current address. */
static
NTSTATUS
CywSetupMacAddress(
    _In_ PCYW_ADAPTER Adapter)
{
    NTSTATUS Status;
    UCHAR Mac[CYW_ADDRESS_LENGTH];

    Status = CywFilIovarGet(Adapter, "cur_etheraddr", Mac, sizeof(Mac));
    if (!NT_SUCCESS(Status))
        return Status;

    if (!CywIsValidEthernetAddress(Mac) ||
        RtlCompareMemory(Mac, CywDefaultMac, sizeof(Mac)) == sizeof(Mac))
    {
        CywGenerateMac(Adapter, Mac);
        CYW_ERR("firmware reports default/invalid MAC; using generated "
                "%02x:%02x:%02x:%02x:%02x:%02x (set MacAddress in the registry for the real one)",
                Mac[0], Mac[1], Mac[2], Mac[3], Mac[4], Mac[5]);
        Status = CywFilIovarSet(Adapter, "cur_etheraddr", Mac, sizeof(Mac));
        if (!NT_SUCCESS(Status))
            return Status;
    }
    RtlCopyMemory(Adapter->PermanentAddress, Mac, sizeof(Mac));
    RtlCopyMemory(Adapter->CurrentAddress, Mac, sizeof(Mac));

    if (Adapter->Config.HaveNetworkAddress &&
        RtlCompareMemory(Adapter->Config.NetworkAddress, Mac, sizeof(Mac)) != sizeof(Mac))
    {
        Status = CywFilIovarSet(Adapter, "cur_etheraddr", Adapter->Config.NetworkAddress,
                                CYW_ADDRESS_LENGTH);
        if (NT_SUCCESS(Status))
            RtlCopyMemory(Adapter->CurrentAddress, Adapter->Config.NetworkAddress,
                          CYW_ADDRESS_LENGTH);
        else
            CYW_ERR("NetworkAddress override rejected 0x%08lx", (ULONG)Status);
    }
    return STATUS_SUCCESS;
}

/*
 * brcmf_sdio_firmware_callback (ISC) after the ARM is running:
 * HT clock -> force HT -> mailbox version -> enable F2 (bounded) ->
 * host interrupt mask -> watermarks -> SR init (or restore clock) -> INTEN.
 */
static
NTSTATUS
CywChipStartF2(
    _In_ PCYW_ADAPTER Adapter)
{
    NTSTATUS Status;
    UCHAR SaveClk = 0;
    UCHAR Value = 0;

    Status = CywClockRequest(Adapter, SBSDIO_HT_AVAIL_REQ, SBSDIO_HT_AVAIL,
                             Adapter->Config.ClockTimeoutMs);
    if (!NT_SUCCESS(Status))
        return Status;

    /* Force clocks on backplane to be sure F2 interrupt propagates */
    Status = CywSdioReadByte(Adapter, CYW_SDIO_FUNC_BACKPLANE, SBSDIO_FUNC1_CHIPCLKCSR, &SaveClk);
    if (NT_SUCCESS(Status))
        Status = CywSdioWriteByte(Adapter, CYW_SDIO_FUNC_BACKPLANE, SBSDIO_FUNC1_CHIPCLKCSR,
                                  (UCHAR)(SaveClk | SBSDIO_FORCE_HT));
    if (!NT_SUCCESS(Status))
        return Status;

    if (Adapter->LocalFunction == CYW_SDIO_FUNC_RADIO)
    {
        Status = CywSdioSetBlockSize(Adapter, CYW_SDIO_FUNC_RADIO, CYW_F2_BLOCKSIZE);
        if (!NT_SUCCESS(Status))
            return Status;
    }

    Status = CywBackplaneWritel(Adapter, Adapter->SdioCoreBase + SD_REG_TOSBMAILBOXDATA,
                                SMB_DATA_VERSION);
    if (!NT_SUCCESS(Status))
        return Status;

    Status = CywSdioEnableFunction(Adapter, CYW_SDIO_FUNC_RADIO,
                                   Adapter->Config.F2ReadyTimeoutMs);
    if (!NT_SUCCESS(Status))
    {
        CYW_ERR("F2 did not become ready within %lu ms (0x%08lx): firmware not running?",
                Adapter->Config.F2ReadyTimeoutMs, (ULONG)Status);
        return Status;
    }
    Adapter->F2Enabled = TRUE;

    if (Adapter->LocalFunction == CYW_SDIO_FUNC_BACKPLANE)
    {
        /* F2 is ready now, so sdbus can finish starting the FN_2 PDO and the
         * transport there registers its interface. Then take its block size. */
        Status = CywSdioEnsureRemote(Adapter);
        if (NT_SUCCESS(Status))
            Status = CywSdioSetBlockSize(Adapter, CYW_SDIO_FUNC_RADIO, CYW_F2_BLOCKSIZE);
        if (!NT_SUCCESS(Status))
        {
            CYW_ERR("F2 transport not available 0x%08lx (is cyw43455sdio on FN_2, "
                    "and did FN_2 fail its start before the firmware ran?)", (ULONG)Status);
            return Status;
        }
    }

    Status = CywBackplaneWritel(Adapter, Adapter->SdioCoreBase + SD_REG_HOSTINTMASK,
                                CYW_HOSTINTMASK);
    if (!NT_SUCCESS(Status))
        return Status;

    Status = CywSdioWriteByte(Adapter, CYW_SDIO_FUNC_BACKPLANE, SBSDIO_FUNC1_WATERMARK,
                              Adapter->F2Watermark);
    if (NT_SUCCESS(Status) && Adapter->UseExtendedWatermark)
    {
        Status = CywSdioReadByte(Adapter, CYW_SDIO_FUNC_BACKPLANE, SBSDIO_DEVICE_CTL, &Value);
        if (NT_SUCCESS(Status))
            Status = CywSdioWriteByte(Adapter, CYW_SDIO_FUNC_BACKPLANE, SBSDIO_DEVICE_CTL,
                                      (UCHAR)(Value | SBSDIO_DEVCTL_F2WM_ENAB));
        if (NT_SUCCESS(Status) && Adapter->MesBusyCtrl != 0)
            Status = CywSdioWriteByte(Adapter, CYW_SDIO_FUNC_BACKPLANE,
                                      SBSDIO_FUNC1_MESBUSYCTRL, Adapter->MesBusyCtrl);
    }
    if (!NT_SUCCESS(Status))
        return Status;

    if (Adapter->SrCapable)
    {
        /* brcmf_sdio_sr_init: HT wait on wake, CMD14 card capability, FORCE_HT */
        Status = CywSdioReadByte(Adapter, CYW_SDIO_FUNC_BACKPLANE, SBSDIO_FUNC1_WAKEUPCTRL, &Value);
        if (NT_SUCCESS(Status))
            Status = CywSdioWriteByte(Adapter, CYW_SDIO_FUNC_BACKPLANE, SBSDIO_FUNC1_WAKEUPCTRL,
                                      (UCHAR)(Value | (1u << SBSDIO_FUNC1_WCTRL_HTWAIT_SHIFT)));
        if (NT_SUCCESS(Status))
        {
            NTSTATUS CapStatus = CywSdioWriteByte(Adapter, CYW_SDIO_FUNC_BUS, SDIO_CCCR_BRCM_CARDCAP,
                                                  SDIO_CCCR_BRCM_CARDCAP_CMD14_SUPPORT |
                                                  SDIO_CCCR_BRCM_CARDCAP_CMD14_EXT);
            if (!NT_SUCCESS(CapStatus))
                CYW_ERR("CCCR CARDCAP write failed 0x%08lx (continuing)", (ULONG)CapStatus);
            Status = CywSdioWriteByte(Adapter, CYW_SDIO_FUNC_BACKPLANE, SBSDIO_FUNC1_CHIPCLKCSR,
                                      SBSDIO_FORCE_HT);
        }
        if (!NT_SUCCESS(Status))
            return Status;
        Adapter->SrEnabled = TRUE;
    }
    else
    {
        Status = CywSdioWriteByte(Adapter, CYW_SDIO_FUNC_BACKPLANE, SBSDIO_FUNC1_CHIPCLKCSR,
                                  SaveClk);
        if (!NT_SUCCESS(Status))
            return Status;
    }

    /* sdio_claim_irq(func1/func2) equivalent */
    Status = CywSdioReadByte(Adapter, CYW_SDIO_FUNC_BUS, SDIO_CCCR_INTEN, &Value);
    if (NT_SUCCESS(Status))
        Status = CywSdioWriteByte(Adapter, CYW_SDIO_FUNC_BUS, SDIO_CCCR_INTEN,
                                  (UCHAR)(Value | SDIO_INTR_ENABLE_MASTER |
                                          SDIO_FUNC_ENABLE_1 | SDIO_FUNC_ENABLE_2));
    if (!NT_SUCCESS(Status))
        CYW_ERR("CCCR INTEN write failed 0x%08lx; relying on polling", (ULONG)Status);
    return STATUS_SUCCESS;
}

/* brcmf_c_preinit_dcmds (ISC) + Calamity's bring-up iovars */
static
NTSTATUS
CywChipPreinit(
    _In_ PCYW_ADAPTER Adapter)
{
    NTSTATUS Status;
    ULONG RevInfo[17];

    RtlZeroMemory(RevInfo, sizeof(RevInfo));
    if (NT_SUCCESS(CywFilCmdGet(Adapter, BRCMF_C_GET_REVINFO, RevInfo, sizeof(RevInfo))))
    {
        Adapter->RevInfoBoardRev = RevInfo[7];
        Adapter->RevInfoChipNum = RevInfo[11];
        CYW_INFO("revinfo: chipnum 0x%lx chiprev %lu boardrev 0x%lx ucode 0x%lx",
                 RevInfo[11], RevInfo[3], RevInfo[7], RevInfo[9]);
    }

    Status = CywDownloadClm(Adapter);
    CywDiagStage(Adapter, CYW_DIAG_CLM_LOADED, Status);
    if (!NT_SUCCESS(Status))
        return Status;

    CywGetStringIovar(Adapter, "ver", Adapter->FwVersion, sizeof(Adapter->FwVersion));
    CywGetStringIovar(Adapter, "clmver", Adapter->ClmVersion, sizeof(Adapter->ClmVersion));
    CYW_INFO("Firmware: %s", Adapter->FwVersion);
    CYW_INFO("CLM: %s", Adapter->ClmVersion);
    CywDiagStage(Adapter, CYW_DIAG_FW_VERSION,
                 Adapter->FwVersion[0] != ANSI_NULL ? STATUS_SUCCESS : STATUS_DEVICE_PROTOCOL_ERROR);
    if (Adapter->FwVersion[0] == ANSI_NULL)
        return STATUS_DEVICE_PROTOCOL_ERROR;

    {
        ULONG Down = 0;

        Status = CywFilCmdSet(Adapter, BRCMF_C_DOWN, &Down, sizeof(Down));
        if (!NT_SUCCESS(Status))
            return Status;
    }

    Status = CywSetupMacAddress(Adapter);
    CywDiagStage(Adapter, CYW_DIAG_MAC_ADDRESS, Status);
    if (!NT_SUCCESS(Status))
        return Status;

    if (Adapter->Config.CountryCode[0] != ANSI_NULL)
    {
        Status = CywSetCountry(Adapter, Adapter->Config.CountryCode, Adapter->Config.CountryRev);
        if (!NT_SUCCESS(Status))
            CYW_ERR("country %s rev %ld rejected 0x%08lx; keeping firmware default",
                    Adapter->Config.CountryCode, Adapter->Config.CountryRev, (ULONG)Status);
    }
    {
        CYW_COUNTRY_LE Cc;

        RtlZeroMemory(&Cc, sizeof(Cc));
        if (NT_SUCCESS(CywFilIovarGet(Adapter, "country", &Cc, sizeof(Cc))))
        {
            Cc.CountryAbbrev[3] = Cc.Ccode[3] = ANSI_NULL;
            CYW_INFO("regulatory: country %s ccode %s rev %ld",
                     Cc.CountryAbbrev, Cc.Ccode, Cc.Rev);
        }
    }

    {
        ULONG GlomVal = 0xFFFFFFFF;

        Status = CywFilIovarSetInt(Adapter, "ampdu_rx", 1);
        if (!NT_SUCCESS(Status))
            CYW_ERR("optional ampdu_rx setup failed 0x%08lx", (ULONG)Status);

        /* brcmf_sdio_bus_preinit: core rev < 12 -> no txglom, else txglomalign */
        if (Adapter->SdioCoreRev != 0 && Adapter->SdioCoreRev < 12)
        {
            (VOID)CywFilIovarSetInt(Adapter, "bus:txglom", 0);
        }
        else
        {
            Status = CywFilIovarSetInt(Adapter, "bus:txglom", 1);
            if (!NT_SUCCESS(Status))
                CYW_ERR("optional txglom setup failed 0x%08lx", (ULONG)Status);
            else if (NT_SUCCESS(CywFilIovarGet(Adapter, "bus:txglom", &GlomVal, sizeof(GlomVal))) &&
                     GlomVal == 1)
            {
                Status = CywFilIovarSetInt(Adapter, "bus:txglomalign", 4);
                if (!NT_SUCCESS(Status))
                    CYW_ERR("optional txglom alignment failed 0x%08lx", (ULONG)Status);
            }
        }
    }

    Status = CywFilIovarSetInt(Adapter, "mpc", Adapter->Config.Mpc);
    if (!NT_SUCCESS(Status))
        CYW_ERR("optional mpc setup failed 0x%08lx", (ULONG)Status);

    if (Adapter->CpuCoreType == CywCpuCoreArmCr4)
    {
        ULONG Bw[2];

        Bw[0] = 2; Bw[1] = 0x3;
        Status = CywFilIovarSet(Adapter, "bw_cap", Bw, sizeof(Bw));
        if (!NT_SUCCESS(Status))
            CYW_ERR("optional 2.4 GHz bandwidth setup failed 0x%08lx", (ULONG)Status);
        Bw[0] = 1; Bw[1] = 0x7;
        Status = CywFilIovarSet(Adapter, "bw_cap", Bw, sizeof(Bw));
        if (!NT_SUCCESS(Status))
            CYW_ERR("optional 5 GHz bandwidth setup failed 0x%08lx", (ULONG)Status);
    }

    {
        ULONG Value = BRCMF_DEFAULT_SCAN_CHANNEL_TIME;

        (VOID)CywFilCmdSet(Adapter, BRCMF_C_SET_SCAN_CHANNEL_TIME, &Value, sizeof(Value));
        Value = BRCMF_DEFAULT_SCAN_UNASSOC_TIME;
        (VOID)CywFilCmdSet(Adapter, BRCMF_C_SET_SCAN_UNASSOC_TIME, &Value, sizeof(Value));
        /* Enable tx beamforming, errors can be ignored (not supported) */
        (VOID)CywFilIovarSetInt(Adapter, "txbf", 1);
    }

    {
        ULONG Infra = 1;
        ULONG Up = 0;

        Status = CywFilCmdSet(Adapter, BRCMF_C_SET_INFRA, &Infra, sizeof(Infra));
        if (!NT_SUCCESS(Status))
            return Status;
        Status = CywFilCmdSet(Adapter, BRCMF_C_UP, &Up, sizeof(Up));
        if (!NT_SUCCESS(Status))
            return Status;
    }

    return CywActivateEvents(Adapter);
}

NTSTATUS
CywChipBringUp(
    _In_ PCYW_ADAPTER Adapter)
{
    NTSTATUS Status;

    if (Adapter == NULL)
        return STATUS_INVALID_PARAMETER;

    Status = CywChipRecognize(Adapter);
    if (!NT_SUCCESS(Status))
        return Status;

    Status = CywChipEnumerateCores(Adapter);
    if (NT_SUCCESS(Status))
        Status = CywChipSetupPmu(Adapter);
    if (NT_SUCCESS(Status))
        Status = CywChipAttachSetup(Adapter);
    if (!NT_SUCCESS(Status))
    {
        CywDiagStage(Adapter, CYW_DIAG_ALP_READY, Status);
        return Status;
    }

    if (Adapter->CpuCoreType == CywCpuCoreArmCm3)
    {
        Status = CywChipSetPassiveCm3(Adapter);
        if (NT_SUCCESS(Status))
            Status = CywChipGetSocramSize(Adapter);
    }
    else if (Adapter->CpuCoreType == CywCpuCoreArmCr4)
    {
        ULONG Cr4Ioctl = 0;

        /* brcmf_chip_disable_arm(CR4): keep only HALT, hold the CPU halted */
        Status = CywBackplaneReadl(Adapter, Adapter->Cr4WrapBase + BCMA_IOCTL, &Cr4Ioctl);
        if (NT_SUCCESS(Status))
        {
            Cr4Ioctl &= ARMCR4_BCMA_IOCTL_CPUHALT;
            Status = CywChipResetCore(Adapter, Adapter->Cr4WrapBase, Cr4Ioctl,
                                      ARMCR4_BCMA_IOCTL_CPUHALT, ARMCR4_BCMA_IOCTL_CPUHALT);
        }
        if (NT_SUCCESS(Status))
            Status = CywChipGetTcmSize(Adapter);
        if (NT_SUCCESS(Status) && Adapter->RamBase == 0)
            Status = STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    else
    {
        Status = STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    CYW_INFO("RAM base 0x%08lx size 0x%08lx (%lu KiB)", Adapter->RamBase, Adapter->RamSize,
             Adapter->RamSize / 1024);
    CywDiagStage(Adapter, CYW_DIAG_ALP_READY, Status);
    if (!NT_SUCCESS(Status))
        return Status;

    Status = CywChipDownloadFirmware(Adapter);
    if (!NT_SUCCESS(Status))
        return Status;

    /* Take ARM out of reset */
    Status = CywChipSetActive(Adapter, Adapter->RstVec);
    if (NT_SUCCESS(Status))
        Status = CywChipStartF2(Adapter);
    CywDiagStage(Adapter, CYW_DIAG_F2_READY, Status);
    if (!NT_SUCCESS(Status))
        return Status;

    return CywChipPreinit(Adapter);
}
