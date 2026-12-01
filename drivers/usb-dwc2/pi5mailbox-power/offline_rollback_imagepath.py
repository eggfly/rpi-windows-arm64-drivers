#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline rollback of Pi5Mailbox to the driver-store folder it ran from before an update, by
rewriting ONE value in place in the SYSTEM hive: the 16 hex digits of the driver-store folder name
inside Services\\Pi5Mailbox\\ImagePath. The old folder (original signed 0.1.0.16 package) stays in
the driver store after `pnputil /add-driver`, and its folder name has the same length as the new
one, so the file size never changes (works with tools that can only overwrite NTFS file data in
place: no rename, delete, truncate or extend).

    offline_rollback_imagepath.py SYSTEM_copy OLDHASH NEWHASH [--write OUT]

  SYSTEM_copy : a read-only copy of \\Windows\\System32\\config\\SYSTEM taken offline
  OLDHASH/NEWHASH : the 16-hex-digit suffixes of pi5mailbox.inf_arm64_<hash> recorded by
                    install_pi5mailbox_power.ps1 (PI5MBX_RB.TXT on PI5BOOT)
Prints every file offset where UTF-16LE "pi5mailbox.inf_arm64_<NEWHASH>" occurs and the 32 bytes to
write at offset+42 (the hash part). With --write, also writes a patched copy for comparison.
Refuses when the hive base block says the hive is dirty (Sequence1 != Sequence2): then the
SYSTEM.LOG1/LOG2 transaction logs would be replayed over the patch at the next load.
"""
import re, struct, sys

def main(a):
    out = None
    if "--write" in a:
        i = a.index("--write"); out = a[i + 1]; del a[i:i + 2]
    if len(a) != 3:
        sys.exit(__doc__)
    path, old, new = a[0], a[1].lower(), a[2].lower()
    for h in (old, new):
        if not re.fullmatch(r"[0-9a-f]{16}", h):
            sys.exit("hash must be 16 hex digits: %s" % h)
    if old == new:
        sys.exit("old == new")
    d = bytearray(open(path, "rb").read())
    if d[:4] != b"regf":
        sys.exit("not a registry hive")
    seq1, seq2 = struct.unpack_from("<II", d, 4)
    print("hive sequence %d/%d %s" % (seq1, seq2, "clean" if seq1 == seq2 else "DIRTY"))
    if seq1 != seq2:
        sys.exit("dirty hive: logs would be replayed over an in-place patch; do not patch")
    prefix = "pi5mailbox.inf_arm64_".encode("utf-16-le")
    hits = []
    for case in (new, new.upper()):
        pat = prefix + case.encode("utf-16-le")
        start = 0
        while True:
            k = d.find(pat, start)
            if k < 0:
                break
            hits.append((k, case))
            start = k + 2
    oldpat = prefix + old.encode("utf-16-le")
    print("occurrences of the OLD folder name already in the hive: %d" % (d.count(oldpat) + d.count(prefix + old.upper().encode("utf-16-le"))))
    if not hits:
        sys.exit("NEW folder name not found: nothing to do (already rolled back?)")
    for k, case in sorted(set(hits)):
        ctx = d[max(0, k - 120):k + 2 * 60].decode("utf-16-le", "replace")
        repl = (old if case == new else old.upper()).encode("utf-16-le")
        print("offset 0x%x (+42 = 0x%x): write %s" % (k, k + len(prefix), repl.hex()))
        print("   context: ...%s..." % ctx.replace("\x00", " "))
        d[k + len(prefix):k + len(prefix) + 32] = repl
    print("expected: exactly one hit, in a value whose context reads \\SystemRoot\\System32\\DriverStore\\"
          "FileRepository\\pi5mailbox.inf_arm64_<hash>\\Pi5Mailbox.sys. More hits = check each before writing.")
    if out:
        open(out, "wb").write(d)
        print("patched copy: %s" % out)

if __name__ == "__main__":
    main(sys.argv[1:])
