# Development log

Chronological notes from the bring-up, kept for the technical detail (what
failed, the evidence, the fix). Test system throughout: CM5 Lite (BCM2712 D0)
on the CM5 IO Board, Windows 11 ARM64 build 26200 booted from a TF card,
rpi5-uefi v0.3-8 + the patch in `uefi/` (repository root), test signing on. For the design that
came out of it, see [DESIGN.md](DESIGN.md).

## 2026-11-13 - Port compiles (stages 1 and 2)

* **Base chosen**: CalamityNT/Calamity commit
  `29c38746bce6b544929976d10eb09592aab123df` (2026-11-07),
  `drivers/network/dd/cyw43455` (miniport), `drivers/network/dd/cyw43455sdio`
  (transport), `sdk/include/reactos/drivers/cyw43455sdio.h`. Two weeks newer
  than the LiberNT copy, including "run the WPA2-PSK handshake in the host
  supplicant" and "follow the Native 802.11 contract"; already NDIS 6.30
  Native 802.11 (ExtSTA) and already using `SDBUS_INTERFACE_STANDARD`.
* **Upstream reference**: raspberrypi/linux `rpi-6.12.y` brcmfmac; only files
  with an ISC SPDX tag were used as a source (`sdio.c`, `bcmsdh.c`, `chip.c`,
  `firmware.c`, `common.c`, `chipcommon.h`, `sdio.h`). The mmc core and
  cfg80211 are GPL-2.0 and were not copied.
* ReactOS -> WDK conversion, Microsoft sdbus request format
  (`SDRF_DEVICE_COMMAND`, hand-built CMD52/CMD53 arguments, R5 flags), and the
  brcmfmac comparison table now in DESIGN.md section 7.
* Build: `/W4 /WX /kernel`, zero warnings for both drivers; `-NoDiag` build
  also clean; Inf2Cat `/os:10_GE_ARM64` "Errors: None / Warnings: None" for
  all three packages.
* NVRAM: the `brcmfmac43455-sdio.txt` in Calamity carried a specific board's
  MAC; restored to the Broadcom placeholder `00:90:4c:c5:12:38`. Country was
  hard-coded to `FR`; now a registry value, empty by default.
