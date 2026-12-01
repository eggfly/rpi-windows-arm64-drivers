# Building

All drivers in this collection are built from the command line with MSVC and
the WDK (`cl`, `link`, `rc`, `Inf2Cat`); no Visual Studio project or WDK VSIX
is needed. Each driver has its own `build.ps1`; driver-specific options and
output are documented in the driver directory (for example
[`drivers/wifi-cyw43455/docs/BUILD.md`](../drivers/wifi-cyw43455/docs/BUILD.md)).

## Requirements

| Component | Version used |
|---|---|
| Windows 10/11, x64 or ARM64 (the reference build machine is a Windows 11 ARM64 VM) | - |
| Visual Studio 2022 (Community is fine) with **MSVC v143 ARM64 build tools** (`Microsoft.VisualStudio.Component.VC.Tools.ARM64`) | 17.14, MSVC 14.44 |
| Windows SDK | 10.0.26100.0 |
| **Windows Driver Kit** | 10.0.26100 (tested 10.0.26100.6584; files install under `10.0.26100.0`) |
| Windows PowerShell | 5.1 (inbox) |

The WDK is available from Microsoft
(<https://learn.microsoft.com/windows-hardware/drivers/download-the-wdk>) or
`winget install Microsoft.WindowsWDK.10.0.26100`. A quiet install:
`wdksetup.exe /quiet /norestart /ceip off` (about 1.5 minutes, ~1.4 GB).

## Building a driver

From the repository root:

```bat
powershell -NoProfile -ExecutionPolicy Bypass -File drivers\<driver>\build.ps1 -Output C:\build\<driver>
```

Conventions every `build.ps1` follows (see [ADDING_A_DRIVER.md](ADDING_A_DRIVER.md)):

* `-Output <dir>` is **required**. Under Windows PowerShell 5.1,
  `$PSScriptRoot` is empty inside `param()` defaults, so there is no usable
  default. The script locates its sources relative to its own directory.
* Warnings are errors (`/W4 /WX`); a driver must build with zero warnings.
* One subdirectory of `-Output` per driver package (`.sys` + `.inf` + `.cat`
  and any files the INF copies), ready for `pnputil /add-driver`.
* Release builds are unsigned unless `-CertificateThumbprint <SHA1>` is given
  (certificate in `CurrentUser\My` of the build machine).
* The script prints each output file with its size and, for `.sys`, the PE
  machine type (`0xAA64` = ARM64).

General notes:

* `vcvarsall.bat amd64_arm64` (the x64 cross compiler) is used; on an ARM64
  host it runs under x64 emulation. Builds take seconds.
* The WDK header directory is `10.0.26100.0` even for a QFE such as
  `10.0.26100.6584`; keep the default `-SdkVersion` / `-WdkVersion`.
* MSVC messages are localised; on a non-English system informational lines
  are not errors.

## Signing

See [INSTALL.md](INSTALL.md): either sign on the target with the driver's
install script and the certificate from
[`tools/new_test_cert.ps1`](../tools/new_test_cert.ps1), or sign at build time
with `-CertificateThumbprint`.
