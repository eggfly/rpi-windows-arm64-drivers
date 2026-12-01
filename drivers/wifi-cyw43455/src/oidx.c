/*
 * PROJECT:     CYW43xx Native 802.11 Miniport (Windows port)
 * LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
 * PURPOSE:     ExtSTA OIDs that Calamity (ReactOS nwifi) never needed but the
 *              Windows Native WiFi stack (nwifi.sys / wlansvc) issues before
 *              it sends OID_DOT11_CONNECT_REQUEST.
 * COPYRIGHT:   Windows/WDK port 2026, CYW43455 Windows ARM64 port contributors
 *
 * Semantics follow windot11.h (WDK 10.0.26100) and the Native 802.11 OID
 * reference. Every capability answered here must agree with what
 * CywSetNative80211Attributes() registered (one PHY, id 0, HT; no
 * multi-domain; the auth/cipher pairs in CywAuthCipherPairs).
 *
 * Seen rejected on Windows 11 26200 before this file existed (2026-11-30):
 *   set  OID_DOT11_POWER_MGMT_REQUEST, OID_DOT11_HIDDEN_NETWORK_ENABLED,
 *        OID_DOT11_EXCLUDE_UNENCRYPTED, OID_DOT11_MULTICAST_LIST
 *   query OID_DOT11_OPERATIONAL_RATE_SET
 * after which wlansvc failed the connection without a CONNECT_REQUEST.
 */

#include "cyw43455.h"

const DOT11_AUTH_CIPHER_PAIR CywAuthCipherPairs[CYW_NUM_AUTH_CIPHER_PAIRS] =
{
    { DOT11_AUTH_ALGO_80211_OPEN, DOT11_CIPHER_ALGO_NONE },
    { DOT11_AUTH_ALGO_RSNA_PSK,   DOT11_CIPHER_ALGO_CCMP },
    { DOT11_AUTH_ALGO_RSNA_PSK,   DOT11_CIPHER_ALGO_TKIP },
    { DOT11_AUTH_ALGO_WPA_PSK,    DOT11_CIPHER_ALGO_CCMP },
    { DOT11_AUTH_ALGO_WPA_PSK,    DOT11_CIPHER_ALGO_TKIP },
};

/* 802.11b/g rates in 500 kbit/s units: the same set the PHY attributes and
 * OID_DOT11_DATA_RATE_MAPPING_TABLE report. */
const UCHAR CywRates[CYW_NUM_RATES] = { 2, 4, 11, 22, 12, 18, 24, 36, 48, 72, 96, 108 };

const NDIS_OID CywExtOids[] =
{
    OID_DOT11_OPERATIONAL_RATE_SET,
    OID_DOT11_SUPPORTED_DATA_RATES_VALUE,
    OID_DOT11_STATION_ID,
    OID_DOT11_RTS_THRESHOLD,
    OID_DOT11_FRAGMENTATION_THRESHOLD,
    OID_DOT11_POWER_MGMT_REQUEST,
    OID_DOT11_EXCLUDED_MAC_ADDRESS_LIST,
    OID_DOT11_PMKID_LIST,
    OID_DOT11_EXCLUDE_UNENCRYPTED,
    OID_DOT11_PRIVACY_EXEMPTION_LIST,
    OID_DOT11_SUPPORTED_UNICAST_ALGORITHM_PAIR,
    OID_DOT11_SUPPORTED_MULTICAST_ALGORITHM_PAIR,
    OID_DOT11_ENUM_ASSOCIATION_INFO,
    OID_DOT11_UNICAST_USE_GROUP_ENABLED,
    OID_DOT11_DESIRED_PHY_LIST,
    OID_DOT11_MEDIA_STREAMING_ENABLED,
    OID_DOT11_UNREACHABLE_DETECTION_THRESHOLD,
    OID_DOT11_ACTIVE_PHY_LIST,
    OID_DOT11_EXTSTA_CAPABILITY,
    OID_DOT11_SUPPORTED_COUNTRY_OR_REGION_STRING,
    OID_DOT11_PORT_STATE_NOTIFICATION,
    OID_DOT11_IBSS_PARAMS,
    OID_DOT11_SAFE_MODE_ENABLED,
    OID_DOT11_HIDDEN_NETWORK_ENABLED,
    OID_DOT11_ASSOCIATION_PARAMS,
    OID_DOT11_SAFE_MODE_HT_ENABLED,
    OID_DOT11_MULTICAST_LIST,
    OID_DOT11_MAXIMUM_LIST_SIZE,
    OID_802_3_PERMANENT_ADDRESS,
    OID_802_3_CURRENT_ADDRESS,
    OID_802_3_MULTICAST_LIST,
    OID_802_3_MAXIMUM_LIST_SIZE,
};

