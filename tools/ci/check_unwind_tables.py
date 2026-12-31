#!/usr/bin/env python3
"""Fails when an ELF file's unwind lookup table (.eh_frame_hdr) is out of order for libgcc (cmake/linux_ltext.ld).

    check_unwind_tables.py FILE...
"""
import struct
import sys

PT_GNU_EH_FRAME = 0x6474E550


def table(path):
    with open(path, "rb") as f:
        head = f.read(64)
        if head[:6] != b"\x7fELF\x02\x01":
            raise SystemExit(f"{path}: not a 64-bit little-endian ELF file")
        phoff = struct.unpack_from("<Q", head, 32)[0]
        phentsize, phnum = struct.unpack_from("<HH", head, 54)
        for i in range(phnum):
            f.seek(phoff + i * phentsize)
            ph = f.read(phentsize)
            if struct.unpack_from("<I", ph)[0] != PT_GNU_EH_FRAME:
                continue
            f.seek(struct.unpack_from("<Q", ph, 8)[0])
            hdr = f.read(12)
            # version 1, pc-relative frame pointer, 4-byte count, 4-byte signed entries relative to the header
            if hdr[:4] != bytes.fromhex("011b033b"):
                raise SystemExit(f"{path}: unexpected .eh_frame_hdr encoding {hdr[:4].hex()}")
            count = struct.unpack_from("<I", hdr, 8)[0]
            data = f.read(8 * count)
            return [struct.unpack_from("<i", data, 8 * n)[0] for n in range(count)]
    raise SystemExit(f"{path}: no .eh_frame_hdr")


def main(paths):
    failed = False
    for path in paths:
        starts = table(path)
        breaks = sum(b < a for a, b in zip(starts, starts[1:]))
        print(f"{path}: {len(starts)} unwind entries, {'out of order' if breaks else 'sorted'}")
        failed |= breaks > 0
    if failed:
        raise SystemExit("unwind table out of order: C++ exceptions would terminate the game (cmake/linux_ltext.ld)")


if __name__ == "__main__":
    main(sys.argv[1:])
