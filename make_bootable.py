#!/usr/bin/env python3
"""Set Magic Lantern's boot flags on an exFAT card (same bytes as src/bootflags.c).

  make_bootable.py check FILE_OR_DEVICE              read-only report
  make_bootable.py write FILE_OR_DEVICE BACKUP_FILE  back up, write, read back and compare

The device is the exFAT PARTITION (e.g. /dev/rdisk4s1), unmounted, not the whole disk.
"""
import os, struct, sys

SEC, N = 512, 24            # main boot region (12 sectors) + backup boot region (12)
FLAGS = ((130, b"EOS_DEVELOP"), (122, b"BOOTDISK"))

def checksum(region):
    c = 0
    for i, b in enumerate(region[:SEC * 11]):
        if i not in (106, 107, 112):
            c = (((c << 31) | (c >> 1)) + b) & 0xFFFFFFFF
    return struct.pack("<I", c) * (SEC // 4)

def validate(d):
    assert len(d) == SEC * N, "short read"
    for r in (d[:SEC * 12], d[SEC * 12:]):
        assert r[3:11] == b"EXFAT   " and r[510:512] == b"\x55\xaa", "not an exFAT boot sector"
        assert r[108] == 9, "not 512-byte sectors"
        assert r[SEC * 11:] == checksum(r), "existing boot checksum is wrong, refusing"

def patched(d):
    out = b""
    for r in (d[:SEC * 12], d[SEC * 12:]):
        r = bytearray(r)
        for off, s in FLAGS:
            r[off:off + len(s)] = s
        r[SEC * 11:] = checksum(r)
        out += bytes(r)
    return out

def flagged(d):
    return all(d[b + o:b + o + len(s)] == s for b in (0, SEC * 12) for o, s in FLAGS)

def read(p):
    with open(p, "rb", buffering=0) as f:
        return f.read(SEC * N)

def main():
    mode, path = sys.argv[1], sys.argv[2]
    d = read(path)
    validate(d)
    print("exFAT OK, checksums OK, boot flags:", "SET" if flagged(d) else "not set")
    if mode != "write" or flagged(d):
        return
    with open(sys.argv[3], "xb") as f:      # never overwrite an earlier backup
        f.write(d)
    new = patched(d)
    validate(new)
    with open(path, "r+b", buffering=0) as f:
        assert f.write(new) == len(new), "short write"
        os.fsync(f.fileno()) if os.path.isfile(path) else None
    back = read(path)
    assert back == new, "READ-BACK MISMATCH, restore from backup"
    print("boot flags written and verified")

main()
