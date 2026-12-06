"""Turns a raw disk image into a fixed VHD and back, so that Windows can
attach it as a disk (\\\\.\\PhysicalDriveN). A fixed VHD is the raw disk
followed by a 512-byte footer.

    python tests/vhd.py add RAW.img OUT.vhd SIZE   # pads RAW to SIZE bytes
    python tests/vhd.py strip IN.vhd               # in place: drops the footer
"""

import os
import struct
import sys
import time
import uuid


def geometry(size):
    """CHS geometry, as the VHD specification computes it."""
    total = min(size // 512, 65535 * 16 * 255)
    if total >= 65535 * 16 * 63:
        spt, heads = 255, 16
        cth = total // spt
    else:
        spt = 17
        cth = total // spt
        heads = max((cth + 1023) // 1024, 4)
        if cth >= heads * 1024 or heads > 16:
            spt, heads = 31, 16
            cth = total // spt
        if cth >= heads * 1024:
            spt, heads = 63, 16
            cth = total // spt
    return cth // heads, heads, spt


def footer(size):
    cyl, heads, spt = geometry(size)
    f = bytearray(512)
    f[0:8] = b"conectix"
    struct.pack_into(">IIQ", f, 8, 2, 0x00010000, 0xFFFFFFFFFFFFFFFF)
    struct.pack_into(">I", f, 24, int(time.time()) - 946684800)
    f[28:32] = b"gzlc"
    struct.pack_into(">I", f, 32, 0x00010000)
    f[36:40] = b"Wi2k"
    struct.pack_into(">QQHBBI", f, 40, size, size, cyl, heads, spt, 2)
    f[68:84] = uuid.uuid4().bytes
    struct.pack_into(">I", f, 64, (~sum(f)) & 0xFFFFFFFF)
    return bytes(f)


def add(raw, out, size):
    if os.path.getsize(raw) > size or size % 512:
        sys.exit("bad size")
    with open(raw, "rb") as src, open(out, "wb") as dst:
        while True:
            b = src.read(1 << 22)
            if not b:
                break
            dst.write(b)
        dst.truncate(size)
        dst.seek(size)
        dst.write(footer(size))


def strip(vhd):
    size = os.path.getsize(vhd) - 512
    with open(vhd, "r+b") as f:
        f.seek(size)
        if f.read(8) != b"conectix":
            sys.exit("no VHD footer")
        f.truncate(size)


if __name__ == "__main__":
    if sys.argv[1] == "add":
        add(sys.argv[2], sys.argv[3], int(sys.argv[4]))
    elif sys.argv[1] == "strip":
        strip(sys.argv[2])
    else:
        sys.exit(__doc__)