const ULONG CywExtOidCount = RTL_NUMBER_OF(CywExtOids);

#define CYW_MCAST_MAX 32
C_ASSERT(CYW_MCAST_MAX == RTL_NUMBER_OF(((PCYW_ADAPTER)0)->McastList));

static
NDIS_STATUS
CywXQuery(
    _In_ PNDIS_OID_REQUEST Request,
    _In_reads_bytes_(Length) const VOID *Data,
    _In_ ULONG Length)
{
    if (Request->DATA.QUERY_INFORMATION.InformationBufferLength < Length)
    {
        Request->DATA.QUERY_INFORMATION.BytesNeeded = Length;
        return NDIS_STATUS_BUFFER_TOO_SHORT;
    }
    RtlCopyMemory(Request->DATA.QUERY_INFORMATION.InformationBuffer, Data, Length);
    Request->DATA.QUERY_INFORMATION.BytesWritten = Length;
    return NDIS_STATUS_SUCCESS;
}

static
VOID
CywXHeader(
    _Out_ PNDIS_OBJECT_HEADER Header,
    _In_ UCHAR Revision,
    _In_ USHORT Size)
{
    Header->Type = NDIS_OBJECT_TYPE_DEFAULT;
    Header->Revision = Revision;
    Header->Size = Size;
}

/* An empty "list" object: header + uNumOfEntries + uTotalNumOfEntries. All
 * the DOT11_*_LIST types share that prefix. */
static
NDIS_STATUS
CywXQueryEmptyList(
    _In_ PNDIS_OID_REQUEST Request,
    _In_ UCHAR Revision,
    _In_ USHORT FullSize)
{
    struct
    {
        NDIS_OBJECT_HEADER Header;
        ULONG uNumOfEntries;
        ULONG uTotalNumOfEntries;
    } List;

    RtlZeroMemory(&List, sizeof(List));
    CywXHeader(&List.Header, Revision, FullSize);
    return CywXQuery(Request, &List, sizeof(List));
}

static
NDIS_STATUS
CywXQueryPhyIdList(
    _In_ PNDIS_OID_REQUEST Request,
    _In_ ULONG PhyId)
{
    DOT11_PHY_ID_LIST List;

    RtlZeroMemory(&List, sizeof(List));
    CywXHeader(&List.Header, DOT11_PHY_ID_LIST_REVISION_1, sizeof(DOT11_PHY_ID_LIST));
    List.uNumOfEntries = 1;
    List.uTotalNumOfEntries = 1;
    List.dot11PhyId[0] = PhyId;
    return CywXQuery(Request, &List, sizeof(List));
}

static
NDIS_STATUS
CywXQueryPairs(
    _In_ PNDIS_OID_REQUEST Request)
{
    ULONG Size = FIELD_OFFSET(DOT11_AUTH_CIPHER_PAIR_LIST, AuthCipherPairs) +
                 sizeof(CywAuthCipherPairs);
    PDOT11_AUTH_CIPHER_PAIR_LIST List;

    if (Request->DATA.QUERY_INFORMATION.InformationBufferLength < Size)
    {
        Request->DATA.QUERY_INFORMATION.BytesNeeded = Size;
        return NDIS_STATUS_BUFFER_TOO_SHORT;
    }
    List = (PDOT11_AUTH_CIPHER_PAIR_LIST)Request->DATA.QUERY_INFORMATION.InformationBuffer;
    RtlZeroMemory(List, Size);
    CywXHeader(&List->Header, DOT11_AUTH_CIPHER_PAIR_LIST_REVISION_1,
               sizeof(DOT11_AUTH_CIPHER_PAIR_LIST));
    List->uNumOfEntries = CYW_NUM_AUTH_CIPHER_PAIRS;
    List->uTotalNumOfEntries = CYW_NUM_AUTH_CIPHER_PAIRS;
    RtlCopyMemory(List->AuthCipherPairs, CywAuthCipherPairs, sizeof(CywAuthCipherPairs));
    Request->DATA.QUERY_INFORMATION.BytesWritten = Size;
    return NDIS_STATUS_SUCCESS;
}

