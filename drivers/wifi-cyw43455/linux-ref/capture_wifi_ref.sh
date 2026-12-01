#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Reference trace of the CYW43455 bring-up + Wi-Fi connect on Linux (Raspberry
# Pi 5 / CM5, Raspberry Pi OS), used as ground truth for the Windows driver.
#
# usage (on the Pi):  sudo bash capture_wifi_ref.sh [MODDIR] [NM-connection-name]
#   MODDIR  dir with the instrumented brcmfmac*.ko built with
#           brcmfmac-sdiolog.patch (default ~/brcm_mod of the sudo user)
#   NM-connection-name  NetworkManager Wi-Fi profile to bring up
#           (default: the first 802-11-wireless profile)
#
# The trace contains your SSID, BSSID, MAC addresses and the EAPOL frames of
# the handshake. Do not publish it unredacted.
#
# What it records (all into ~/wifi_ref_<time>/ of the sudo user):
#   ftrace.txt   mmc:* tracepoints (every CMD with arg/resp/err, power/clock/ios
#                changes), regulator:* (wl_on_reg = WL_REG_ON), and the
#                instrumented driver's decoded SDIO accesses (sdiolog=2:
#                every CMD52 F0/F1 byte, RD32/WR32 backplane, every CMD53,
#                RAM read/write summaries)
#   dmesg_live.txt brcmf_dbg output (debug=0x13D596: TRACE INFO CTL BYTES INTR
#                EVENT FIL SCAN CONN BCDC SDIO FWCON) -> iovar names+payloads,
#                firmware events, F2/ALP/HT/KSO steps
#   *_before/*_after  dmesg, iw, regulator summary, pinctrl gpio28-35, debugfs
#
# Nothing in /lib/modules is replaced: modules are insmod'ed from MODDIR and a
# reboot returns to the stock driver. No /dev/mem access.
set -u
OWNER=${SUDO_USER:-root}
OWNER_HOME=$(getent passwd "$OWNER" | cut -d: -f6)
MOD=${1:-$OWNER_HOME/brcm_mod}
CONN=${2:-}
OUT=$OWNER_HOME/wifi_ref_$(date +%Y%m%d_%H%M%S)
T=/sys/kernel/tracing
mkdir -p "$OUT"
exec > >(tee "$OUT/capture.log") 2>&1
echo "== $(date -Is) out=$OUT mod=$MOD"
uname -a; tr -d '\0' < /proc/device-tree/model; echo
for k in brcmfmac.ko brcmfmac-cyw.ko; do [ -f "$MOD/$k" ] || { echo "missing $MOD/$k"; exit 1; }; done
modinfo "$MOD/brcmfmac.ko" | grep -E 'vermagic|sdiolog'

