#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
#
# Build damian5466/rpi5-uefi v0.3-8 (commit 21c5034) with the CYW43455 Wi-Fi
# patch from this directory, natively on an aarch64 Linux machine (a Raspberry
# Pi 5 / CM5 running Raspberry Pi OS works; an incremental rebuild takes ~10 s).
#
# usage: ./build_rpi5_uefi.sh [--antenna]
#   --antenna   also apply the Compute Module 5 antenna / TF card-detect patch
#
# Environment:
#   UEFI_BUILD_DIR   work directory (default: ./uefi_build)
#
# Output: $UEFI_BUILD_DIR/rpi5-uefi/RPI_EFI.fd. Copy it to the FAT boot
# partition of the Windows boot medium (keep a backup of the original file).
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
W=${UEFI_BUILD_DIR:-$PWD/uefi_build}
mkdir -p "$W"; cd "$W"
exec > >(tee -a "$W/build.log") 2>&1
echo "== $(date)"

# iasl without root: fetch the distro .deb and unpack it locally.
if ! command -v iasl >/dev/null && [ ! -x "$W/acpica-deb/usr/bin/iasl" ]; then
  (cd "$W" && apt-get download acpica-tools && dpkg-deb -x acpica-tools_*.deb acpica-deb)
fi
export PATH=$W/acpica-deb/usr/bin:$PATH; iasl -v | head -3

if [ ! -d rpi5-uefi ]; then
  git clone -q https://github.com/damian5466/rpi5-uefi.git
  cd rpi5-uefi; git checkout -q 21c5034
  # shallow-fetch exactly the submodule commits pinned by 21c5034
  for s in arm-trusted-firmware edk2 edk2-non-osi edk2-platforms; do
    c=$(git ls-tree HEAD $s | awk '{print $3}'); u=$(git config -f .gitmodules submodule.$s.url)
    mkdir -p $s; (cd $s; git init -q; git remote add origin "$u"; git fetch -q --depth 1 origin "$c"; git checkout -q FETCH_HEAD)
  done
  (cd edk2 && git submodule update --init --depth 1 -q)
  (cd arm-trusted-firmware && git submodule update --init --depth 1 -q 2>/dev/null || true)
  cd ..
fi
cd rpi5-uefi

P=edk2-platforms/Platform/RaspberryPi/RPi5/Drivers/RpiPlatformDxe/Peripherals.c
python3 "$HERE/apply_cm5_wifi_patch.py" "$P" "$@"
grep -n "CYW43455-WIFI-PATCH" "$P"

./build.sh 2>&1 | tail -40
ls -la RPI_EFI.fd; sha256sum RPI_EFI.fd
echo "== done $(date)"