static
NDIS_STATUS
CywXQueryAssociationInfo(
    _In_ PCYW_ADAPTER Adapter,
    _In_ PNDIS_OID_REQUEST Request)
{
    DOT11_ASSOCIATION_INFO_LIST List;
    BOOLEAN Up;
    ULONG Size;
    ULONG i;

    RtlZeroMemory(&List, sizeof(List));
    CywXHeader(&List.Header, DOT11_ASSOCIATION_INFO_LIST_REVISION_1,
               sizeof(DOT11_ASSOCIATION_INFO_LIST));

    NdisAcquireSpinLock(&Adapter->Lock);
    Up = Adapter->Associated;
    if (Up)
    {
        PDOT11_ASSOCIATION_INFO_EX Info = &List.dot11AssocInfo[0];

        RtlCopyMemory(Info->PeerMacAddress, Adapter->ConnectedBssid, CYW_ADDRESS_LENGTH);
        RtlCopyMemory(Info->BSSID, Adapter->ConnectedBssid, CYW_ADDRESS_LENGTH);
        for (i = 0; i < Adapter->BssCount; i++)
        {
            if (RtlEqualMemory(Adapter->Bss[i].Bssid, Adapter->ConnectedBssid,
                               CYW_ADDRESS_LENGTH))
            {
                Info->usCapabilityInformation = Adapter->Bss[i].CapabilityInformation;
                break;
            }
        }
        Info->usListenInterval = 10;
        for (i = 0; i < CYW_NUM_RATES; i++)
            Info->ucPeerSupportedRates[i] = CywRates[i];
        Info->usAssociationID = 1;
        Info->dot11AssociationState = dot11_assoc_state_auth_assoc;
        Info->dot11PowerMode = dot11_power_mode_active;
        Info->ullNumOfTxPacketSuccesses =
            (ULONGLONG)InterlockedCompareExchange64(&Adapter->TxOkCount, 0, 0);
        Info->ullNumOfRxPacketSuccesses =
            (ULONGLONG)InterlockedCompareExchange64(&Adapter->RxOkCount, 0, 0);
        List.uNumOfEntries = 1;
        List.uTotalNumOfEntries = 1;
    }
    NdisReleaseSpinLock(&Adapter->Lock);

    Size = Up ? sizeof(List) : FIELD_OFFSET(DOT11_ASSOCIATION_INFO_LIST, dot11AssocInfo);
    return CywXQuery(Request, &List, Size);
}