# --- locate the Wi-Fi SDIO host (platform device behind mmc host with SDIO func 1)
FN=$(ls -d /sys/bus/sdio/devices/*:1 2>/dev/null | head -1)
if [ -n "$FN" ]; then
  HOSTDEV=$(basename "$(readlink -f "$FN/../../../..")")  # .../1001100000.mmc/mmc_host/mmc1/mmc1:0001/mmc1:0001:1
else
  HOSTDEV=1001100000.mmc   # BCM2712 SDIO2 (Wi-Fi) when the card is not enumerated
fi
HOSTDRV=$(basename "$(readlink -f /sys/bus/platform/devices/$HOSTDEV/driver 2>/dev/null)")
echo "wifi sdio func: ${FN:-<none>}  host: $HOSTDEV  driver: ${HOSTDRV:-<unbound>}"
[ -z "$HOSTDRV" ] && HOSTDRV=sdhci-brcmstb

# --- before snapshot
dmesg > "$OUT/dmesg_before.txt"
iw dev > "$OUT/iw_before.txt" 2>&1
nmcli -t -f NAME,TYPE,DEVICE con show > "$OUT/nm_cons.txt" 2>&1
nmcli -t -f DEVICE,STATE,CONNECTION dev > "$OUT/nm_dev_before.txt" 2>&1
cat /sys/kernel/debug/regulator/regulator_summary > "$OUT/regulator_before.txt" 2>/dev/null
pinctrl get 28-35 > "$OUT/pinctrl_before.txt" 2>&1
lsmod | grep -E 'brcm|cfg80211' > "$OUT/lsmod_before.txt"
[ -z "$CONN" ] && CONN=$(nmcli -t -f NAME,TYPE con show | awk -F: '$2=="802-11-wireless"{print $1; exit}')
echo "NM wifi connection: ${CONN:-<none>}"

# --- tracing setup
echo 0 > $T/tracing_on
echo > $T/trace
echo 131072 > $T/buffer_size_kb
echo 1 > $T/events/mmc/enable
[ -d $T/events/regulator ] && echo 1 > $T/events/regulator/enable
echo 1 > $T/options/record-tgid 2>/dev/null

# --- tear down stock driver and power the card off (host unbind)
nmcli radio wifi off; sleep 2
modprobe -r brcmfmac_wcc brcmfmac_cyw brcmfmac_bca brcmfmac 2>/dev/null
lsmod | grep brcmfmac && echo "WARN: brcmfmac still loaded"
echo 1 > $T/tracing_on
echo "== unbind $HOSTDEV $(date +%T.%N)"
echo -n "$HOSTDEV" > /sys/bus/platform/drivers/$HOSTDRV/unbind 2>/dev/null
sleep 2

# --- load instrumented driver, then power the card back on (host bind)
dmesg -w > "$OUT/dmesg_live.txt" & DPID=$!
modprobe brcmutil; modprobe cfg80211
insmod "$MOD/brcmfmac.ko" debug=0x13D596 sdiolog=2 || { echo "insmod failed"; }
insmod "$MOD/brcmfmac-cyw.ko" 2>/dev/null
echo "== bind $HOSTDEV $(date +%T.%N)"
echo -n "$HOSTDEV" > /sys/bus/platform/drivers/$HOSTDRV/bind
for i in $(seq 1 40); do [ -e /sys/class/net/wlan0 ] && break; sleep 0.5; done
ip -br link show wlan0; iw dev 2>/dev/null; sleep 3

# --- scan + connect (WPA2 through NetworkManager)
echo "== connect $(date +%T.%N)"
nmcli radio wifi on; sleep 3
nmcli dev wifi rescan 2>/dev/null; sleep 6
nmcli -f SSID,CHAN,SIGNAL,SECURITY dev wifi list > "$OUT/scan.txt" 2>&1
[ -n "$CONN" ] && nmcli con up "$CONN" 2>&1
for i in $(seq 1 40); do ip -4 -br a show wlan0 | grep -q ' UP .*[0-9]\.' && break; sleep 1; done
ip -br a; iw dev wlan0 link 2>&1
GW=$(ip -4 route show dev wlan0 default | awk '{print $3; exit}')
[ -n "$GW" ] && ping -c 3 -W 2 "$GW"
sleep 3

# --- stop and save
echo 0 > $T/tracing_on
cat $T/trace > "$OUT/ftrace.txt"
kill $DPID 2>/dev/null
dmesg > "$OUT/dmesg_after.txt"
iw dev > "$OUT/iw_after.txt" 2>&1
cat /sys/kernel/debug/regulator/regulator_summary > "$OUT/regulator_after.txt" 2>/dev/null
pinctrl get 28-35 > "$OUT/pinctrl_after.txt" 2>&1
for f in /sys/kernel/debug/brcmfmac/*/*; do [ -f "$f" ] && { echo "### $f"; cat "$f" 2>/dev/null; }; done > "$OUT/debugfs_brcmfmac.txt"
echo 0 > $T/events/mmc/enable; [ -d $T/events/regulator ] && echo 0 > $T/events/regulator/enable
echo 1408 > $T/buffer_size_kb
chown -R "$OWNER": "$OUT"
echo "== done $(date -Is): $(wc -l < "$OUT/ftrace.txt") ftrace lines, $(wc -l < "$OUT/dmesg_live.txt") dmesg lines -> $OUT"
