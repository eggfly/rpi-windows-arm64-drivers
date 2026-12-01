# Pi5Mailbox power-control extension (optional)

`pi5-mailbox-power-control.patch` applies to damian5466/rpi5-windows-drivers
(`pi5-mailbox`, commit `af8e989`, which is the source of the deployed
`Pi5Mailbox.sys` 0.1.0.16, SHA256 `8398c7e7…2ec25e`). Licence of the patched
files: BSD-2-Clause-Patent (theirs).

It adds `IOCTL_PI5_MAILBOX_POWER_CONTROL` (0x854): kernel-mode callers only,
firmware device id **3 (USB HCD) only**, Set (tag 0x28001, state 0/1, no
"wait" bit, like Linux) and Get (tag 0x20001). It goes through Pi5Mailbox's
existing lock (5 s), transport timeout and reply-ID check; on a transport
timeout Pi5Mailbox faults itself (sticky until reboot: RTC and EDID queries
fail, nothing hangs). INF version bumped to 0.1.0.17.

Why: Pi5Mailbox owns the VideoCore mailbox until reboot and has no
power-domain operation or raw tag path; a second driver touching the mailbox
registers would steal or inject replies. Going through Pi5Mailbox is the only
safe way to switch the domain from Windows.

Consumer: `dwc2hcd` with `Parameters\PowerOnViaMailbox = 1` (see
`../src/power.c`). Build: `build.ps1 -Driver pi5-mailbox` of that repository
with the patch applied. Rollback: reinstall the original 0.1.0.16 package
(`pnputil /add-driver <orig>\pi5mailbox.inf /install`, or roll back in
Device Manager) and reboot.

## Install with an offline rollback path (2026-12-01)

Pi5Mailbox is boot-start (`StartType 0`, `ServiceBinary %13%`, i.e. it runs from its
driver-store folder). The deployed 0.1.0.16 (`8398c7e7…`) is the upstream release build
(embedded signature, different MSVC: it has an extra `fothk` section); 0.1.0.17 is built
locally. A local rebuild of the unpatched `af8e989` source with the same toolchain
(`b405601f…`) differs from 0.1.0.17 only in one dispatch region and one appended function
(disassembly diff); `.data`, `INIT` and `.reloc` are identical.

- `install_pi5mailbox_power.ps1 -Dir <0.1.0.17 dir> -Boot P:\` (elevated): refuses unless the
  running binary is 0.1.0.16 and test signing is on, embeds the test signature (winload checks
  boot drivers by embedded signature), installs with `pnputil` (the original package and folder
  stay in the store), verifies that `ImagePath` moved to a new `pi5mailbox.inf_arm64_<hash>`
  folder, and writes `PI5MBX_RB.TXT` (old/new folder, hashes) to PI5BOOT and `C:\pi5setup\usb`.
  `-Rollback` puts `ImagePath` back online (reboot afterwards).
- Offline rollback when Windows no longer boots: `offline_rollback_imagepath.py <SYSTEM copy>
  <OLDHASH> <NEWHASH>` prints the one 32-byte in-place write in `\Windows\System32\config\SYSTEM`
  that points `ImagePath` back at the original folder (same length, file size unchanged). It
  refuses a dirty hive (sequence numbers differ).