BOOLEAN
CywOidExtQuery(
    _In_ PCYW_ADAPTER Adapter,
    _In_ PNDIS_OID_REQUEST Request,
    _Out_ PNDIS_STATUS Status)
{
    NDIS_OID Oid = Request->DATA.QUERY_INFORMATION.Oid;
    ULONG Value;
    BOOLEAN Flag;

    switch (Oid)
    {
        case OID_DOT11_OPERATIONAL_RATE_SET:
        {
            DOT11_RATE_SET Set;
            RtlZeroMemory(&Set, sizeof(Set));
            Set.uRateSetLength = CYW_NUM_RATES;
            RtlCopyMemory(Set.ucRateSet, CywRates, CYW_NUM_RATES);
            *Status = CywXQuery(Request, &Set, sizeof(Set));
            return TRUE;
        }
        case OID_DOT11_SUPPORTED_DATA_RATES_VALUE:
        {
            DOT11_SUPPORTED_DATA_RATES_VALUE_V2 Rates;
            RtlZeroMemory(&Rates, sizeof(Rates));
            RtlCopyMemory(Rates.ucSupportedTxDataRatesValue, CywRates, CYW_NUM_RATES);
            RtlCopyMemory(Rates.ucSupportedRxDataRatesValue, CywRates, CYW_NUM_RATES);
            *Status = CywXQuery(Request, &Rates, sizeof(Rates));
            return TRUE;
        }
        case OID_DOT11_STATION_ID:
        case OID_802_3_CURRENT_ADDRESS:
            *Status = CywXQuery(Request, Adapter->CurrentAddress, CYW_ADDRESS_LENGTH);
            return TRUE;
        case OID_802_3_PERMANENT_ADDRESS:
            *Status = CywXQuery(Request, Adapter->PermanentAddress, CYW_ADDRESS_LENGTH);
            return TRUE;
        case OID_DOT11_MULTICAST_LIST:
        case OID_802_3_MULTICAST_LIST:
        {
            UCHAR List[CYW_MCAST_MAX][CYW_ADDRESS_LENGTH];
            ULONG Count;
            NdisAcquireSpinLock(&Adapter->Lock);
            Count = min(Adapter->McastCount, (ULONG)CYW_MCAST_MAX);
            RtlCopyMemory(List, Adapter->McastList, Count * CYW_ADDRESS_LENGTH);
            NdisReleaseSpinLock(&Adapter->Lock);
            *Status = CywXQuery(Request, List, Count * CYW_ADDRESS_LENGTH);
            return TRUE;
        }
        case OID_DOT11_MAXIMUM_LIST_SIZE:
        case OID_802_3_MAXIMUM_LIST_SIZE:
            Value = CYW_MCAST_MAX;
            *Status = CywXQuery(Request, &Value, sizeof(Value));
            return TRUE;
        case OID_DOT11_RTS_THRESHOLD:
            Value = Adapter->RtsThreshold;
            *Status = CywXQuery(Request, &Value, sizeof(Value));
            return TRUE;
        case OID_DOT11_FRAGMENTATION_THRESHOLD:
            Value = Adapter->FragThreshold;
            *Status = CywXQuery(Request, &Value, sizeof(Value));
            return TRUE;
        case OID_DOT11_POWER_MGMT_REQUEST:
            Value = Adapter->PowerSavingLevel;
            *Status = CywXQuery(Request, &Value, sizeof(Value));
            return TRUE;
        case OID_DOT11_UNREACHABLE_DETECTION_THRESHOLD:
            Value = Adapter->UnreachableThreshold;
            *Status = CywXQuery(Request, &Value, sizeof(Value));
            return TRUE;
        case OID_DOT11_EXCLUDE_UNENCRYPTED:
            Flag = Adapter->ExcludeUnencrypted;
            *Status = CywXQuery(Request, &Flag, sizeof(Flag));
            return TRUE;
        case OID_DOT11_HIDDEN_NETWORK_ENABLED:
            Flag = Adapter->HiddenNetworkEnabled;
            *Status = CywXQuery(Request, &Flag, sizeof(Flag));
            return TRUE;
        case OID_DOT11_MEDIA_STREAMING_ENABLED:
            Flag = Adapter->MediaStreamingEnabled;
            *Status = CywXQuery(Request, &Flag, sizeof(Flag));
            return TRUE;
        case OID_DOT11_UNICAST_USE_GROUP_ENABLED:
            Flag = Adapter->UnicastUseGroupEnabled;
            *Status = CywXQuery(Request, &Flag, sizeof(Flag));
            return TRUE;
        case OID_DOT11_SAFE_MODE_ENABLED:
            Flag = Adapter->SafeModeEnabled;
            *Status = CywXQuery(Request, &Flag, sizeof(Flag));
            return TRUE;
        case OID_DOT11_SAFE_MODE_HT_ENABLED:
            Flag = FALSE;
            *Status = CywXQuery(Request, &Flag, sizeof(Flag));
            return TRUE;
        case OID_DOT11_EXCLUDED_MAC_ADDRESS_LIST:
            *Status = CywXQueryEmptyList(Request, DOT11_MAC_ADDRESS_LIST_REVISION_1,
                                         sizeof(DOT11_MAC_ADDRESS_LIST));
            return TRUE;
        case OID_DOT11_PRIVACY_EXEMPTION_LIST:
            *Status = CywXQueryEmptyList(Request, DOT11_PRIVACY_EXEMPTION_LIST_REVISION_1,
                                         sizeof(DOT11_PRIVACY_EXEMPTION_LIST));
            return TRUE;
        case OID_DOT11_PMKID_LIST:
            *Status = CywXQueryEmptyList(Request, DOT11_PMKID_LIST_REVISION_1,
                                         sizeof(DOT11_PMKID_LIST));
            return TRUE;
        case OID_DOT11_SUPPORTED_COUNTRY_OR_REGION_STRING:
            /* MultiDomainCapabilityImplemented is FALSE: no strings. */
            *Status = CywXQueryEmptyList(Request, DOT11_COUNTRY_OR_REGION_STRING_LIST_REVISION_1,
                                         sizeof(DOT11_COUNTRY_OR_REGION_STRING_LIST));
            return TRUE;
        case OID_DOT11_SUPPORTED_UNICAST_ALGORITHM_PAIR:
        case OID_DOT11_SUPPORTED_MULTICAST_ALGORITHM_PAIR:
            *Status = CywXQueryPairs(Request);
            return TRUE;
        case OID_DOT11_ENUM_ASSOCIATION_INFO:
            *Status = CywXQueryAssociationInfo(Adapter, Request);
            return TRUE;
        case OID_DOT11_DESIRED_PHY_LIST:
            *Status = CywXQueryPhyIdList(Request, DOT11_PHY_ID_ANY);
            return TRUE;
        case OID_DOT11_ACTIVE_PHY_LIST:
            /* the only PHY (id 0) is active whenever the radio is on */
            *Status = CywXQueryPhyIdList(Request, 0);
            return TRUE;
        case OID_DOT11_EXTSTA_CAPABILITY:
        {
            DOT11_EXTSTA_CAPABILITY Cap;
            RtlZeroMemory(&Cap, sizeof(Cap));
            CywXHeader(&Cap.Header, DOT11_EXTSTA_CAPABILITY_REVISION_1,
                       sizeof(DOT11_EXTSTA_CAPABILITY));
            Cap.uScanSSIDListSize = CYW_EXTSTA_SCAN_SSID_LIST;
            Cap.uDesiredBSSIDListSize = CYW_EXTSTA_DESIRED_BSSID_LIST;
            Cap.uDesiredSSIDListSize = CYW_EXTSTA_DESIRED_SSID_LIST;
            Cap.uExcludedMacAddressListSize = CYW_EXTSTA_EXCLUDED_MAC_LIST;
            Cap.uPrivacyExemptionListSize = CYW_EXTSTA_PRIVACY_EXEMPTION_LIST;
            Cap.uKeyMappingTableSize = CYW_EXTSTA_KEY_MAPPING_TABLE;
            Cap.uDefaultKeyTableSize = CYW_EXTSTA_DEFAULT_KEY_TABLE;
            Cap.uWEPKeyValueMaxLength = CYW_EXTSTA_WEP_KEY_MAX;
            Cap.uPMKIDCacheSize = CYW_EXTSTA_PMKID_CACHE;
            Cap.uMaxNumPerSTADefaultKeyTables = CYW_EXTSTA_PER_STA_KEY_TABLES;
            *Status = CywXQuery(Request, &Cap, sizeof(Cap));
            return TRUE;
        }
        default:
            return FALSE;
    }
}

