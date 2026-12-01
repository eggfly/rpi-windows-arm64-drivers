# Installing (generic test-signing flow)

All drivers in this collection are **test-signed only**. This page covers the
steps every driver shares; then follow the driver's own notes:

| Driver | Driver-specific install notes |
|---|---|
| Wi-Fi CYW43455 | [`drivers/wifi-cyw43455/docs/INSTALL.md`](../drivers/wifi-cyw43455/docs/INSTALL.md) |

Commands are run elevated, from the root of a checkout of this repository on
the target.

## 1. Firmware

Boot Windows 11 ARM64 with [rpi5-uefi](https://github.com/damian5466/rpi5-uefi).
Some drivers need the patch in [`uefi/`](../uefi/README.md) (the Wi-Fi driver
does: without it the chip is never enumerated on BCM2712 D0). The driver's
README says whether it does.

## 2. Prepare Windows

1. **Fast Startup off** (`powercfg /h off`, or Control Panel), so that a
   "shutdown" really powers peripherals down and the next boot starts clean.
2. **Secure Boot off and test signing on**:

   ```bat
   bcdedit /set testsigning on
   ```

   then reboot. The desktop shows a "Test Mode" watermark.

## 3. Test certificate

Once per target:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File tools\new_test_cert.ps1
```

[`tools/new_test_cert.ps1`](../tools/new_test_cert.ps1) creates a self-signed
code-signing certificate (default subject `CN=CYW43455 Test Driver Signing`,
`-Subject` to change it) in `LocalMachine\My` and trusts it in `Root` and
`TrustedPublisher`. A driver's install script uses it to sign the `.sys` and
the regenerated catalogs on the target.

Alternative: run it on the build machine with `-KeyStore CurrentUser`, pass
the printed thumbprint to the driver's `build.ps1 -CertificateThumbprint`, and
import the exported `.cer` into `LocalMachine\Root` and
`LocalMachine\TrustedPublisher` on the target.

## 4. Install the driver

Copy the driver's build output (the `-Output` directory of its `build.ps1`) to
the target and run the driver's install script, or use `pnputil` directly:

```bat
pnputil /add-driver C:\build\<driver>\<package>\<name>.inf /install
```

Check the result in Device Manager or with
`Get-PnpDevice | ? Problem -ne 0 | ft Status,Problem,InstanceId`.

## 5. Clean up

Uninstall with the driver's script (or `pnputil /delete-driver oemNN.inf
/uninstall`), then `tools\new_test_cert.ps1 -Remove` and
`bcdedit /set testsigning off`. The test certificate's private key lets anyone
who holds it sign kernel code that the machine loads while test signing is on;
remove it when you are done.

## Verification status of the helper scripts

`tools/new_test_cert.ps1` and `drivers/wifi-cyw43455/tools/install.ps1` have
only been syntax-checked in their published form; the bring-up used
equivalent manual steps. Reports of a clean run (or a failure) are welcome.
