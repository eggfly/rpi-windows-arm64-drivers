# Design notes

This is the part of the project most worth reading if you are writing an SDIO
Wi-Fi driver for Windows on ARM, or porting this one to another board. Every
statement here was observed on hardware (CM5 Lite + CM5 IO Board, Windows 11
26200, rpi5-uefi v0.3-8 with the patch in [`uefi/`](../../../uefi/README.md) at the repository root) unless marked
otherwise.

## 1. Overview

```
 wlansvc / nwifi.sys (Windows supplicant, 4-way handshake)
        |  Native 802.11 ExtSTA OIDs, 802.11 data frames
 cyw43455.sys   NDIS 6.30 miniport             <- binds SD\VID_02D0&PID_4345&FN_1
   oid.c / oidx.c   Native 802.11 OID handling
   fwil.c           BCDC/SDPCM control channel, iovars, escan, events, bus thread
   chip.c           chip id, EROM, PMU/SR/KSO, firmware/NVRAM/CLM download, F2 start
   sdio.c           CMD52/CMD53, backplane window, RAM read/write
   cywsdcmd.h       builds SDRF_DEVICE_COMMAND requests for Microsoft sdbus
        |  SDBUS_INTERFACE_STANDARD (one per PDO)
 sdbus.sys (Microsoft inbox SD bus driver)    <- ACPI\BRCM5D12\1, the SDIO2 host
        |
 CYW43455 (SDIO 3.0, 4-bit, 1.8 V, DDR50 / 50 MHz)
```

The code base is CalamityNT/Calamity's ReactOS driver (see [NOTICE](../NOTICE.md)),
moved onto the real WDK and Microsoft's sdbus semantics, and completed
against Linux `brcmfmac` (section 7).

## 2. How the three SDIO functions are bound

Microsoft `sdbus.sys` enumerates each SDIO function of the card as its own
PDO:

| PDO | Function | Driver | INF |
|---|---|---|---|
| `SD\VID_02D0&PID_4345&FN_1` | F1, backplane | **`cyw43455.sys`** (Net class, NDIS miniport) | `cyw43455.inf` |
| `SD\VID_02D0&PID_4345&FN_2` | F2, WLAN data FIFO | **none** (must stay without a driver) | - |
| `SD\VID_02D0&PID_4345&FN_3` | F3, Bluetooth-over-SDIO (unused, Pi BT is on UART) | null driver (`machine.inf` `NO_DRV`) | `cyw43455null.inf` |

(Alternate PIDs `A9BF` = 43455, `A9A6` = 43430, `BD3D` = 43439 are in the
INFs as well; only `4345` has been tested.)

### Why only FN_1 has a driver

* The miniport opens the `SDBUS_INTERFACE_STANDARD` of **its own PDO (FN_1)**
  with `SDIO_FLAG_DO_NOT_MANAGE_IO_ENABLE` and builds CMD52/CMD53 arguments
  itself (`cywsdcmd.h`). The function number is a field of the command
  argument, and Microsoft sdbus forwards CMD52/CMD53 for F0, F1 **and F2**
  issued on the FN_1 interface. So one driver can do the whole brcmfmac
  sequence in the same order as Linux.
* F2 is accessed with **byte-mode CMD53 in chunks of at most 512 bytes**
  (block mode on F2 through the FN_1 interface was not used, because the
  block length is a per-PDO property in sdbus). The F2 block size register
  (FBR2, F0 `0x210/0x211`) is written directly with CMD52.
* **FN_2 must not get any driver, not even a null driver.** When sdbus starts
  a function PDO it programs the FBR block size, sets that function's bit in
  IOEx (CCCR `0x02`) and polls IORdy (CCCR `0x03`) - observed in the SDBus
  ETW trace as one CMD52 every 16 ms for about 6000 iterations (~96 s). F2 only
  becomes ready after the firmware has been downloaded over F1 and is running,
  so the START fails, and a failed START triggers the card re-initialisation
  described in section 3. Calamity sets `SDIO_FLAG_DO_NOT_MANAGE_IO_ENABLE`
  only when the driver opens the interface, which is too late for the PDO
  START done by Microsoft's sdbus (Calamity only ran on ReactOS's own sdbus).
* FN_3 gets a null driver only so Device Manager does not show a failed
  device; F3 has no ready-polling problem.