/* Minimal validation of a DOT11 "list" set buffer (header + 2 counts). */
static
NDIS_STATUS
CywXSetList(
    _In_ PNDIS_OID_REQUEST Request,
    _In_ UCHAR Revision,
    _In_ ULONG EntrySize,
    _In_ ULONG MaxEntries)
{
    struct
    {
        NDIS_OBJECT_HEADER Header;
        ULONG uNumOfEntries;
        ULONG uTotalNumOfEntries;
    } *List = Request->DATA.SET_INFORMATION.InformationBuffer;
    ULONG Length = Request->DATA.SET_INFORMATION.InformationBufferLength;
    ULONG Prefix = sizeof(*List);

    if (Length < Prefix)
    {
        Request->DATA.SET_INFORMATION.BytesNeeded = Prefix;
        return NDIS_STATUS_INVALID_LENGTH;
    }
    if (List->Header.Type != NDIS_OBJECT_TYPE_DEFAULT ||
        List->Header.Revision != Revision ||
        List->uNumOfEntries > MaxEntries)
    {
        return NDIS_STATUS_INVALID_DATA;
    }
    if (List->uNumOfEntries != 0 &&
        Length - Prefix < List->uNumOfEntries * EntrySize)
    {
        Request->DATA.SET_INFORMATION.BytesNeeded = Prefix + List->uNumOfEntries * EntrySize;
        return NDIS_STATUS_INVALID_LENGTH;
    }
    Request->DATA.SET_INFORMATION.BytesRead = Length;
    return NDIS_STATUS_SUCCESS;
}

