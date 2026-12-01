# Linux reference capture

When the Windows driver misbehaves, the fastest way to find out what it should
be doing is to record what Linux `brcmfmac` does on the same board. This
directory contains the two tools used to produce
[`docs/LINUX_REFERENCE.md`](../docs/LINUX_REFERENCE.md):

| File | What |
|---|---|
| `brcmfmac-sdiolog.patch` | Adds a `sdiolog=` module parameter to `brcmfmac.ko`. Every F0/F1 CMD52, every 32-bit backplane access, every CMD53 and every RAM up/download is written with `trace_printk` into the ftrace ring, interleaved with the kernel's `mmc:*` tracepoints. `sdiolog=1` registers, `2` + CMD53 transfers, `3` + first 64 bytes of each payload. Touches only ISC-licensed brcmfmac files (`bcmsdh.c`, `sdio.h`). |
| `capture_wifi_ref.sh` | Unloads the stock driver, unbinds/rebinds the Wi-Fi SD host (so the chip is power-cycled through `wl-on-regulator`), loads the instrumented modules with `debug=0x13D596 sdiolog=2`, scans, connects through NetworkManager, pings the gateway and saves `ftrace.txt`, `dmesg_live.txt` and before/after snapshots. Nothing under `/lib/modules` is replaced; a reboot returns to the stock driver. |

No module binaries are shipped: they must match your exact kernel build.

## Building the instrumented modules

Tested with Raspberry Pi OS, kernel `6.18.60+rpt-rpi-2712`
(raspberrypi/linux `rpi-6.18.y` at `a4985478de14b3a83c8e04fed68377c1bdae735d`).
Any recent `rpi-6.x.y` should work; the patch is small.

The reference modules were built in an arm64 build container against a full
kernel tree configured like the running kernel. The out-of-tree recipe below is
the usual equivalent but has not been run verbatim; adjust as needed.

```sh
# on the Pi (or a cross/arm64 build box with the same kernel config)
sudo apt install raspberrypi-kernel-headers build-essential   # or linux-headers-rpi-2712 on newer images
git clone --depth 1 -b rpi-6.18.y https://github.com/raspberrypi/linux.git
cd linux
patch -p1 < /path/to/this/repo/drivers/wifi-cyw43455/linux-ref/brcmfmac-sdiolog.patch
make -C /lib/modules/$(uname -r)/build \
     M=$PWD/drivers/net/wireless/broadcom/brcm80211/brcmfmac \
     CONFIG_BRCMFMAC=m CONFIG_BRCMFMAC_SDIO=y CONFIG_BRCMFMAC_PROTO_BCDC=y \
     modules
mkdir -p ~/brcm_mod
cp drivers/net/wireless/broadcom/brcm80211/brcmfmac/{brcmfmac.ko,*/brcmfmac-*.ko} ~/brcm_mod/ 2>/dev/null
modinfo ~/brcm_mod/brcmfmac.ko | grep -E 'vermagic|sdiolog'
```

`vermagic` must equal `uname -r`; if it does not, build against the matching
kernel source/headers instead. The vendor sub-modules (`brcmfmac-cyw.ko`,
`brcmfmac-wcc.ko`, `brcmfmac-bca.ko`) are built from the same directory; the
capture script needs at least `brcmfmac.ko` and `brcmfmac-cyw.ko`.

## Recording

```sh
sudo bash capture_wifi_ref.sh ~/brcm_mod "<NetworkManager profile name>"
```

Output goes to `~/wifi_ref_<timestamp>/`. A full bring-up + WPA2 connect is
roughly 60k lines of ftrace and 80k lines of dmesg.

Useful filters:

```sh
grep 'brcmf-sdio: CMD52 W F0' ftrace.txt          # CCCR/FBR writes in order (table in LINUX_REFERENCE.md §2)
grep -E 'regulator_(en|dis)able|mmc_request_start' ftrace.txt | head -40   # WL_REG_ON power cycle + CMD0/5/11
grep -E 'brcmf_fil_(iovar|cmd)_data_(set|get)' dmesg_live.txt             # iovar sequence
```

The trace contains your SSID, BSSID, MAC addresses and (with `sdiolog=3`)
frame payloads. Redact before sharing.
