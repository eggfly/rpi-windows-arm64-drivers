# Linux reference trace: CYW43455 bring-up and WPA2 connect

Ground truth recorded with Linux `brcmfmac` on the same hardware the Windows
driver was developed on, using the tools in [`linux-ref/`](../linux-ref/):
CM5 Lite on the CM5 IO Board, Raspberry Pi OS kernel `6.18.60+rpt-rpi-2712`,
instrumented `brcmfmac` (`sdiolog=2`, `debug=0x13D596`). Sequence recorded:
unload driver -> reload (chip reset, firmware re-download) -> scan ->
NetworkManager connects to a WPA2-PSK (CCMP) AP -> DHCP -> ping gateway.

Two captures were made: a full bring-up + connect (~63k ftrace lines, ~86k
dmesg lines) and a second one focused on the WL_REG_ON power cycle (section 5).
The raw captures are not published (they contain SSIDs, MACs and handshake
frames); this page is the summary.

## 1. The chip is healthy under Linux

`mmc1: new UHS-I speed DDR50 SDIO card`, `F1 signature 0x15264345` (BCM4345
rev 6), firmware `7.45.286 (be70ab3 CY)` from the Raspberry Pi OS package
(the earlier image used `7.45.265`; this repository ships `7.45.229`, all
work), CLM `RPi.4`. So when the SDIO functions disappear under Windows, the
cause is sdbus re-initialisation without a WL_REG_ON reset, not hardware
damage (see [DESIGN.md](DESIGN.md) section 3).

## 2. SDIO layer order (F0 writes decoded from the mmc tracepoints)

| Order | F0 address <- value | Meaning |
|---|---|---|
| 1 | `0x110/0x111` <- `0x40/0x00` | FBR1 block size **64** |
| 2 | `0x210/0x211` <- `0x00/0x02` | FBR2 block size **512** |
| 3 | `0x002` <- `0x02` | IOEx: **enable F1 only** |
| 4 | `0x0F1` <- `0x03` | Broadcom CARDCTRL |
| 5 | `0x310/0x311` <- `0x00/0x02` | FBR3 block size 512 |
| - | F1: backplane window, CHIPCLKCSR ALP `0x28` -> `0xe8`, EROM scan, core resets | |
| - | RAM write `0x198000` 616,233 B (firmware), `0x25f92c` 1,748 B (NVRAM), `0x0` 4 B (reset vector) | |
| 6 | `0x002` <- **`0x06`** | **F2 enabled only after the firmware runs**; IORdy then reads `0x06` |
| 7 | `0x0F0` <- `0x06` | CARDCAP (CMD14 support) |
| 8 | `0x004` <- `0x07` | IEN: master + F1 + F2 |

* CMD53: F1 with 64-byte blocks or byte mode; F2 with 512-byte blocks or byte
  mode - same host, same card, Linux has no per-function device split.
* KSO (F1 `0x1001F`) toggles 0/1 around accesses (~535 times during the
  capture): the chip sleeps and wakes routinely under Linux.
* **For Windows**: F2 must be enabled *after* the firmware download.
  Microsoft sdbus enables F2 when the FN_2 PDO starts and waits for IORdy,
  so FN_2 must not have a driver; the miniport on FN_1 enables and accesses
  F2 itself.

## 3. Initialisation iovars (preinit, in order)

`bus:txglomalign`, `ulp_sdioctrl` (get; unsupported), `bus:rxglom`,
`cur_etheraddr`, `clmload` x2 (1412 + 1288 B), `ver`, `clmver`, `mpc`,
`join_pref`, `event_msgs` get/set, `txbf`, `cap`, `country` get/set,
`chanspecs`, `per_chan_info` x22, ... then `pmkid_info`, `apsta`, `p2p_*`,
`wsec`, `escan`.

Firmware `cap`: `ap sta wme 802.11d 802.11h ... ampdu ... p2p mchan ...`;
features: MCHAN, P2P, DOT11H, SAE_EXT, PNO, MFP, DUMP_OBSS; **FWSUP is not
supported (-23)**.

## 4. WPA2-PSK connect (actual order)

```
wpaie (len 22)                      <- RSN IE
wpa_auth = 0xc0 -> auth = 0 (open) -> wsec = 4 (AES) -> mfp -> wpa_auth = 0x80 (WPA2-PSK)
cmd 205 (=0) -> join_pref -> bsscfg "join" (len 70: SSID + BSSID + chanspec)
event: link up -> assoc_info / assoc_req_ies / assoc_resp_ies / wme_ac_sta / cmd 136 (bss info)
... 4-way handshake in the HOST supplicant (wpa_supplicant), EAPOL as 0x888E data frames ...
wsec_key idx0 (pairwise, CCMP, peer MAC) -> wsec_key idx1 (group) -> wsec = 4|0x20000 -> cmd 121 (authorized)
-> mcast_list / allmulti / arp_ol / arpoe / ndoe -> DHCP
```

Key point: this firmware has **no firmware supplicant**, so the keys are
always derived on the host. On Windows that host supplicant is wlansvc, via
the Native 802.11 ExtSTA interface; the driver only has to pass EAPOL frames
and program the keys it is given. The `join` iovar layout (bsscfg 0 uses the
unprefixed name; 36 + 20 + 12 + 2 = 70 bytes; chanspec `0x1001` for 2.4 GHz
channel 1) matches what the Windows driver sends.

An alternative that Calamity also implements is an in-driver supplicant with
the adapter presented as Ethernet; it was not needed once ExtSTA worked.

## 5. Chip power cycle (WL_REG_ON) timeline

Unbinding and rebinding the SDIO2 host (`1001100000.mmc`, `sdhci-brcmstb`),
regulator + mmc tracepoints:

| Time (s) | Event |
|---|---|
| 578.0517 | `regulator_disable: wl-on-regulator` -> **WL_REG_ON low** (unbind) |
| 580.1269 | `regulator_enable: wl-on-regulator` -> **high** (bind; 2.07 s off, set by the script's `sleep 2`) |
| 580.2828 | `regulator_enable_complete` -> enable delay **~156 ms** (DT startup delay) |
| 580.3157 | CMD0 (after another ~33 ms) |
| 580.3184 | CMD8 -> -110 (normal for SDIO-only cards) |
| 580.3187 | CMD5 arg 0 -> OK |
| 580.3190 | CMD5 arg `0x1300000` (OCR + S18R) -> OK |
| 580.3193 | **CMD11 -> switch to 1.8 V** OK |
| 580.3346 | CMD3 -> CMD7 -> then as section 2 |

Linux power-cycles the chip through `wl-on-regulator` (GPIO28, WL_REG_ON)
before every card (re)initialisation: low -> high -> wait ~156 ms. The chip
is then back in its 3.3 V initial state and CMD5/CMD11 succeed.

Windows sdbus with rpi5-uefi has no such step (the board driver treats WL_ON
as always-on), so the chip stays in 1.8 V mode and any sdbus
re-initialisation (a function START failure or restart) loses it until the
next cold boot. Options: (a) never make sdbus re-initialise the card (no
driver on FN_2, no function restarts) - what this driver does today; (b)
reproduce the same "low >= 10 ms -> high -> wait >= 150 ms" on GPIO28 from
UEFI/ACPI or a driver before sdbus enumerates the card - not implemented.