static
NDIS_STATUS
CywXSetBoolean(
    _In_ PNDIS_OID_REQUEST Request,
    _Out_ PBOOLEAN Dest)
{
    if (Request->DATA.SET_INFORMATION.InformationBufferLength < sizeof(BOOLEAN))
    {
        Request->DATA.SET_INFORMATION.BytesNeeded = sizeof(BOOLEAN);
        return NDIS_STATUS_INVALID_LENGTH;
    }
    *Dest = *(PBOOLEAN)Request->DATA.SET_INFORMATION.InformationBuffer ? TRUE : FALSE;
    Request->DATA.SET_INFORMATION.BytesRead = sizeof(BOOLEAN);
    return NDIS_STATUS_SUCCESS;
}

static
NDIS_STATUS
CywXSetUlong(
    _In_ PNDIS_OID_REQUEST Request,
    _Out_ PULONG Dest)
{
    if (Request->DATA.SET_INFORMATION.InformationBufferLength < sizeof(ULONG))
    {
        Request->DATA.SET_INFORMATION.BytesNeeded = sizeof(ULONG);
        return NDIS_STATUS_INVALID_LENGTH;
    }
    *Dest = *(PULONG)Request->DATA.SET_INFORMATION.InformationBuffer;
    Request->DATA.SET_INFORMATION.BytesRead = sizeof(ULONG);
    return NDIS_STATUS_SUCCESS;
}