An earlier two-driver design (a helper transport driver `cyw43455sdio.sys`
bound to FN_2 next to the miniport) was removed from this repository: with
Microsoft sdbus *any* driver on FN_2 makes sdbus enable F2 at PDO start and
wait for IORdy, which can only succeed after the firmware download, and the
failed start makes the whole chip disappear until a cold boot. The rule is
therefore: miniport on FN_1, null driver on FN_3, **nothing on FN_2**. The
miniport still reports the function it is bound to (`SDP_FUNCTION_NUMBER`,
`DiagLocalFunction` / `DiagSvcLocalFn`; 1 is the only supported value).

## 3. The card re-initialisation trap (WL_REG_ON)

This is the most important platform constraint.

* After enumeration the CYW43455 is in 1.8 V UHS signalling (sdbus sends
  CMD11).
* If **any** SDIO function's START fails, or a started function is
  restarted / its driver replaced while it is running, sdbus re-initialises
  the whole card from scratch at 3.3 V: CMD0, CMD8, CMD5, ... All of them fail
  (`Error in bus transfer` in the SDBus ETW trace), because the chip is still
  in 1.8 V mode and nobody power-cycled it.
* On Linux, every card (re)initialisation is preceded by a power cycle through
  the `wl-on-regulator` (GPIO28, WL_REG_ON): low, then high, then a ~156 ms
  startup delay, then CMD0/CMD5/CMD11 (see [LINUX_REFERENCE.md](LINUX_REFERENCE.md) §5).
* On Windows with rpi5-uefi nothing drives WL_REG_ON low: the board driver
  treats WL_ON as always-on. The chip therefore **vanishes until the next cold
  boot** (power removed). Bluetooth, on the same die but over UART, keeps
  working, which proves the chip itself is fine.

Consequences for users and developers:

1. Never install a driver on FN_2 (section 2).
2. Avoid `pnputil /restart-device` / disable / enable on a running FN_1. Since
   v1.0.2.2, `pnputil /add-driver ... /install` over the running miniport has
   worked without losing the chip, but it is not guaranteed.
3. If the SD functions show as not present (phantom) after an experiment,
   remove power from the board; a warm reboot may not be enough.
4. A proper fix is a WL_REG_ON power cycle before sdbus re-initialises the
   card, done by UEFI/ACPI or by a filter driver (help wanted, see ROADMAP).

## 4. SDIO details that differ from what you would expect

* **Pad odd-length byte-mode CMD53 writes to a multiple of 4.** The 43455
  firmware image is 631,467 bytes; the last backplane window ends with 138
  blocks plus 43 bytes. Sending those 43 bytes as a byte-mode CMD53 makes
  Microsoft sdbus return `STATUS_IO_TIMEOUT`. Linux
  `brcmf_sdiod_skbuff_write` rounds every write up to 4 bytes
  (`req_sz = (len + 3) & ~3`); `CywRamRw` now does the same through a bounce
  buffer. Block count was not the issue (511 blocks per CMD53 works on both
  OSes).
* **F2 FIFO address is fixed in both directions** (`sdio_readsb`/`writesb`
  semantics), not incrementing.
* **Read-ahead length check**: brcmfmac rounds the predicted frame length to
  16; Calamity's `ALIGN_UP(FrameLen, 16)` had ReactOS 4-byte semantics and
  triggered spurious rxfail.
