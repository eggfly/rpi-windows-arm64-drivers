# Adding a driver

New drivers are welcome, including half-finished ones, as long as their
README says honestly what works.

## Directory and naming

One driver per directory: `drivers/<class>-<chip>/`, lower case, words
separated by `-`.

| Class | Use for | Example |
|---|---|---|
| `wifi` | WLAN | `wifi-cyw43455` |
| `bt` | Bluetooth | `bt-cyw43455` |
| `display` | display controllers / GOP-related drivers | `display-rp1-dpi` |
| `touch` | touch controllers | `touch-gt911` |
| `storage` | SD / eMMC / other storage | `storage-sdhci-brcmstb` |
| `gpu` | graphics | `gpu-v3d` |
| `audio`, `gpio`, `i2c`, `spi`, `usb`, `sensor` | as named | |

`<chip>` is the part that the driver talks to (the controller, not the board).
If a driver only works on one board, say so in its README rather than in the
directory name.

Do not create a directory before there is code in it; planned drivers go in
the table in [ROADMAP.md](ROADMAP.md) and the top-level README.

## Required files

```
drivers/<class>-<chip>/
  README.md          what it is, status table (see below), requirements,
                     build + install quick start, known limitations, licence
  README.zh-TW.md    optional; if present, keep it in sync with README.md
  src/               driver source
  inf/               INF files (one per package)
  build.ps1          builds every package of this driver (see BUILD.md)
  COPYING / LICENSE  licence text for this directory
  NOTICE.md          origin of derived code and third-party files (if any)
  docs/              optional: design notes, install details, dev log
  tools/             optional: driver-specific install / diagnostic scripts
  fw/                optional: firmware blobs, each with its licence (WHENCE)
```

Firmware patches go in the top-level [`uefi/`](../uefi/README.md), helpers
that several drivers can use go in the top-level [`tools/`](../tools/).

## Licence

State the licence at the top of the driver README and put its text in the
directory. Derived code keeps its original licence and notices. A driver
written from scratch is **MIT by default**: copy the top-level
[`../LICENSE`](../LICENSE) into the driver directory as `LICENSE` and use
`SPDX-License-Identifier: MIT`. Another OSI licence (for example
BSD-2-Clause-Patent) is possible if you say so in the pull request. Every
source file gets an `SPDX-License-Identifier` line. See
[`../LICENSE-POLICY.md`](../LICENSE-POLICY.md), and add a row there for the
new directory.

## build.ps1

* Windows PowerShell 5.1, no Visual Studio project; MSVC + WDK from the
  command line, toolchain as in [BUILD.md](BUILD.md).
* `-Output <dir>` mandatory; sources located relative to the script.
* `/W4 /WX`: zero warnings. Offer `-Analyze` if you can.
* One output subdirectory per package with `.sys`, `.inf`, `.cat`, and
  everything the INF copies; run `Inf2Cat /os:10_GE_ARM64` and fail on errors.
* Optional `-CertificateThumbprint` for signing at build time.

## INF conventions

* `Signature="$WINDOWS NT$"`, a real `Class` / `ClassGuid`, and
  `[Manufacturer]` decorated with `NTarm64` (ARM64 only, unless the driver
  really is architecture independent).
* Bind by the most specific hardware ID available (for example
  `SD\VID_02D0&PID_4345&FN_1`, an ACPI `_HID`). Every ID the INF matches
  but nobody has tested is listed as **untested** in the README.
* `Provider` identifies this project, never Raspberry Pi Ltd, Microsoft or
  the chip vendor (`Manufacturer` may name the hardware vendor, as Device
  Manager expects).
* Bump `DriverVer` whenever the INF or a binary changes.
* Firmware files the driver loads are installed by the INF (`CopyFiles`) and
  listed in the driver's `fw/WHENCE`.

## Reporting test status

The driver README has a status table, one row per feature, and states the
exact test system: board and revision, SoC stepping, Windows build, UEFI
version and patches, driver version. Use only these words:

| Word | Meaning |
|---|---|
| **works** / **verified** | tried on the named hardware with the named build |
| **untested** | expected to work, nobody has tried |
| **missing** | not implemented |
| **broken** | tried and fails |

Mark anything that was only syntax-checked or not re-run after a change as
such. Copy the summary row to the top-level README driver table and the
ROADMAP.

## Privacy

Before committing logs, traces or screenshots, remove SSIDs, MAC addresses,
IP addresses, host and user names, and serial numbers.
