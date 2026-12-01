# Building wifi-cyw43455

The toolchain (Visual Studio 2022 ARM64 tools, Windows SDK and WDK
10.0.26100) and the general conventions are described in
[`../../../docs/BUILD.md`](../../../docs/BUILD.md). This page covers what is
specific to the Wi-Fi driver.

`build.ps1` checks for these files and stops with a clear message if one is
missing:

| Purpose | Path (`%KITS%` = `C:\Program Files (x86)\Windows Kits\10`) |
|---|---|
| Kernel headers | `%KITS%\Include\10.0.26100.0\km\` (`ntddk.h`, `ndis.h`, `ntddsd.h`, `sddef.h`), `shared\windot11.h` |
| Kernel libraries | `%KITS%\Lib\10.0.26100.0\km\arm64\` (`ntoskrnl.lib`, `hal.lib`, `ndis.lib`, `sdbus.lib`, `BufferOverflowFastFailK.lib`) |
| Inf2Cat | `%KITS%\bin\10.0.26100.0\x86\Inf2Cat.exe` |
| signtool (only with `-CertificateThumbprint`) | `%KITS%\bin\10.0.26100.0\x64\signtool.exe` |

## Build

From the repository root:

```bat
powershell -NoProfile -ExecutionPolicy Bypass -File drivers\wifi-cyw43455\build.ps1 -Output C:\build\wifi-cyw43455
```

Output (`Build` = the `-Output` directory):

| Directory | Contents | Install? |
|---|---|---|
| `Build\cyw43455\` | `cyw43455.sys` (+ `.pdb`), `cyw43455.inf`, `cyw43455.cat`, `fw\*` | **yes** (FN_1) |
| `Build\cyw43455null\` | `cyw43455null.inf`, `cyw43455null.cat` | **yes** (FN_3) |
| `Build\cyw43455sdio\` | `cyw43455sdio.sys` (+ `.pdb`), `.inf`, `.cat` | **no** (optional FN_2 transport, see [DESIGN.md](DESIGN.md)) |

The script prints each file with its size and, for `.sys`, the PE machine
type (`0xAA64` = ARM64).

Parameters:

| Parameter | Meaning |
|---|---|
| `-Output <dir>` | **Required.** Under Windows PowerShell 5.1, `$PSScriptRoot` is empty inside `param()` defaults, so there is no usable default. |
| `-Configuration Debug` | `/Od /DDBG=1` instead of `/O2` |
| `-NoDiag` | compile out the registry diagnostics (`/DCYW_ENABLE_DIAG=0`) |
| `-Analyze` | add `/analyze` (and drop `/WX`) |
| `-KeepWork` | keep `Build\.work\<guid>\` intermediates |
| `-CertificateThumbprint <SHA1>` | sign `.sys` and `.cat` with a certificate from `CurrentUser\My` (`signtool /s My`) |
| `-WdkRoot`, `-SdkVersion`, `-WdkVersion` | override the kit location / versions |

Notes:

* Compiler flags are `/W4 /WX /kernel`: both drivers build with zero
  warnings. `/analyze` warnings were reviewed and are SAL-level or false
  positives in the original code.
* The imports are only `NDIS.SYS`, `ntoskrnl.exe` and `HAL.dll`
  (`sdbus.lib` is a static library; communication with sdbus is by IRP).
  `ExAllocatePool2` needs Windows 10 2004 or later.
* `build.ps1` appends the SHA256 of each `.sys` to its INF before running
  Inf2Cat. Windows deduplicates driver packages by INF content, so this makes
  every rebuild a distinct package.
* `build.ps1` uses `vcvarsall.bat amd64_arm64`, i.e. the x64 cross compiler
  (it runs under x64 emulation on an ARM64 host). The build takes seconds.
* The WDK header directory is `10.0.26100.0` even for a QFE such as
  `10.0.26100.6584`; keep the default `-SdkVersion` / `-WdkVersion`.
* There is no `km\sdbus.h`: `SdBusOpenInterface`, `SDBUS_INTERFACE_STANDARD`
  and `SdBusSubmitRequest` are declared in `km\ntddsd.h`.
* MSVC messages are localised; on a non-English system informational lines
  are not errors.

## Signing

Release builds are unsigned. For test signing either:

* sign on the target with [`tools/install.ps1`](../tools/install.ps1) of this driver (it
  re-signs the `.sys` and regenerates the catalogs with the certificate made by
  [`tools/new_test_cert.ps1`](../../../tools/new_test_cert.ps1) at the repository root), or
* sign at build time with `-CertificateThumbprint` (certificate in
  `CurrentUser\My` of the build machine; then trust its `.cer` on the target).

See [INSTALL.md](INSTALL.md) and the generic
[`../../../docs/INSTALL.md`](../../../docs/INSTALL.md).
