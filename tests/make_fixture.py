"""Writes the whole-disk image the Windows CI job tests against.

    E2FS_SBIN=... python3 tests/make_fixture.py OUT.img

The card's layout (MBR, partition 3 at LBA 688128) with a 128 MiB data
filesystem made like the released image's, a profile, and a home folder
holding names Windows cannot take as they are (a colon, device names, two
names that differ only in case), a symbolic link and a FIFO.
"""

import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import lib  # noqa: E402


def main(out):
    os.makedirs(lib.WORK, exist_ok=True)
    fs = lib.path("fixture-fs.img")
    lib.mkfs(fs, 128 * lib.MiB)
    files = {"upper.txt": b"upper A\n", "lower.txt": b"lower a\n", "colon.txt": b"half past twelve\n"}
    for name, data in files.items():
        with open(lib.path(name), "wb") as f:
            f.write(data)
    case = f"/{lib.HOME}/Case"
    devices = f"/{lib.HOME}/Devices"
    lib.debugfs(fs, [
        f"mkdir {case}",
        f"write {lib.path('upper.txt')} {case}/A.txt",
        f"write {lib.path('lower.txt')} {case}/a.txt",
        f"write {lib.path('colon.txt')} \"{case}/12:30 note.txt\"",
        f"symlink {case}/link /device",
        f"cd {case}",
        "mknod fifo p",
        # Device names Windows keeps, which get must rename.
        f"mkdir {devices}",
        f"write {lib.path('upper.txt')} \"{devices}/CONIN$\"",
        f"write {lib.path('upper.txt')} \"{devices}/COM¹.txt\"",
        f"write {lib.path('upper.txt')} \"{devices}/con .txt\"",
    ], write=True)
    lib.fsck(fs)
    lib.make_disk(out, fs, lib.P3_START * 512 + 128 * lib.MiB)
    os.remove(fs)
    print(f"wrote {out}")


if __name__ == "__main__":
    main(sys.argv[1])
