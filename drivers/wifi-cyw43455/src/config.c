/*
 * PROJECT:     CYW43xx Native 802.11 Miniport (Windows port)
 * LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
 * PURPOSE:     Registry configuration (no board or country is hard-coded)
 * COPYRIGHT:   Windows/WDK port 2026, CYW43455 Windows ARM64 port contributors
 *
 * All values live in the adapter's driver key (Ndi\params in cyw43455.inf
 * exposes the user-facing ones in Device Manager -> Advanced):
 *
 *   CountryCode       REG_SZ   ""     ISO 3166 alpha-2 (or Broadcom "XX"/"XZ").
 *                                     Empty = keep NVRAM "ccode"/firmware world
 *                                     default (safe worldwide settings).
 *   CountryRev        DWORD    -1     CLM regulatory revision, -1 = automatic.
 *   MacAddress        REG_SZ   ""     Permanent MAC (12 hex digits); injected as
 *                                     NVRAM "macaddr=" like brcmfmac does for a
 *                                     platform MAC. Use the Pi's real WLAN MAC.
 *   NetworkAddress    REG_SZ   ""     Standard NDIS locally-administered override
 *                                     (current address, set via cur_etheraddr).
 *   BoardType         REG_SZ   ""     Try <fw>.<BoardType>.txt NVRAM first
 *                                     (brcmfmac board_type, e.g.
 *                                     "raspberrypi,5-model-b").
 *   FirmwareDirectory REG_SZ   \SystemRoot\System32\drivers\brcm
 *   FirmwareBaseName  REG_SZ   ""     Override the chip-table basename.
 *   SdioBusWidth      DWORD    0      0 = sdbus default, 1 or 4.
 *   SdioClockKHz      DWORD    0      0 = sdbus default, else e.g. 25000.
 *   SdioRetries       DWORD    2      Retries for register (non-FIFO) access.
 *   InterruptMode     DWORD    2      0 = poll only (10 ms), 1 = F2 sdbus
 *                                     callback, 2 = F1 (transport) + F2.
 *   TransportWaitMs   DWORD    10000  How long to wait for the FN_1 transport.
 *   F2ReadyTimeoutMs  DWORD    3000   brcmfmac BRCMF_WAIT_F2RDY.
 *   ClockTimeoutMs    DWORD    1000   ALP/HT availability wait.
 *   VerifyDownload    DWORD    1      Read back firmware + NVRAM after download.
 *   PowerSave         DWORD    0      BRCMF_C_SET_PM after connect (0 off, 2 fast).
 *   Mpc               DWORD    0      Firmware minimum power consumption.
 *   DiagEnable        DWORD    1      Write Diag* values (see diag.c).
 */

#include "cyw43455.h"

static
NDIS_HANDLE
CywOpenConfig(
    _In_ PCYW_ADAPTER Adapter)
{
    NDIS_CONFIGURATION_OBJECT Object;
    NDIS_HANDLE Config = NULL;

    RtlZeroMemory(&Object, sizeof(Object));
    Object.Header.Type = NDIS_OBJECT_TYPE_CONFIGURATION_OBJECT;
    Object.Header.Revision = NDIS_CONFIGURATION_OBJECT_REVISION_1;
    Object.Header.Size = NDIS_SIZEOF_CONFIGURATION_OBJECT_REVISION_1;
    Object.NdisHandle = Adapter->MiniportAdapterHandle;
    if (NdisOpenConfigurationEx(&Object, &Config) != NDIS_STATUS_SUCCESS)
        return NULL;
    return Config;
}

static
ULONG
CywReadUlong(
    _In_ NDIS_HANDLE Config,
    _In_ PCWSTR Name,
    _In_ ULONG Default,
    _In_ ULONG Min,
    _In_ ULONG Max)
{
    NDIS_STATUS Status;
    NDIS_STRING Keyword;
    PNDIS_CONFIGURATION_PARAMETER Param = NULL;
    ULONG Value = Default;

    RtlInitUnicodeString(&Keyword, Name);
    NdisReadConfiguration(&Status, &Param, Config, &Keyword, NdisParameterInteger);
    if (Status == NDIS_STATUS_SUCCESS && Param != NULL &&
        Param->ParameterType == NdisParameterInteger)
    {
        Value = Param->ParameterData.IntegerData;
        if (Value < Min || Value > Max)
            Value = Default;
    }
    return Value;
}

static
BOOLEAN
CywReadString(
    _In_ NDIS_HANDLE Config,
    _In_ PCWSTR Name,
    _Out_writes_(Chars) PWCHAR Buffer,
    _In_ ULONG Chars)
{
    NDIS_STATUS Status;
    NDIS_STRING Keyword;
    PNDIS_CONFIGURATION_PARAMETER Param = NULL;
    ULONG Length;

    Buffer[0] = UNICODE_NULL;
    RtlInitUnicodeString(&Keyword, Name);
    NdisReadConfiguration(&Status, &Param, Config, &Keyword, NdisParameterString);
    if (Status != NDIS_STATUS_SUCCESS || Param == NULL ||
        Param->ParameterType != NdisParameterString)
    {
        return FALSE;
    }
    Length = Param->ParameterData.StringData.Length / sizeof(WCHAR);
    if (Length == 0 || Length >= Chars)
        return FALSE;
    RtlCopyMemory(Buffer, Param->ParameterData.StringData.Buffer, Length * sizeof(WCHAR));
    Buffer[Length] = UNICODE_NULL;
    return TRUE;
}