BOOLEAN
CywOidExtSet(
    _In_ PCYW_ADAPTER Adapter,
    _In_ PNDIS_OID_REQUEST Request,
    _Out_ PNDIS_STATUS Status)
{
    NDIS_OID Oid = Request->DATA.SET_INFORMATION.Oid;
    PVOID Buffer = Request->DATA.SET_INFORMATION.InformationBuffer;
    ULONG Length = Request->DATA.SET_INFORMATION.InformationBufferLength;
    ULONG Value;
    BOOLEAN Flag;

    switch (Oid)
    {
        case OID_DOT11_POWER_MGMT_REQUEST:
            /* Recorded only. The firmware PM mode is the registry PowerSave
             * value applied at connect (PM_OFF by default, most robust on
             * SDIO); Windows' level is a hint. */
            *Status = CywXSetUlong(Request, &Value);
            if (*Status == NDIS_STATUS_SUCCESS)
            {
                if (Value > DOT11_POWER_SAVING_MAXIMUM_LEVEL)
                    *Status = NDIS_STATUS_INVALID_DATA;
                else
                    Adapter->PowerSavingLevel = Value;
            }
            return TRUE;
        case OID_DOT11_UNREACHABLE_DETECTION_THRESHOLD:
            *Status = CywXSetUlong(Request, &Adapter->UnreachableThreshold);
            return TRUE;
        case OID_DOT11_RTS_THRESHOLD:
            *Status = CywXSetUlong(Request, &Value);
            if (*Status == NDIS_STATUS_SUCCESS)
            {
                if (Value > 2347)
                    *Status = NDIS_STATUS_INVALID_DATA;
                else
                    Adapter->RtsThreshold = Value;
            }
            return TRUE;
        case OID_DOT11_FRAGMENTATION_THRESHOLD:
            *Status = CywXSetUlong(Request, &Value);
            if (*Status == NDIS_STATUS_SUCCESS)
            {
                if (Value < 256 || Value > 2346)
                    *Status = NDIS_STATUS_INVALID_DATA;
                else
                    Adapter->FragThreshold = Value;
            }
            return TRUE;
        case OID_DOT11_EXCLUDE_UNENCRYPTED:
            *Status = CywXSetBoolean(Request, &Adapter->ExcludeUnencrypted);
            return TRUE;
        case OID_DOT11_HIDDEN_NETWORK_ENABLED:
            /* The firmware join probes for the SSID directly, so hidden
             * networks need nothing extra; record the flag. */
            *Status = CywXSetBoolean(Request, &Adapter->HiddenNetworkEnabled);
            return TRUE;
        case OID_DOT11_MEDIA_STREAMING_ENABLED:
            *Status = CywXSetBoolean(Request, &Adapter->MediaStreamingEnabled);
            return TRUE;
        case OID_DOT11_UNICAST_USE_GROUP_ENABLED:
            *Status = CywXSetBoolean(Request, &Adapter->UnicastUseGroupEnabled);
            return TRUE;
        case OID_DOT11_SAFE_MODE_ENABLED:
        case OID_DOT11_SAFE_MODE_HT_ENABLED:
            /* bSafeModeImplemented = FALSE in the ExtSTA attributes */
            *Status = CywXSetBoolean(Request, &Flag);
            if (*Status == NDIS_STATUS_SUCCESS && Flag)
                *Status = NDIS_STATUS_INVALID_DATA;
            else if (*Status == NDIS_STATUS_SUCCESS && Oid == OID_DOT11_SAFE_MODE_ENABLED)
                Adapter->SafeModeEnabled = FALSE;
            return TRUE;
        case OID_DOT11_EXCLUDED_MAC_ADDRESS_LIST:
            *Status = CywXSetList(Request, DOT11_MAC_ADDRESS_LIST_REVISION_1,
                                  sizeof(DOT11_MAC_ADDRESS), CYW_EXTSTA_EXCLUDED_MAC_LIST);
            return TRUE;
        case OID_DOT11_PRIVACY_EXEMPTION_LIST:
            *Status = CywXSetList(Request, DOT11_PRIVACY_EXEMPTION_LIST_REVISION_1,
                                  sizeof(DOT11_PRIVACY_EXEMPTION), CYW_EXTSTA_PRIVACY_EXEMPTION_LIST);
            return TRUE;
        case OID_DOT11_PMKID_LIST:
            *Status = CywXSetList(Request, DOT11_PMKID_LIST_REVISION_1,
                                  sizeof(DOT11_PMKID_ENTRY), CYW_EXTSTA_PMKID_CACHE);
            return TRUE;
        case OID_DOT11_DESIRED_PHY_LIST:
        {
            PDOT11_PHY_ID_LIST List = (PDOT11_PHY_ID_LIST)Buffer;
            ULONG i;

            *Status = CywXSetList(Request, DOT11_PHY_ID_LIST_REVISION_1, sizeof(ULONG), 64);
            if (*Status != NDIS_STATUS_SUCCESS)
                return TRUE;
            if (List->uNumOfEntries == 0)
            {
                *Status = NDIS_STATUS_INVALID_DATA;
                return TRUE;
            }
            for (i = 0; i < List->uNumOfEntries; i++)
            {
                if (List->dot11PhyId[i] == DOT11_PHY_ID_ANY || List->dot11PhyId[i] == 0)
                    return TRUE;
            }
            *Status = NDIS_STATUS_INVALID_DATA;
            return TRUE;
        }
        case OID_DOT11_MULTICAST_LIST:
        case OID_802_3_MULTICAST_LIST:
            if (Length % CYW_ADDRESS_LENGTH != 0)
            {
                *Status = NDIS_STATUS_INVALID_LENGTH;
                return TRUE;
            }
            if (Length / CYW_ADDRESS_LENGTH > CYW_MCAST_MAX)
            {
                *Status = NDIS_STATUS_MULTICAST_FULL;
                return TRUE;
            }
            /* Kept for queries; the firmware forwards multicast with the
             * default "allmulti"/mcast filter, programming mcast_list is a
             * later step. */
            NdisAcquireSpinLock(&Adapter->Lock);
            Adapter->McastCount = Length / CYW_ADDRESS_LENGTH;
            if (Length != 0)
                RtlCopyMemory(Adapter->McastList, Buffer, Length);
            NdisReleaseSpinLock(&Adapter->Lock);
            Request->DATA.SET_INFORMATION.BytesRead = Length;
            *Status = NDIS_STATUS_SUCCESS;
            return TRUE;
        case OID_DOT11_PORT_STATE_NOTIFICATION:
        {
            PDOT11_PORT_STATE_NOTIFICATION Port = (PDOT11_PORT_STATE_NOTIFICATION)Buffer;

            if (Length < sizeof(DOT11_PORT_STATE_NOTIFICATION))
            {
                Request->DATA.SET_INFORMATION.BytesNeeded = sizeof(DOT11_PORT_STATE_NOTIFICATION);
                *Status = NDIS_STATUS_INVALID_LENGTH;
                return TRUE;
            }
            NdisAcquireSpinLock(&Adapter->Lock);
            if (RtlEqualMemory(Port->PeerMac, Adapter->ConnectedBssid, CYW_ADDRESS_LENGTH))
                Adapter->PortAuthorized = Port->bOpen ? TRUE : FALSE;
            NdisReleaseSpinLock(&Adapter->Lock);
            CywDiagValue(L"DiagPortOpen", Port->bOpen ? 1 : 0);
            Request->DATA.SET_INFORMATION.BytesRead = Length;
            *Status = NDIS_STATUS_SUCCESS;
            return TRUE;
        }
        case OID_DOT11_ASSOCIATION_PARAMS:
        {
            PDOT11_ASSOCIATION_PARAMS Params = (PDOT11_ASSOCIATION_PARAMS)Buffer;
            ULONG IeLen;

            if (Length < sizeof(DOT11_ASSOCIATION_PARAMS))
            {
                Request->DATA.SET_INFORMATION.BytesNeeded = sizeof(DOT11_ASSOCIATION_PARAMS);
                *Status = NDIS_STATUS_INVALID_LENGTH;
                return TRUE;
            }
            IeLen = Params->uAssocRequestIEsLength;
            if (Params->Header.Type != NDIS_OBJECT_TYPE_DEFAULT ||
                (IeLen != 0 && (Params->uAssocRequestIEsOffset > Length ||
                                IeLen > Length - Params->uAssocRequestIEsOffset)))
            {
                *Status = NDIS_STATUS_INVALID_DATA;
                return TRUE;
            }
            if (IeLen > sizeof(Adapter->AssocReqIes))
                IeLen = 0;      /* keep none rather than a truncated IE */
            NdisAcquireSpinLock(&Adapter->Lock);
            Adapter->AssocReqIeLength = IeLen;
            if (IeLen != 0)
                RtlCopyMemory(Adapter->AssocReqIes,
                              (PUCHAR)Buffer + Params->uAssocRequestIEsOffset, IeLen);
            NdisReleaseSpinLock(&Adapter->Lock);
            CywDiagValue(L"DiagAssocParamsIeLen", Params->uAssocRequestIEsLength);
            Request->DATA.SET_INFORMATION.BytesRead = Length;
            *Status = NDIS_STATUS_SUCCESS;
            return TRUE;
        }
        case OID_DOT11_IBSS_PARAMS:
            /* infrastructure only (DESIRED_BSS_TYPE rejects independent);
             * the parameters are accepted and unused */
            if (Length < sizeof(DOT11_IBSS_PARAMS))
            {
                Request->DATA.SET_INFORMATION.BytesNeeded = sizeof(DOT11_IBSS_PARAMS);
                *Status = NDIS_STATUS_INVALID_LENGTH;
                return TRUE;
            }
            Request->DATA.SET_INFORMATION.BytesRead = Length;
            *Status = NDIS_STATUS_SUCCESS;
            return TRUE;
        default:
            return FALSE;
    }
}