* Original binding: transport on FN_1, miniport on FN_2 (Calamity's model),
  with parent-device pairing, a wait for the transport (`TransportWaitMs`),
  interface version lock, and remove/surprise-removal handling.

## 2026-11-30 - First run on hardware: FN_2 never starts

| Step | Result |
|---|---|
| FN_1 `cyw43455sdio.inf` | OK, `DiagF1Stage=25`, `DiagF1Status=0` |
| FN_3 `cyw43455null.inf` | OK |
| FN_2 `cyw43455.inf` | Code 10 (`CM_PROB_FAILED_START`, ProblemStatus `0xC0000001`), no `Diag*` written |

Root cause from ETW:

* NDIS trace: after `IRP_MN_START_DEVICE` / `DeviceStart`, no further miniport
  events for 65 s - `MiniportInitializeEx` was never called; NDIS was waiting
  for the lower PDO (sdbus) to finish START.
* SDBus trace (Wi-Fi host), at FN_2 START sdbus itself sends:
  CMD52 W F0 `0x210=0x00`, `0x211=0x02` (F2 block size 512);
  CMD52 W F0 `0x002`=`0x06` (IOEx: F1+F2);
  CMD52 R F0 `0x003` (IORdy) **every 16 ms, ~6000 times, ~96 s** -> timeout ->
  START fails -> Code 10.
* F2 only becomes ready once firmware is running. Calamity's
  `SDIO_FLAG_DO_NOT_MANAGE_IO_ENABLE` is set when the driver opens the
  interface during initialisation - too late for sdbus's own PDO START.
  Other Windows-on-Pi Wi-Fi experiments avoid sdbus's FN_2 PDO entirely
  (direct host-controller access, or a custom ACPI device).

### v1.0.1.0 - swapped binding

Miniport moved to FN_1 (does chip id, firmware and NVRAM over F1), transport
moved to FN_2 (block 512) so that F2 is ready before sdbus starts FN_2; the
miniport opened the remote transport only after `CywChipStartF2`. The old
layout stays selectable (local/remote decided from `SDP_FUNCTION_NUMBER`);
`DiagLocalFunction` added.

On hardware, after repeated restarts/uninstalls sdbus re-initialised the card
at FN_1 START and the chip no longer answered CMD5/CMD8/CMD1 (`Error in bus
transfer`); `MiniportInitializeEx` was never reached. Needed a power cycle.

### v1.0.1.1 - first clean boot: why all three functions went phantom

Boot-time SDBus autologger:

1. Normal enumeration: CMD5 OK -> CMD11 (1.8 V) -> CMD3 -> CMD7 -> CIS read;
   F0 `0x13`=`0x08` (bus speed), F0 `0x06`=`0x08` (I/O reset).
2. ~35 s and 2000+ CMD52 polls: FN_2 START waiting for F2 IORdy (firmware not
   running) -> failure.
3. Because START failed, sdbus re-initialised the whole card: CMD0/8/5/41/1
   all `Error in bus transfer`. The chip is in 1.8 V UHS mode and sdbus cannot
   toggle WL_REG_ON, so the card never comes back: FN_1/2/3 all phantom.
   Bluetooth (UART, same die) still worked - the chip is fine.

Conclusion: **any driver on FN_2 whose START fails takes the whole chip
down**, including a null driver. FN_2 must have no driver; F2 must be accessed
by the miniport on FN_1 with CMD52/CMD53 carrying function number 2. Next
step: record Linux as ground truth (see LINUX_REFERENCE.md).

## v1.0.2.2 - firmware running (stage 120, miniport ready)

* Architecture: **only FN_1 has a driver** (the miniport), F0/F1/F2 all
  accessed by it (F2 in byte mode, <= 512-byte chunks; FBR2 written directly);
  FN_2 no driver; FN_3 null driver. `UseF2Transport=1` keeps the transport
  path available (off by default).
* Stuck at stage 60: the firmware is 631,467 bytes; the last window is 138
  blocks + **43 bytes**. The odd-length byte-mode CMD53 made sdbus return
  `STATUS_IO_TIMEOUT`. Linux `brcmf_sdiod_skbuff_write` pads to 4
  (`req_sz = (len + 3) & ~3`); `CywRamRw` now does the same via a bounce
  buffer. Not related to the block count (511 blocks per CMD53 works).
* Result (cold boot, then driver installed): FN_1 OK,
  `DiagFwVersion = 7.45.229 (617f1f5 CY)`, CLM API 12.2, `DiagF2Block=512`,
  4-bit 50 MHz, 0 SDIO errors, generated MAC, NDIS adapter "Wi-Fi" (Native
  802.11, NDIS 6.30, disconnected).
* Not yet: `netsh wlan show interfaces` says there is no wireless interface
  (nwifi / vwififlt not bound); F1 interrupt count 0 (polling); MAC generated.
* Platform note: replacing / restarting the driver of a **running** SDIO
  function re-initialises the card and loses the chip until a cold boot;
  replacing the driver of a function whose START had failed is harmless.

## v1.0.3.2 - wlansvc takes the adapter, scanning works (stage 130)

nwifi.sys attached and immediately detached, for three reasons (found with
the NDIS ETW provider and the `DiagOidNN` trail of failing OIDs):

1. `NDIS_MINIPORT_ADAPTER_NATIVE_802_11_ATTRIBUTES` never registered
   (ReactOS nwifi did not need it) -> `CywSetNative80211Attributes`
   (revision 3, ExtSTA revision 3, one HT PHY, open + WPA/WPA2-PSK pairs).
2. `OID_DOT11_RESET_REQUEST` is a **METHOD** request on Windows; only SET was
   handled -> method path forwards to the set handler and returns
   `DOT11_STATUS_INDICATION`.
3. Missing `OID_DOT11_CURRENT_PHY_ID` (query/set), `OID_DOT11_STATISTICS`,
   `0x0E010165` (multi-domain capability).

Result: `netsh wlan show interfaces` lists the Wi-Fi interface
(disconnected, radio on); Windows scans automatically (`DiagScanCount=6`),
0 SDIO errors. From this version on, `pnputil /add-driver /install` over the
running driver no longer lost the chip.

## v1.0.3.3 - v1.0.3.8 - WPA2 connect, DHCP

Symptom at v1.0.3.2: selecting the AP failed within a second, event 8002 "The
specific network is not available. RSSI: 255"; the driver never received
`OID_DOT11_CONNECT_REQUEST`. Fixed one version at a time, each verified on
hardware:

| Version | Problem (evidence) | Fix |
|---|---|---|
| 1.0.3.3 | ExtSTA OIDs set by wlansvc before connecting were rejected (POWER_MGMT_REQUEST, HIDDEN_NETWORK_ENABLED, EXCLUDE_UNENCRYPTED, OPERATIONAL_RATE_SET, MULTICAST_LIST, ...) | New `src/oidx.c` with the OIDs listed in DESIGN.md section 5; capability tables shared between attributes and OIDs; removed a fake country string (must be 0 entries when multi-domain is off) |
| 1.0.3.3 | `CONNECT_REQUEST` pended until the connection finished (blocks the serialised key OIDs) and no `CONNECTION_START` | Complete synchronously; worker sends CONNECTION_START -> ASSOCIATION_START -> ASSOCIATION_COMPLETION -> LINK_STATE -> CONNECTION_COMPLETION; on 10 s timeout or failure `BRCMF_C_DISASSOC` (otherwise later escans fail with `0xC0000001`); DISCONNECT cancels an in-progress connect |
| 1.0.3.3 | BSS list: `ullHostTimestamp` from `KeQueryInterruptTime` (all entries looked centuries old); frequency in MHz | System time at reception per entry, `ullTimestamp` = 0 (no TSF in bss_info); `uChCenterFrequency` in **kHz**; entries packed |
| 1.0.3.4-5 | **BSS cache emptied** at every scan start, on FLUSH_BSS_LIST and on RESET(bSetDefaultMIB); wlansvc resets and scans right before connecting, so the list was empty (`DiagEnumCount` 0/0) | Never clear; age out after 120 s, overwrite the oldest when full |
| 1.0.3.4 | RESET with a zero or multicast MAC failed the whole reset | Keep the current MAC when the address is invalid; `netsh` now shows the real MAC (after adding the 802_3 address OIDs) |
| 1.0.3.6 | Profile connect: `join` failed with `STATUS_INVALID_PARAMETER` from the driver's own pre-check - wlansvc (26200) sets auth and unicast cipher for WPA2-PSK but not the multicast cipher | Take the group suite from the target's RSN/WPA IE (CCMP here), else the pairwise cipher; first entry of multi-entry algorithm lists; `join` iovar layout checked against Linux (70 bytes, `C_ASSERT`) |
| 1.0.3.7 | Associated, "security started", then DISCONNECT within 1 s: `OID_GEN_CURRENT_PACKET_FILTER` rejected (Native 802.11 filter bits, observed `0x0004000B`) | Accept and record GEN and DOT11 packet filters |
| 1.0.3.8 | Association completion carried an assoc request with only the SSID, no RSN IE: `assoc_info` read with 12 bytes failed | Read `assoc_info` / `assoc_req_ies` / `assoc_resp_ies` with 512-byte buffers (observed req 119 B, resp 152 B); build beacon / assoc req / assoc resp bodies and active PHY list into `DOT11_ASSOCIATION_COMPLETION_PARAMETERS` rev 2; `wpaie` prefers the RSN/WPA IE from Windows' ASSOCIATION_PARAMS |

**Result (v1.0.3.8)**, `netsh wlan connect name=<profile>` with a WPA2
profile: events 8000 -> 11000 -> 11001 (association succeeded) -> 11010 ->
**11005 (security succeeded)** - Windows' own supplicant did the 4-way
handshake, `OID_DOT11_CIPHER_KEY_MAPPING_KEY` and `CIPHER_DEFAULT_KEY` reached
the firmware -> **8001 connected** (802.11n, WPA2-Personal, AES-CCMP). DHCP
lease obtained, gateway ping 4/4 (10-11 ms).

Diagnostics added in this round (`diag.c`, under `Services\cyw43455`): 64-entry
OID ring (`DiagOidNN`, `DiagTrailNext`), `DiagConnStage`, `DiagConnResult`,
`DiagJoinStatus`, `DiagJoinAlgos`, `DiagAssocInfoStatus/ReqLen/RespLen`,
`DiagAssocCompSizes`, `DiagEnumCount`, `DiagBss00..15`, `DiagPacketFilter`;
`tools/trail.ps1` prints them in ring order.

Still NOT_SUPPORTED (no visible effect): `0x0E010166` (deliberately; success
crashed wlansvc), `0x0E0101A5` set (not in the 26100 headers),
`OID_GEN_SUPPORTED_GUIDS`. Multicast list is recorded but not pushed to the
firmware.

### Acceptance test (v1.0.3.8)

2.4 GHz channel 1, WPA2-PSK AP on the local network:

* Adapter up, link speed 72 Mbps, DHCP lease, gateway ping 3/3 (10-20 ms).
* `curl` over the Wi-Fi interface against an HTTP server on the same LAN:
  download 50 MB at **30.4 Mbps** (3.80 MB/s), upload 20 MB at **15.0 Mbps**
  (1.88 MB/s). An Internet download test (10 MB) gave 5.9 Mbps, limited by the
  uplink.
* After 86 MB transferred: 0 receive/transmit errors, 0 discards,
  `DiagSvcSdioErrCount=0`.
* For comparison, Linux brcmfmac on the same chip typically reaches 40-50 Mbps
  on 2.4 GHz / 20 MHz. The gap is expected from F2 byte-mode transfers in
  <= 512-byte chunks, polling instead of interrupts (F1 interrupt count 0), and
  no host-side TX glomming.
