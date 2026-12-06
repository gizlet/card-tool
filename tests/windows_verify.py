"""Checks, with e2fsck and debugfs, a card image that
tests/windows_smoke.py changed on Windows.

    E2FS_SBIN=... python3 tests/windows_verify.py DISK.img SUMMARY.json
"""

import hashlib
import json
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import lib  # noqa: E402


def main(disk, summary_path):
    os.makedirs(lib.WORK, exist_ok=True)
    with open(summary_path, encoding="utf-8") as f:
        summary = json.load(f)
    with open(disk, "rb") as f:
        mbr = f.read(512)
    start, sectors = struct.unpack_from("<II", mbr, 446 + 32 + 8)
    off = start * 512
    lib.fsck(disk, off)
    lib.eq(lib.sb_state(disk, off) & 1, 1, "valid flag")
    blocks = int(lib.dumpe2fs_h(disk, off)["Block count"])
    if summary["grown_blocks"]:
        lib.eq(blocks, summary["grown_blocks"], "grown block count")
        lib.check(blocks * 4096 <= sectors * 512, "the filesystem fits partition 3")
        lib.eq(sectors, os.path.getsize(disk) // 512 // 2048 * 2048 - start, "partition 3 fills the disk")
    else:
        lib.eq(blocks, 32768, "block count")
    for rel, digest in summary["files"].items():
        data = lib.cat(disk, "/" + rel, off)
        lib.eq(hashlib.sha256(data).hexdigest(), digest, rel)
    lib.eq(json.loads(lib.cat(disk, "/device/inbox/plan.json", off)), summary["plan"], "plan.json")
    tree = lib.ls_tree(disk, lib.HOME, off)
    for rel in summary["absent"]:
        lib.check(rel[len(lib.HOME) + 1:] not in tree, f"{rel} was removed")
    for name, (mode, uid, gid, size) in lib.ls_tree(disk, "device/inbox", off).items():
        want = 0o40700 if mode & 0o40000 else 0o100600
        lib.eq((mode, uid, gid), (want, 0, 0), f"inbox/{name}")
    print(f"{disk}: e2fsck clean, {len(summary['files'])} files verified, {blocks} blocks")


if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2])