* **F2 watermark** depends on the SDIO *device id*, not the chip id: PID
  `0xA9BF` uses the 43455 values, everything else (including CM5's `0x4345`)
  uses the default `0x08`, as in Linux.
* **Interrupts**: SDIO card interrupts on F1 are registered, but the counter
  (`DiagF1Interrupts`) stays at 0 on this platform; the driver runs on a 10 ms
  poll (bus thread). This is one reason throughput is lower than on Linux.
* **Timeouts are deadlines in milliseconds**, never loop counts; no spinning
  at `DISPATCH_LEVEL`; register accesses retry a bounded number of times
  (`SdioRetries`), FIFO data is never retried. Every failure path records a
  diagnostic stage and fails initialisation cleanly instead of bug-checking.

## 5. What real Windows (nwifi.sys / wlansvc) needs from a Native 802.11 miniport

Calamity ran against ReactOS's nwifi, which is far more forgiving. On Windows
11 26200 the following were needed before wlansvc would use the adapter and
connect (each found with the NDIS ETW provider and the driver's OID trail,
see section 8):

1. **Register `NDIS_MINIPORT_ADAPTER_NATIVE_802_11_ATTRIBUTES`** in
   `MiniportInitializeEx` (`CywSetNative80211Attributes`: revision 3, ExtSTA
   revision 3, one HT PHY, open + WPA/WPA2-PSK auth/cipher pairs). Without it
   nwifi.sys attaches and detaches immediately; `netsh wlan show interfaces`
   says there is no wireless interface.
2. **`OID_DOT11_RESET_REQUEST` arrives as a METHOD request**, not a SET. The
   method path forwards to the set handler and returns a
   `DOT11_STATUS_INDICATION`.
3. **A batch of ExtSTA OIDs** that wlansvc sets or queries before connecting
   (`src/oidx.c`): OPERATIONAL_RATE_SET, SUPPORTED_DATA_RATES_VALUE,
   STATION_ID, RTS/FRAGMENTATION_THRESHOLD, POWER_MGMT_REQUEST,
   EXCLUDED_MAC_ADDRESS_LIST, PRIVACY_EXEMPTION_LIST, PMKID_LIST,
   EXCLUDE_UNENCRYPTED, SUPPORTED_UNICAST/MULTICAST_ALGORITHM_PAIR,
   ENUM_ASSOCIATION_INFO, UNICAST_USE_GROUP_ENABLED, DESIRED/ACTIVE_PHY_LIST,
   MEDIA_STREAMING_ENABLED, UNREACHABLE_DETECTION_THRESHOLD,
   EXTSTA_CAPABILITY, SUPPORTED_COUNTRY_OR_REGION_STRING (empty when
   multi-domain is off), PORT_STATE_NOTIFICATION, IBSS_PARAMS,
   SAFE_MODE(_HT)_ENABLED, HIDDEN_NETWORK_ENABLED, ASSOCIATION_PARAMS,
   MULTICAST_LIST, CURRENT_PHY_ID, STATISTICS, multi-domain capability,
   `OID_802_3_PERMANENT/CURRENT_ADDRESS`, `OID_802_3_MAXIMUM_LIST_SIZE`.
   Capability tables (auth/cipher pairs, rates, ExtSTA table sizes) are one
   set of constants shared between the attributes and the OIDs.
4. **Never empty the BSS list on reset or scan start.** wlansvc issues a
   RESET and a scan right before connecting; Calamity cleared the cache in
   `CywScanStart`, on FLUSH_BSS_LIST and on RESET(bSetDefaultMIB), so the
   list was usually empty and the UI reported "network not available, RSSI
   255". Entries are now aged out after 120 s (`CYW_BSS_MAX_AGE`) and the
   oldest is replaced when the table is full.
5. **BSS entries**: `ullHostTimestamp` is the system time when the entry was
   received (`NdisGetCurrentSystemTime`, not interrupt time);
   `uChCenterFrequency` is in **kHz** (2412000); entries are packed without
   padding.
6. **`OID_DOT11_CONNECT_REQUEST` completes synchronously** with success. A
   worker then indicates, in order: CONNECTION_START -> ASSOCIATION_START ->
   (after the firmware link-up event, from a PASSIVE work item)
   ASSOCIATION_COMPLETION -> LINK_STATE -> CONNECTION_COMPLETION. Pending the
   OID until the connection finished deadlocked key OIDs behind it (NDIS
   serialises OIDs). On timeout (10 s) or failure the driver sends
   `BRCMF_C_DISASSOC` so the firmware stops retrying the join; otherwise
   every later escan fails. DISCONNECT_REQUEST completes an in-progress
   connect as cancelled.
7. **Group cipher**: for WPA2-PSK wlansvc sets the auth and unicast cipher
   but not the multicast cipher. The driver takes the group suite from the
   target BSS's RSN/WPA IE (falls back to the pairwise cipher).
8. **Packet filter**: `OID_GEN_CURRENT_PACKET_FILTER` carries
   `NDIS_PACKET_TYPE_802_11_*` bits (observed `0x0004000B`); rejecting it made
   wlansvc disconnect one second after association. Both GEN and DOT11 packet
   filters are accepted (FullMAC firmware delivers data frames only).
9. **Association completion parameters** must contain the real association
   request/response IEs (the AP compares the RSN IE in EAPOL 2/4). The driver
   reads `assoc_info`, `assoc_req_ies`, `assoc_resp_ies` with a 512-byte
   buffer like brcmfmac (a 12-byte read fails) and builds the beacon /
   assoc request / assoc response bodies and the active PHY list into
   `DOT11_ASSOCIATION_COMPLETION_PARAMETERS` (revision 2). The `wpaie` iovar
   prefers the RSN/WPA IE that Windows passed in ASSOCIATION_PARAMS.
10. The 4-way handshake is done by Windows; keys arrive via
    `OID_DOT11_CIPHER_KEY_MAPPING_KEY` / `OID_DOT11_CIPHER_DEFAULT_KEY` and
    are programmed with `wsec_key`. The firmware has no firmware-side
    supplicant (`FWSUP` unsupported).
11. Still answered NOT_SUPPORTED with no visible effect: `0x0E010166`
    (deliberately - returning success crashed wlansvc), `0x0E0101A5` set (not
    defined in the 26100 headers), `OID_GEN_SUPPORTED_GUIDS`.

## 6. UEFI prerequisites

Without a patched UEFI the chip is never enumerated on BCM2712 D0 (CM5, newer
Pi 5): the SDIO2 pins need fsel 1 on D0 (C0 uses 4/3) and the SDIO2 config
block must force card-detect. Details and patch: [`uefi/README.md`](../../../uefi/README.md).

## 7. Differences from upstream brcmfmac

Legend: **added** = implemented in this port; **kept** = Calamity already
matched brcmfmac; **changed** = Calamity's approach replaced; **deferred** =
not done yet; **n/a**.

| # | Item | Calamity | brcmfmac | This port |
|---|---|---|---|---|
| 1 | SDIO request API | ReactOS `SDRF_IO_RW_DIRECT/EXTENDED` | mmc core | **changed**: `SDRF_DEVICE_COMMAND` + hand-built CMD52/CMD53 arguments, R5 flags parsed (`cywsdcmd.h`) |
| 2 | Function binding | transport on FN_1 + miniport on FN_2, paired via ReactOS instance-id strings | one driver per card | **changed**: miniport alone on FN_1 (section 2); old layout optional |
| 3 | Block size | F1 via property, F2 via FBR CMD52 | F1 64 / F2 512 | F1 64 via property; F2 512 in FBR2; F2 data in byte mode <= 512 B |
| 4 | F1/F2 enable timeout | 500 x 1 ms loop (up to 7.8 s in practice) | F2 3000 ms | **changed**: deadline-based, 3000 ms each, configurable |
| 5 | Backplane window | cached | same | **kept** |
| 6 | Chip id / EROM | EROM scan, RAM size hard-coded | `brcmf_chip_dmp_erom_scan` | **added**: chipcommon/PMU/SDIO core addresses and revs, CR4 core |
| 7 | Firmware names | two hard-coded paths | chip + rev mask table + board_type | **added**: table (43430a0/a1/b0, 43439, 43455, 43456, 43454) + `BoardType` + configurable directory |
| 8 | RAM base/size | hard-coded | CR4 bank registers, base table | **added** |
| 9 | ALP/HT clock | loop counts | `buscoreprep` | **added**: deadlines, SDIO pull-ups off, diagnostics |
| 10 | PMU | none | caps/caps_ext, pmurev, RES_RELOAD | **added** |
| 11 | KSO | none | init + runtime sleep/wake | init **added**; runtime sleep/wake **deferred** (chip is never put to sleep) |
| 12 | Save/restore | none | `sr_capable` + `sr_init` | detection and init **added**; deep SR sleep **deferred** |
| 13 | CCCR CARDCTRL WLANRESET | none | set | **added** (logged and ignored if sdbus refuses) |
| 14 | SDIO drive strength | none | only for other chips | **n/a** |
| 15 | Download verify | none | `brcmf_sdio_verifymemory` | **added** (`VerifyDownload`) |
| 16 | NVRAM parser | strip comments/CR | full state machine, boardrev, MAC injection, padding, length token | **added** (multi-device prefixes deferred, PCIe only) |
| 17 | CLM | 448-byte chunks | 1400-byte chunks, `clmload_status` | **added** |
| 18 | TxCap / calibration blobs | none | if present | **deferred** (not used by 43455) |
| 19 | preinit dcmds | fixed list incl. country FR | revinfo, CLM, ver, clmver, mpc, join_pref, event_msgs, scan times, txbf | **added** most; `bus:txglom` iovar set per core rev like brcmfmac, but the host never sends TX superframes (host-side TX glomming **deferred**); join_pref **deferred** |
| 20 | Country | hard-coded `FR` | regulatory / NVRAM | **changed**: registry `CountryCode`, empty = firmware/NVRAM default |
| 21 | MAC | NVRAM file carried one board's MAC | platform MAC injected into NVRAM, random fallback | **added**: `MacAddress` injected; otherwise a stable locally administered MAC is generated and stored (`GeneratedMacAddress`); `NetworkAddress` override |
| 22 | F2 watermark | by chip id | by SDIO device id | **changed** (section 4) |
| 23 | Interrupts | F2 callback + 10 ms poll | in-band F1 handler | F1 callback registered + poll; `InterruptMode`; in practice polling only |
| 24 | rxfail | present | `brcmf_sdio_rxfail` | **kept**; FIFO drain bounded to 500 ms |
| 25 | Bus / card reset | none | `mmc_hw_reset` | **deferred**: no card power API for function drivers (section 3) |
| 26 | Watchdog / console / trap dump | HMB FWHALT only | yes | poll replaces watchdog RX duty; console/trap dump **deferred** |
| 27 | RX glom | present | same | **kept** |
| 28 | TX flow control | SDPCM credits | credits, fwsignal off by default | **kept** |
| 29 | F2 FIFO address | write incrementing | fixed both ways | **changed** |
| 30 | F2 transfers > 511 blocks | single request | split by mmc core | **added** splitting |
| 31 | Read-ahead length check | wrong alignment | `roundup(len, 16)` | **changed** (bug fix) |
| 32 | fweh, escan, WPA2-PSK, SAE offload | present | present | **kept**; WPA2 via Windows supplicant verified, WPA3 untested |
| 33 | Power save | PM=0 on connect | PM on by default | `PowerSave` registry switch, default off |
| 34 | Halt / surprise removal | stop thread, flush | bus_stop | **added** `CywChipShutdown`; no hardware access on surprise removal |
| 35 | Memory > 4 GB | `ExAllocatePoolZero(NonPagedPool)` | - | **changed**: `ExAllocatePool2(POOL_FLAG_NON_PAGED)`, no physical address assumptions |
| 36 | SDIO clock / bus width | none | device tree | **added** `SdioClockKHz`, `SdioBusWidth` |
| 37 | OOB GPIO interrupt | none | DT `brcm,bcm4329-fmac` | **n/a** (in-band on Pi) |
| 38 | Antenna selection (CM5) | none | DT gpio-hog | done in UEFI (optional patch) |
| 39 | AP / P2P / WoWLAN / 802.11r | none | yes | **deferred**; WiFiCx is the longer-term option |

ReactOS -> WDK porting notes: `DPRINT1` -> `DbgPrintEx(DPFLTR_IHVNETWORK_ID, ...)`
(prefix `cyw43455:`); `<reactos/unaligned.h>` -> `RtlCopyMemory` helpers;
`ALIGN_UP(x, type)` -> `ALIGN_UP_ULONG`; standard `VERSIONINFO` resources;
`RtlRandomEx` is not in `ntddk.h`, so MAC generation uses xorshift32 (only
needs to avoid collisions, not security).

## 8. Diagnostics

Built in by default; `build.ps1 -NoDiag` compiles them out (`diag.c` becomes
empty, all calls become no-op macros). Every stage is also printed with
`DbgPrintEx(DPFLTR_IHVNETWORK_ID, ...)` (DebugView kernel capture, prefix
`cyw43455:`).

**Where to look.** Values are written to two places:

* `HKLM\SYSTEM\CurrentControlSet\Services\cyw43455` - the reliable view.
  NDIS driver-key writes made during `MiniportInitializeEx` were often not
  visible on the test system, so the stage trail is mirrored here as
  `DiagSvc*`, together with the OID trail and connection diagnostics.
* the adapter's driver key
  `HKLM\SYSTEM\CurrentControlSet\Control\Class\{4d36e972-e325-11ce-bfc1-08002be10318}\<nnnn>`
  (`Diag*`, written with `NdisWriteConfiguration`).

`tools/read_diag.ps1` prints both plus the SDIO function states;
`tools/trail.ps1` prints the service-key values and the OID trail in order.

### Stages (`DiagStage` / `DiagSvcStage` = highest completed, `DiagFailStage` / `DiagSvcFailStage` = where it failed)

| Stage | Meaning | If stuck here, check |
|---|---|---|
| 10 | DriverEntry / MiniportInitializeEx | INF binding, signature (`DiagDriverEntry` = `NdisMRegisterMiniportDriver` status) |
| 20 | sdbus interface opened | `DiagStatus` |
| 30 | F1 enabled | CCCR access, timeout |
| 40 | chip id read (`DiagChipId` = `0x4345`) | `DiagSdioErrInfo` R5 flags, backplane window |
| 50 | ALP clock, cores, PMU, RAM size | PMU, timeouts |
| 60 | firmware downloaded | file path, RAM base, `STATUS_DATA_ERROR` = read-back mismatch (try `SdioClockKHz=25000`) |
| 70 | NVRAM downloaded | parser, length token |
| 80 | HT clock + F2 ready | firmware not running, F2 block size (`DiagF2Block`) |
| 90 | CLM loaded | blob path |
| 100 | firmware version (`DiagFwVersion`) | control channel |
| 110 | MAC address (`DiagMac`) | OTP / NVRAM / registry |
| 120 | miniport ready | NDIS attributes |
| 130 | scan results (`DiagScanCount`) | escan, country, antenna |
| 140 | connected | auth, keys |

### Other values

| Value | Meaning |
|---|---|
| `DiagStatus` / `DiagSvcStatus` | NTSTATUS of the failure (0 = none) |
| `DiagChipId`, `DiagChipRev` (`DiagSvcChipId/Rev`) | chip read at `0x18000000` |
| `DiagFwVersion`, `DiagClmVersion` | first line of `ver` / `clmver` |
| `DiagSdioErr`, `DiagSdioErrInfo`, `DiagSdioErrCount` (`DiagSvcSdioErr*`) | last failing SDIO command: NTSTATUS; `(fn<<28)|(cmd53<<27)|(write<<26)|(R5 flags<<17)|address`; count |
| `DiagBus`, `DiagF1Block`, `DiagF2Block` | `(width<<24)|clock kHz`, block sizes |
| `DiagRamBase`, `DiagRamSize`, `DiagSdioCoreRev`, `DiagPmuRev`, `DiagSrEnabled` | chip info |
| `DiagFirmware`, `DiagNvram`, `DiagClm` | files actually loaded |
| `DiagLocalFunction` / `DiagSvcLocalFn` | SDIO function the miniport is bound to (1 = default) |
| `DiagSvcNative80211` | status of the Native 802.11 attribute registration |
| `DiagRxFail`, `DiagF1Interrupts` | rxfail count, F1 interrupt count (0 = polling only) |
| `DiagOid00`..`DiagOid63`, `DiagTrailNext` | 64-entry ring: every OID SET (any status) and every failed query/method, as `REG_BINARY {oid, kind 0 q/1 s/2 m, status}` |
| `DiagConnStage` | 0 CONNECT_REQUEST received, 1 CONNECTION_START, 2 ASSOCIATION_START, 3 ASSOCIATION_COMPLETION, 4 CONNECTION_COMPLETION |
| `DiagConnResult`, `DiagJoinStatus`, `DiagJoinAlgos` | connection result, `join` iovar status, `auth<<16|ucast<<8|mcast` |
| `DiagAssocInfoStatus`, `DiagAssocReqLen`, `DiagAssocRespLen`, `DiagAssocCompSizes` | association IE reads and completion sizes |
| `DiagEnumCount` | `BssCount<<16 | entries returned` by the last ENUM_BSS_LIST |
| `DiagBss00`..`DiagBss15` | BSS cache snapshot (`ssid ch rssi khz ie age cap`) - contains nearby network names, redact before sharing |
| `DiagPacketFilter`, `DiagDot11PacketFilter` | last packet filters set |
| `GeneratedMacAddress` | generated MAC (delete to regenerate) |

Two ETW providers were the other main tools:
`Microsoft-Windows-SDBus` (every CMD52/CMD53 sdbus itself issues, including
PDO START and card re-initialisation) and `Microsoft-Windows-NDIS` (OID flow,
nwifi attach/detach). `tools/wifi_diag.ps1 -Trace` records the former while
restarting the SD host - only use it when the card is not enumerated.
