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
    # What put wrote, and the folders it made, are the home user's.
    for rel in summary["files"]:
        if not rel.startswith(lib.HOME + "/"):
            continue
        parts = rel[len(lib.HOME) + 1:].split("/")
        for i in range(1, len(parts) + 1):
            sub = "/".join(parts[:i])
            want = lib.HOME_FILE_MODE if i == len(parts) else lib.HOME_DIR_MODE
            lib.eq(tree[sub][:3], (want, lib.HOME_UID, lib.HOME_GID), f"owner and mode of {sub}")
    apps = lib.ls_tree(disk, "device/packages/apps", off)
    for app, files in summary.get("apps", {}).items():
        for rel, (digest, mode) in files.items():
            st = apps[f"{app}/{rel}"]
            lib.eq((st[0], st[1], st[2]), (0o100000 | mode, 0, 0), f"{app}/{rel}")
            data = lib.cat(disk, f"/device/packages/apps/{app}/{rel}", off)
            lib.eq(hashlib.sha256(data).hexdigest(), digest, f"{app}/{rel}")
        lib.eq(apps[app][0], 0o40755, f"{app} folder")
    for app in summary.get("removed_apps", []):
        lib.check(app not in apps, f"{app} was uninstalled")
    lib.check(not [n for n in apps if n.startswith(".")], f"no staging left: {sorted(apps)}")
    if "runtimes" in summary or summary.get("removed_runtimes"):
        runtimes = lib.ls_tree(disk, "device/packages/runtimes", off)
        for rt, files in summary.get("runtimes", {}).items():
            for rel, (digest, mode) in files.items():
                st = runtimes[f"{rt}/{rel}"]
                lib.eq((st[0], st[1], st[2]), (0o100000 | mode, 0, 0), f"runtimes/{rt}/{rel}")
                data = lib.cat(disk, f"/device/packages/runtimes/{rt}/{rel}", off)
                lib.eq(hashlib.sha256(data).hexdigest(), digest, f"runtimes/{rt}/{rel}")
            lib.eq(runtimes[rt][0], 0o40755, f"runtime {rt} folder")
        for rt in summary.get("removed_runtimes", []):
            lib.check(rt not in runtimes, f"runtime {rt} was removed")
        lib.check(not [n for n in runtimes if n.startswith(".")], f"no runtime staging left: {sorted(runtimes)}")
    if summary.get("origins"):
        origins = json.loads(lib.cat(disk, "/device/store/origins.json", off))
        for app, repo in summary["origins"].items():
            lib.eq(origins[app]["repo"], repo, f"origin of {app}")
        for app, want_assets in summary.get("split_origin_assets", {}).items():
            lib.eq(origins[app].get("assets"), want_assets, f"origin assets of {app}")
        lib.check(not set(summary["removed_apps"]) & set(origins), "no origin for removed apps")
        lib.check(not set(summary.get("removed_runtimes", [])) & set(origins), "no origin for runtimes")
        stars = lib.cat(disk, f"/profiles/{lib.PROFILE}/launcher/inbox-stars", off)
        lib.eq(stars, b"io.gizlet.smoke-one\nio.gizlet.smoke-two\n", "inbox-stars")
    for name, (mode, uid, gid, size) in lib.ls_tree(disk, "device/inbox", off).items():
        want = 0o40700 if mode & 0o40000 else 0o100600
        lib.eq((mode, uid, gid), (want, 0, 0), f"inbox/{name}")
    print(f"{disk}: e2fsck clean, {len(summary['files'])} files and "
          f"{sum(len(f) for f in summary.get('apps', {}).values())} installed files verified, {blocks} blocks")


if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2])