static
LONG
CywHexValue(
    _In_ WCHAR c)
{
    if (c >= L'0' && c <= L'9') return c - L'0';
    if (c >= L'a' && c <= L'f') return c - L'a' + 10;
    if (c >= L'A' && c <= L'F') return c - L'A' + 10;
    return -1;
}

/* Accepts "B827EB112233", "b8:27:eb:11:22:33" or "B8-27-EB-11-22-33". */
static
BOOLEAN
CywParseMac(
    _In_z_ PCWSTR Text,
    _Out_writes_(6) PUCHAR Mac)
{
    ULONG Nibbles = 0;
    UCHAR Out[6] = {0};
    ULONG i;

    for (i = 0; Text[i] != UNICODE_NULL; i++)
    {
        LONG v = CywHexValue(Text[i]);
        if (v < 0)
        {
            if (Text[i] == L':' || Text[i] == L'-' || Text[i] == L' ')
                continue;
            return FALSE;
        }
        if (Nibbles >= 12)
            return FALSE;
        Out[Nibbles / 2] = (UCHAR)((Out[Nibbles / 2] << 4) | (UCHAR)v);
        Nibbles++;
    }
    if (Nibbles != 12 || (Out[0] & 1) != 0 ||
        (Out[0] | Out[1] | Out[2] | Out[3] | Out[4] | Out[5]) == 0)
    {
        return FALSE;
    }
    RtlCopyMemory(Mac, Out, 6);
    return TRUE;
}

VOID
CywReadConfiguration(
    _Inout_ PCYW_ADAPTER Adapter)
{
    PCYW_CONFIG Cfg = &Adapter->Config;
    NDIS_HANDLE Config;
    WCHAR Text[64];
    NDIS_STATUS Status;
    PVOID NetAddr = NULL;
    UINT NetAddrLen = 0;

    /* Defaults first: a missing or unreadable key must not stop bring-up. */
    RtlZeroMemory(Cfg, sizeof(*Cfg));
    Cfg->CountryRev = -1;
    RtlCopyMemory(Cfg->FirmwareDirectory, CYW_FW_DEFAULT_DIR, sizeof(CYW_FW_DEFAULT_DIR));
    Cfg->SdioRetries = 2;
    Cfg->InterruptMode = 2;
    Cfg->F1MaxBlocks = 511;
    Cfg->TransportWaitMs = 10000;
    Cfg->F2ReadyTimeoutMs = 3000;
    Cfg->ClockTimeoutMs = 1000;
    Cfg->VerifyDownload = 1;
    Cfg->PowerSave = 0;
    Cfg->Mpc = 0;
    Cfg->DiagEnable = 1;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    Config = CywOpenConfig(Adapter);
    if (Config == NULL)
    {
        CYW_ERR("NdisOpenConfigurationEx failed; using defaults%s", "");
        return;
    }

    if (CywReadString(Config, L"CountryCode", Text, RTL_NUMBER_OF(Text)))
    {
        WCHAR a = Text[0], b = Text[1];

        if (a >= L'a' && a <= L'z') a = (WCHAR)(a - L'a' + L'A');
        if (b >= L'a' && b <= L'z') b = (WCHAR)(b - L'a' + L'A');
        if (Text[2] == UNICODE_NULL &&
            ((a >= L'A' && a <= L'Z') || (a >= L'0' && a <= L'9')) &&
            ((b >= L'A' && b <= L'Z') || (b >= L'0' && b <= L'9')))
        {
            Cfg->CountryCode[0] = (CHAR)a;
            Cfg->CountryCode[1] = (CHAR)b;
            Cfg->CountryCode[2] = ANSI_NULL;
        }
        else
        {
            CYW_ERR("ignoring invalid CountryCode \"%ws\"", Text);
        }
    }
    Cfg->CountryRev = (LONG)CywReadUlong(Config, L"CountryRev", MAXULONG, 0, MAXULONG);

    if (CywReadString(Config, L"MacAddress", Text, RTL_NUMBER_OF(Text)))
    {
        Cfg->HaveMacOverride = CywParseMac(Text, Cfg->MacOverride);
        if (!Cfg->HaveMacOverride)
            CYW_ERR("ignoring invalid MacAddress \"%ws\"", Text);
    }

    NdisReadNetworkAddress(&Status, &NetAddr, &NetAddrLen, Config);
    if (Status == NDIS_STATUS_SUCCESS && NetAddr != NULL && NetAddrLen == 6 &&
        (((PUCHAR)NetAddr)[0] & 1) == 0)
    {
        RtlCopyMemory(Cfg->NetworkAddress, NetAddr, 6);
        Cfg->HaveNetworkAddress = TRUE;
    }

    if (!CywReadString(Config, L"FirmwareDirectory", Cfg->FirmwareDirectory,
                       RTL_NUMBER_OF(Cfg->FirmwareDirectory)))
    {
        RtlCopyMemory(Cfg->FirmwareDirectory, CYW_FW_DEFAULT_DIR, sizeof(CYW_FW_DEFAULT_DIR));
    }
    (VOID)CywReadString(Config, L"FirmwareBaseName", Cfg->FirmwareBase,
                        RTL_NUMBER_OF(Cfg->FirmwareBase));
    (VOID)CywReadString(Config, L"BoardType", Cfg->BoardType, RTL_NUMBER_OF(Cfg->BoardType));

    Cfg->SdioBusWidth = CywReadUlong(Config, L"SdioBusWidth", 0, 0, 4);
    Cfg->SdioClockKHz = CywReadUlong(Config, L"SdioClockKHz", 0, 0, 208000);
    Cfg->SdioRetries = CywReadUlong(Config, L"SdioRetries", 2, 0, 10);
    Cfg->InterruptMode = CywReadUlong(Config, L"InterruptMode", 2, 0, 2);
    Cfg->UseF2Transport = CywReadUlong(Config, L"UseF2Transport", 0, 0, 1);
    /* 2026-11-30: first FN_1 boot timed out on a ~32 KB F1 CMD53 after 8.8 KB of
     * firmware; default to 8 blocks (512 B) per command, tunable 1..511. */
    Cfg->F1MaxBlocks = CywReadUlong(Config, L"F1MaxBlocks", 511, 1, 511);
    Cfg->TransportWaitMs = CywReadUlong(Config, L"TransportWaitMs", 10000, 0, 120000);
    Cfg->F2ReadyTimeoutMs = CywReadUlong(Config, L"F2ReadyTimeoutMs", 3000, 10, 30000);
    Cfg->ClockTimeoutMs = CywReadUlong(Config, L"ClockTimeoutMs", 1000, 10, 30000);
    Cfg->VerifyDownload = CywReadUlong(Config, L"VerifyDownload", 1, 0, 1);
    Cfg->PowerSave = CywReadUlong(Config, L"PowerSave", 0, 0, 2);
    Cfg->Mpc = CywReadUlong(Config, L"Mpc", 0, 0, 1);
    Cfg->DiagEnable = CywReadUlong(Config, L"DiagEnable", 1, 0, 1);

    NdisCloseConfiguration(Config);

    CYW_INFO("config: country \"%s\" rev %ld, mac-override %u, board \"%ws\", fwdir \"%ws\", "
             "width %lu clock %lu retries %lu irq-mode %lu",
             Cfg->CountryCode, Cfg->CountryRev, Cfg->HaveMacOverride, Cfg->BoardType,
             Cfg->FirmwareDirectory, Cfg->SdioBusWidth, Cfg->SdioClockKHz,
             Cfg->SdioRetries, Cfg->InterruptMode);
}

BOOLEAN
CywLoadGeneratedMac(
    _In_ PCYW_ADAPTER Adapter,
    _Out_writes_(6) PUCHAR Mac)
{
    NDIS_HANDLE Config;
    WCHAR Text[32];
    BOOLEAN Found = FALSE;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return FALSE;
    Config = CywOpenConfig(Adapter);
    if (Config == NULL)
        return FALSE;
    if (CywReadString(Config, L"GeneratedMacAddress", Text, RTL_NUMBER_OF(Text)))
        Found = CywParseMac(Text, Mac);
    NdisCloseConfiguration(Config);
    return Found;
}

VOID
CywPersistGeneratedMac(
    _In_ PCYW_ADAPTER Adapter,
    _In_reads_(6) const UCHAR *Mac)
{
    static const WCHAR Hex[] = L"0123456789ABCDEF";
    NDIS_HANDLE Config;
    NDIS_STATUS Status;
    NDIS_STRING Keyword;
    NDIS_CONFIGURATION_PARAMETER Param;
    WCHAR Text[13];
    ULONG i;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    Config = CywOpenConfig(Adapter);
    if (Config == NULL)
        return;
    for (i = 0; i < 6; i++)
    {
        Text[i * 2] = Hex[Mac[i] >> 4];
        Text[i * 2 + 1] = Hex[Mac[i] & 0xF];
    }
    Text[12] = UNICODE_NULL;
    RtlInitUnicodeString(&Keyword, L"GeneratedMacAddress");
    RtlZeroMemory(&Param, sizeof(Param));
    Param.ParameterType = NdisParameterString;
    RtlInitUnicodeString(&Param.ParameterData.StringData, Text);
    NdisWriteConfiguration(&Status, Config, &Keyword, &Param);
    NdisCloseConfiguration(Config);
}
