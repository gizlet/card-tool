"""Runs gizlet-card.exe on Windows against the image tests/make_fixture.py
writes: an image file, or that image attached as a disk.

    python tests/windows_smoke.py --exe gizlet-card.exe --device PATH
        --offset BYTES --work DIR --summary OUT.json [--grow]

Only the Python standard library. Writes OUT.json describing what the card
must hold afterwards; tests/windows_verify.py checks that on Linux with
e2fsck and debugfs.
"""

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
import zipfile

PROFILE = "0123456789abcdef"
HOME = f"profiles/{PROFILE}/home"
UUID = "cef58f4f-a7a3-40ac-9cb3-bd8d89aab65f"


class Card:
    def __init__(self, exe, device, offset):
        self.exe, self.device, self.offset = exe, device, offset

    def base(self, offset=True):
        return [self.exe, "--device", self.device] + \
            (["--offset", str(self.offset)] if offset else [])

    def run(self, op, args=None, ok=True, offset=True):
        cmd = self.base(offset) + [op] + ([json.dumps(args)] if args is not None else [])
        p = subprocess.run(cmd, capture_output=True)
        out = p.stdout.decode("utf-8")
        lines = out.splitlines()
        if len(lines) != 1:
            fail(f"{op}: expected one line, got {out!r} {p.stderr!r}")
        r = json.loads(lines[0])
        if p.returncode != (0 if r["ok"] else 1):
            fail(f"{op}: exit code {p.returncode} for {r}")
        if ok and not r["ok"]:
            fail(f"{op} {args}: {r['error']}")
        print(f"{op}: {json.dumps(r, ensure_ascii=False)[:300]}", flush=True)
        return r.get("result") if r["ok"] else r["error"]

    def serve(self, requests):
        text = "".join(json.dumps(dict(r, id=i + 1)) + "\n" for i, r in enumerate(requests))
        p = subprocess.run(self.base() + ["serve"], input=text.encode(), capture_output=True)
        if p.returncode != 0:
            fail(f"serve exited {p.returncode}: {p.stderr!r}")
        events = [json.loads(l) for l in p.stdout.decode("utf-8").splitlines()]
        progress = [e for e in events if "progress" in e]
        results = [e for e in events if "progress" not in e]
        if [e["id"] for e in results] != list(range(1, len(requests) + 1)):
            fail(f"serve: responses {results}")
        for e in results:
            if not e["ok"]:
                fail(f"serve: {e}")
        print(f"serve: {len(results)} responses, {len(progress)} progress events", flush=True)
        return [e["result"] for e in results], progress


def fail(msg):
    print(f"FAIL: {msg}", flush=True)
    sys.exit(1)


def expect(cond, msg):
    if not cond:
        fail(msg)


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def write_random(path, size):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(os.urandom(size))
    return sha256(path)


def write_package(path, size):
    """A stored zip (a handheld package as far as info can tell) of `size` bytes or a little more."""
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with zipfile.ZipFile(path, "w", zipfile.ZIP_STORED) as z:
        z.writestr("manifest.json", b"{}")
        z.writestr("bin/", b"")
        z.writestr("bin/data", os.urandom(size))
    return sha256(path), size + 2


def write_runtime_package(path, runtime_id, version):
    """A Schema 3 runtime .gzl with rootfs and no entry."""
    files = {"runtime.sqfs": (b"hsqs" + os.urandom(8192), 0o644),
             "manifest.json": (json.dumps({"schema": 3, "kind": "runtime", "id": runtime_id,
                                           "name": "Smoke Runtime", "version": version, "tier": "lite",
                                           "target": "aarch64-unknown-linux-gnu",
                                           "rootfs": "runtime.sqfs",
                                           "mount_names": ["runtime.sqfs"]}).encode(), 0o644)}
    sums = "".join(f"{hashlib.sha256(d).hexdigest()}  {n}\n" for n, (d, m) in files.items())
    files["CHECKSUMS"] = (sums.encode(), 0o644)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with zipfile.ZipFile(path, "w") as z:
        for n, (d, m) in files.items():
            zi = zipfile.ZipInfo(n, date_time=(2026, 12, 7, 0, 0, 0))
            zi.create_system = 3
            zi.external_attr = (0o100000 | m) << 16
            zi.compress_type = zipfile.ZIP_DEFLATED
            z.writestr(zi, d)
    want = {n: [hashlib.sha256(d).hexdigest(), 0o644] for n, (d, m) in files.items()}
    with open(path, "rb") as f:
        return f.read(), want


def write_app_package(path, app, version, extra_mf=None):
    """A .gzl the handheld installs: Unix modes, manifest.json, CHECKSUMS.
    Returns its bytes, {path: (sha256, mode once installed)} and the bytes
    of its files."""
    mf = {"id": app, "name": "Smoke", "version": version,
          "tier": "lite", "target": "aarch64-unknown-linux-gnu",
          "entry": "bin/run"}
    if extra_mf:
        mf.update(extra_mf)
    files = {"bin/run": (b"#!/bin/sh\necho " + version.encode() + b"\n", 0o644),
             "lib/data.bin": (os.urandom(300000), 0o600),
             "tool": (b"tool", 0o755),
             "docs/读我.txt": ("你好".encode(), 0o644),
             "manifest.json": (json.dumps(mf).encode(), 0o644)}
    sums = "".join(f"{hashlib.sha256(d).hexdigest()}  {n}\n" for n, (d, m) in files.items())
    files["CHECKSUMS"] = (sums.encode(), 0o644)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with zipfile.ZipFile(path, "w") as z:
        for n, (d, m) in files.items():
            zi = zipfile.ZipInfo(n, date_time=(2026, 12, 7, 0, 0, 0))
            zi.create_system = 3
            zi.external_attr = (0o100000 | m) << 16
            zi.compress_type = zipfile.ZIP_DEFLATED
            z.writestr(zi, d)
    want = {n: [hashlib.sha256(d).hexdigest(), 0o755 if m & 0o111 or n == "bin/run" else 0o644]
            for n, (d, m) in files.items()}
    with open(path, "rb") as f:
        return f.read(), want, sum(len(d) for d, m in files.values())


def write_asset_pack(path, app, name, mount, asset_files):
    """A .gzla companion asset pack with asset.json and CHECKSUMS."""
    meta = {"schema": 1, "id": app, "name": name}
    if mount:
        meta["mount"] = mount
    files = dict(asset_files)
    files["asset.json"] = (json.dumps(meta).encode(), 0o644)
    sums = "".join(f"{hashlib.sha256(d).hexdigest()}  {n}\n" for n, (d, m) in files.items())
    sums_bytes = sums.encode()
    files["CHECKSUMS"] = (sums_bytes, 0o644)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with zipfile.ZipFile(path, "w") as z:
        for n, (d, m) in files.items():
            zi = zipfile.ZipInfo(n, date_time=(2026, 12, 7, 0, 0, 0))
            zi.create_system = 3
            zi.external_attr = (0o100000 | m) << 16
            zi.compress_type = zipfile.ZIP_DEFLATED
            z.writestr(zi, d)
    want = {}
    for n, (d, m) in asset_files.items():
        mp = f"{mount}/{n}" if mount else n
        want[mp] = [hashlib.sha256(d).hexdigest(), 0o755 if m & 0o111 else 0o644]
    want[f".gizlet/assets/{name}.CHECKSUMS"] = [hashlib.sha256(sums_bytes).hexdigest(), 0o644]
    with open(path, "rb") as f:
        return f.read(), want


def install_tests(card, work, summary):
    """install and uninstall: apps straight into device/packages/apps."""
    origin = {"repo": "github.com/gizlet/smoke", "repository_id": 1, "channel": "stable"}
    summary["apps"], summary["removed_apps"], summary["origins"] = {}, [], {}
    summary["runtimes"], summary["removed_runtimes"], summary["runtime_origins"] = {}, [], {}
    rt_origin = {"repo": "github.com/gizlet/smoke-rt", "repository_id": 2, "channel": "stable"}
    rt_pkg = os.path.join(work, "apps", "io.gizlet.smoke-rt.gzl")
    rt_data, rt_want = write_runtime_package(rt_pkg, "io.gizlet.smoke-rt", "1.0.0")
    r = card.run("install", {"app": "io.gizlet.smoke-rt", "src": rt_pkg, "size": len(rt_data),
                             "sha256": hashlib.sha256(rt_data).hexdigest(), "origin": rt_origin})
    expect((r["id"], r["version"], r["files"], r["replaced"], r["starred"]) ==
           ("io.gizlet.smoke-rt", "1.0.0", 3, None, False), f"install runtime: {r}")
    summary["runtimes"]["io.gizlet.smoke-rt"] = rt_want
    summary["runtime_origins"]["io.gizlet.smoke-rt"] = rt_origin["repo"]
    for app, version in (("io.gizlet.smoke-one", "1.0.0"), ("io.gizlet.smoke-two", "2.0.0")):
        pkg = os.path.join(work, "apps", app + ".gzl")
        extra_mf = {"schema": 3, "kind": "app", "runtimes": ["github.com/gizlet/smoke-rt"]} if app.endswith("two") else None
        data, want, _ = write_app_package(pkg, app, version, extra_mf=extra_mf)
        r = card.run("install", {"app": app, "src": pkg, "size": len(data),
                                 "sha256": hashlib.sha256(data).hexdigest(),
                                 "origin": origin if app.endswith("one") else None, "favorite": True})
        expect((r["id"], r["version"], r["files"], r["replaced"], r["starred"]) ==
               (app, version, 6, None, True), f"install {app}: {r}")
        summary["apps"][app] = want
    summary["origins"]["io.gizlet.smoke-one"] = origin["repo"]
    expect(card.run("uninstall", {"app": "io.gizlet.smoke-rt", "kind": "runtime"}, ok=False)["code"] == "invalid",
           "referenced runtime uninstall rejected")
    # An update, in serve, where the request number and the app's ID differ.
    pkg = os.path.join(work, "apps", "one-1.1.0.gzl")
    data, want, total = write_app_package(pkg, "io.gizlet.smoke-one", "1.1.0")
    results, progress = card.serve([
        {"op": "install", "app": "io.gizlet.smoke-one", "src": pkg, "size": len(data),
         "sha256": hashlib.sha256(data).hexdigest(), "origin": origin},
        {"op": "uninstall", "app": "io.gizlet.smoke-two"},
        {"op": "uninstall", "app": "io.gizlet.smoke-two"},
        {"op": "info"},
    ])
    expect((results[0]["id"], results[0]["replaced"]) == ("io.gizlet.smoke-one", "1.0.0"),
           f"update: {results[0]}")
    expect(results[1] == {"removed": True} and
           results[2] == {"removed": False},
           f"uninstall: {results[1:3]}")
    expect(progress, "install progress")
    summary["apps"]["io.gizlet.smoke-one"] = want
    del summary["apps"]["io.gizlet.smoke-two"]
    summary["removed_apps"].append("io.gizlet.smoke-two")
    pkgs = {p["id"]: p for p in results[3]["packages"]}
    expect(set(pkgs) == {"io.gizlet.smoke-one", "io.gizlet.smoke-rt"} and
           pkgs["io.gizlet.smoke-one"]["bytes"] == total and
           pkgs["io.gizlet.smoke-rt"]["dependents"] == [],
           f"info packages: {[(p['id'], p['bytes']) for p in pkgs.values()]}, {total} bytes expected")
    expect(results[3]["boot_profile"] == PROFILE, f"boot_profile: {results[3]['boot_profile']}")
    expect(results[3]["origins"]["io.gizlet.smoke-one"]["version"] == "1.1.0", "origin")
    expect(card.run("uninstall", {"app": "io.gizlet.smoke-rt", "kind": "runtime"}) == {"removed": True},
           "explicit runtime uninstall")
    del summary["runtimes"]["io.gizlet.smoke-rt"]
    summary["removed_runtimes"].append("io.gizlet.smoke-rt")

    # Schema 4 split-asset install followed by reuse: true update on Windows.
    split_app = "io.gizlet.smoke-split"
    split_origin = {"repo": "gizlet.io/alice/smoke-split", "repository_id": 3, "channel": "stable"}
    gzla_path = os.path.join(work, "apps", f"{split_app}-assets-common.gzla")
    gzla_data, gzla_want = write_asset_pack(gzla_path, split_app, "common", "assets", {
        "game.pak": (os.urandom(120000), 0o644),
        "tools/run.sh": (b"#!/bin/sh\necho ok\n", 0o755),
    })
    gzla_sha = hashlib.sha256(gzla_data).hexdigest()
    split_assets_mf = [{"name": "common", "mount": "assets", "size": len(gzla_data), "sha256": gzla_sha}]
    split_v1_path = os.path.join(work, "apps", f"{split_app}-1.0.0.gzl")
    split_v1, _, _ = write_app_package(split_v1_path, split_app, "1.0.0",
                                       extra_mf={"schema": 4, "kind": "app", "assets": split_assets_mf})
    r = card.run("install", {
        "app": split_app, "src": split_v1_path, "size": len(split_v1),
        "sha256": hashlib.sha256(split_v1).hexdigest(), "origin": split_origin,
        "assets": [{"name": "common", "mount": "assets", "size": len(gzla_data),
                    "sha256": gzla_sha, "src": gzla_path}],
    })
    expect((r["id"], r["version"], r["replaced"]) == (split_app, "1.0.0", None), f"split v1: {r}")
    split_v2_path = os.path.join(work, "apps", f"{split_app}-1.1.0.gzl")
    split_v2, split_v2_want, _ = write_app_package(split_v2_path, split_app, "1.1.0",
                                                   extra_mf={"schema": 4, "kind": "app", "assets": split_assets_mf})
    r2 = card.run("install", {
        "app": split_app, "src": split_v2_path, "size": len(split_v2),
        "sha256": hashlib.sha256(split_v2).hexdigest(), "origin": split_origin,
        "assets": [{"name": "common", "mount": "assets", "size": len(gzla_data),
                    "sha256": gzla_sha, "reuse": True}],
    })
    expect((r2["id"], r2["version"], r2["replaced"]) == (split_app, "1.1.0", "1.0.0"), f"split reuse v2: {r2}")
    combined_want = dict(split_v2_want)
    combined_want.update(gzla_want)
    summary["apps"][split_app] = combined_want
    summary["origins"][split_app] = split_origin["repo"]
    summary["split_origin_assets"] = {split_app: split_assets_mf}

    # Schema 5 install (unhosted slot + omitted optional DLC), then asset_add, info, asset_remove, asset_add.
    s5_app = "io.gizlet.smoke-s5"
    s5_origin = {"repo": "github.com/gizlet/smoke-s5", "repository_id": 4, "channel": "stable"}
    dlc_path = os.path.join(work, "apps", f"{s5_app}-assets-zh-patch.gzla")
    dlc_data, dlc_want = write_asset_pack(dlc_path, s5_app, "zh-patch", "patches/zh", {
        "ui.dat": (os.urandom(32000), 0o644),
    })
    dlc_sha = hashlib.sha256(dlc_data).hexdigest()
    s5_slots = [
        {"name": "gamedata", "kind": "dir", "mount": "", "download": False, "required": True},
        {"name": "zh-patch", "kind": "dir", "mount": "patches/zh", "download": True, "required": False,
         "size": len(dlc_data), "sha256": dlc_sha},
    ]
    s5_path = os.path.join(work, "apps", f"{s5_app}-0.1.0.gzl")
    s5_data, s5_want, _ = write_app_package(s5_path, s5_app, "0.1.0",
                                            extra_mf={"schema": 5, "kind": "app", "assets": s5_slots})
    r = card.run("install", {
        "app": s5_app, "src": s5_path, "size": len(s5_data),
        "sha256": hashlib.sha256(s5_data).hexdigest(), "origin": s5_origin,
    })
    expect((r["id"], r["version"], r["replaced"]) == (s5_app, "0.1.0", None), f"s5 install: {r}")
    s5_pkg = [p for p in card.run("info")["packages"] if p["id"] == s5_app][0]
    expect(s5_pkg.get("installed_assets") == [], f"s5 info before dlc: {s5_pkg}")
    r_add = card.run("asset_add", {
        "app": s5_app,
        "asset": {"name": "zh-patch", "mount": "patches/zh", "size": len(dlc_data),
                  "sha256": dlc_sha, "src": dlc_path},
    })
    expect((r_add["id"], r_add["name"], r_add["replaced"]) == (s5_app, "zh-patch", False), f"asset_add: {r_add}")
    r_rm = card.run("asset_remove", {"app": s5_app, "name": "zh-patch"})
    expect(r_rm["removed"] is True, f"asset_remove: {r_rm}")
    r_add2 = card.run("asset_add", {
        "app": s5_app,
        "asset": {"name": "zh-patch", "mount": "patches/zh", "size": len(dlc_data),
                  "sha256": dlc_sha, "path": dlc_path},
    })
    expect((r_add2["id"], r_add2["name"], r_add2["replaced"]) == (s5_app, "zh-patch", False), f"asset_add2: {r_add2}")
    s5_pkg2 = [p for p in card.run("info")["packages"] if p["id"] == s5_app][0]
    expect(s5_pkg2.get("installed_assets") == ["zh-patch"], f"s5 info after dlc: {s5_pkg2}")
    s5_combined = dict(s5_want)
    s5_combined.update(dlc_want)
    summary["apps"][s5_app] = s5_combined
    summary["origins"][s5_app] = s5_origin["repo"]
    summary["split_origin_assets"][s5_app] = [
        {"name": "zh-patch", "mount": "patches/zh", "size": len(dlc_data), "sha256": dlc_sha}
    ]


def open_handle(device, write):
    """The device opened as Gizlet.FlashHelper opens a card, inheritable."""
    import ctypes
    from ctypes import wintypes
    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    k32.CreateFileW.restype = wintypes.HANDLE
    k32.CreateFileW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, ctypes.c_void_p,
                                wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]
    k32.SetHandleInformation.argtypes = [wintypes.HANDLE, wintypes.DWORD, wintypes.DWORD]
    k32.CloseHandle.argtypes = [wintypes.HANDLE]
    disk = device.startswith("\\\\.\\")
    # FILE_FLAG_NO_BUFFERING | FILE_FLAG_WRITE_THROUGH for a disk, as the helper; FILE_ATTRIBUTE_NORMAL else.
    flags = 0x20000000 | 0x80000000 if disk else 0x80
    access = 0x80000000 | (0x40000000 if write else 0)
    h = k32.CreateFileW(device, access, 3, None, 3, flags, None)
    if not h or h == wintypes.HANDLE(-1).value:
        fail(f"CreateFileW {device}: error {ctypes.get_last_error()}")
    if not k32.SetHandleInformation(h, 1, 1):
        fail(f"SetHandleInformation: error {ctypes.get_last_error()}")
    return h, lambda: k32.CloseHandle(h)


def run_handle(exe, handle, offset, op, args=None):
    """gizlet-card given an inherited handle (only that one: handle_list)."""
    cmd = [exe, "--handle", str(handle), "--offset", str(offset), op] + \
        ([json.dumps(args)] if args is not None else [])
    si = subprocess.STARTUPINFO(lpAttributeList={"handle_list": [handle]})
    p = subprocess.run(cmd, capture_output=True, startupinfo=si)
    lines = p.stdout.decode("utf-8").splitlines()
    if len(lines) != 1:
        fail(f"--handle {op}: {p.stdout!r} {p.stderr!r}")
    r = json.loads(lines[0])
    print(f"--handle {op}: {json.dumps(r, ensure_ascii=False)[:300]}", flush=True)
    return r


def handle_tests(card, work, summary):
    """--handle: the card as an inherited handle, read/write and read-only."""
    src = os.path.join(work, "handle", "via-handle.txt")
    digest = write_random(src, 4097)
    h, close = open_handle(card.device, write=True)
    try:
        r = run_handle(card.exe, h, card.offset, "open")
        expect(r["ok"] and (r["result"]["state"], r["result"]["writable"]) == ("clean", True), f"--handle open: {r}")
        r = run_handle(card.exe, h, card.offset, "put", {"src": src, "path": HOME})
        expect(r["ok"] and r["result"]["files"] == 1, f"--handle put: {r}")
        # The handle stays the parent's: a second process uses it again.
        r = run_handle(card.exe, h, card.offset, "check")
        expect(r["ok"] and r["result"]["ok"] is True, f"--handle check: {r}")
    finally:
        close()
    summary["files"][f"{HOME}/via-handle.txt"] = digest
    h, close = open_handle(card.device, write=False)
    try:
        r = run_handle(card.exe, h, card.offset, "open")
        expect(r["ok"] and r["result"]["writable"] is False, f"--handle read-only open: {r}")
        r = run_handle(card.exe, h, card.offset, "rm", {"path": HOME + "/via-handle.txt"})
        expect(not r["ok"] and r["error"]["code"] == "forbidden", f"--handle read-only rm: {r}")
    finally:
        close()
    p = subprocess.run([card.exe, "--handle", str(0x7ffffffc), "open"], capture_output=True)
    r = json.loads(p.stdout)
    expect(not r["ok"] and r["error"]["code"] == "invalid", f"--handle not inherited: {r}")


def main():
    # The Windows console's code page cannot print the Chinese names.
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    ap = argparse.ArgumentParser()
    ap.add_argument("--exe", required=True)
    ap.add_argument("--device", required=True)
    ap.add_argument("--offset", type=int, required=True)
    ap.add_argument("--work", required=True)
    ap.add_argument("--summary", required=True)
    ap.add_argument("--grow", action="store_true")
    a = ap.parse_args()
    work = os.path.abspath(a.work)
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    card = Card(os.path.abspath(a.exe), a.device, a.offset)
    summary = {"files": {}, "absent": [], "grown_blocks": None}

    if a.grow:
        r = card.run("grow", offset=False)
        expect(r["grown"] is True, f"grow: {r}")
        summary["grown_blocks"] = r["blocks"]
        card.run("grow", ok=False)  # with --offset: refused
        expect(card.run("grow", offset=False)["grown"] is False, "grow twice")

    r = card.run("open")
    expect((r["state"], r["writable"], r["uuid"]) == ("clean", True, UUID), f"open: {r}")
    info = card.run("info")
    expect(info["profiles"] == [{"id": PROFILE, "name": "Xiao Ming"}], f"profiles: {info['profiles']}")
    expect(card.run("check") == {"ok": True, "problems": []}, "check")

    # stage, in one serve session with progress events.
    pkg_dir = os.path.join(work, "packages")
    name = "io.gizlet.hello-0.1.0-aarch64-unknown-linux-gnu-lite.gzl"
    pkg = os.path.join(pkg_dir, name)
    digest, unpacked = write_package(pkg, 6 * 1024 * 1024 + 123)
    size = os.path.getsize(pkg)
    sysdir = os.path.join(pkg_dir, "system-v0.5.1")
    sys_files = {"manifest.json": 1000, "manifest.json.sig": 64,
                 "runtime/gizlet-runtime-1.sqfs": 200000,
                 "launcher/gizlet-launcher-0.5.1.gizlet": 100000}
    for rel, n in sys_files.items():
        summary["files"][f"device/inbox/system-v0.5.1/{rel}"] = \
            write_random(os.path.join(sysdir, *rel.split("/")), n)
    plan = {"schema": 1, "id": "20261207T093012Z-7f3a", "from": "windows smoke test",
            "created": "2026-12-07T09:30:12Z", "changes": [
                {"op": "install", "file": name, "id": "io.gizlet.hello", "version": "0.1.0",
                 "kind": "app", "size": size, "sha256": digest},
                {"op": "system", "tag": "v0.5.1", "dir": "system-v0.5.1"}]}
    files = [{"name": name, "src": pkg, "size": size, "sha256": digest}]
    dirs = [{"name": "system-v0.5.1", "src": sysdir}]
    results, progress = card.serve([
        {"op": "open"},
        {"op": "stage", "plan": plan, "files": files, "dirs": dirs},
        {"op": "info"},
        {"op": "close"},
    ])
    expect(results[1]["verified"] is True, f"stage: {results[1]}")
    expect(progress and all(p["progress"]["done"] <= p["progress"]["total"] for p in progress),
           "stage progress")
    expect(results[2]["plan"] == plan, "info shows the staged plan")
    staged = [e for e in results[2]["inbox"] if e["name"] == name]
    expect(staged and (staged[0].get("unpacked_bytes"), staged[0].get("unpacked_entries")) == (unpacked, 3),
           f"info: the package's unpacked size: {staged}")
    expect(results[3]["check"]["ok"] is True, f"close: {results[3]}")
    summary["files"][f"device/inbox/{name}"] = digest
    summary["plan"] = plan

    # put: a folder with Chinese names, a system file and a link.
    src = os.path.join(work, "src", "照片")
    photo = write_random(os.path.join(src, "晴天.jpg"), 3 * 1024 * 1024 + 7)
    note = write_random(os.path.join(src, "sub", "note.txt"), 999)
    with open(os.path.join(src, "desktop.ini"), "w") as f:
        f.write("[.ShellClassInfo]\n")
    linked = True
    try:
        os.symlink(os.path.join(src, "晴天.jpg"), os.path.join(src, "link.jpg"))
    except OSError:
        linked = False
    r = card.run("put", {"src": src, "path": HOME})
    expect((r["files"], r["bytes"]) == (2, 3 * 1024 * 1024 + 7 + 999), f"put: {r}")
    reasons = sorted((s["path"], s["reason"]) for s in r["skipped"])
    want = [("照片/desktop.ini", "system")] + ([("照片/link.jpg", "link")] if linked else [])
    expect(reasons == sorted(want), f"put skipped: {reasons}")
    r = card.run("put", {"src": os.path.join(src, "晴天.jpg"), "path": HOME + "/照片"})
    entries = card.run("ls", {"path": HOME + "/照片"})["entries"]
    expect([(e["name"], e["type"]) for e in entries] ==
           [("sub", "dir"), ("晴天 (2).jpg", "file"), ("晴天.jpg", "file")], f"ls: {entries}")
    summary["files"][f"{HOME}/照片/晴天.jpg"] = photo
    summary["files"][f"{HOME}/照片/晴天 (2).jpg"] = photo

    # get: Windows names, case collisions, links and FIFOs skipped.
    out = os.path.join(work, "out-case")
    args = {"path": HOME + "/Case", "dest": out}
    if sys.platform != "win32":
        args["names"] = "windows"  # the default on Windows
    r = card.run("get", args)
    expect((r["files"], r["skipped"]) == (3, 2), f"get Case: {r}")
    got = {n: open(os.path.join(out, n), "rb").read() for n in os.listdir(out)}
    expect(got == {"12_30 note.txt": b"half past twelve\n", "A.txt": b"upper A\n",
                   "a (2).txt": b"lower a\n"}, f"get Case: {sorted(got)}")
    out = os.path.join(work, "out-devices")
    args = {"path": HOME + "/Devices", "dest": out}
    if sys.platform != "win32":
        args["names"] = "windows"
    r = card.run("get", args)
    expect((r["files"], r["skipped"]) == (3, 0), f"get Devices: {r}")
    got = sorted(os.listdir(out))
    expect(got == sorted(["CONIN$_", "COM¹_.txt", "con _.txt"]), f"get Devices: {got}")
    expect(all(open(os.path.join(out, n), "rb").read() == b"upper A\n" for n in got), "get Devices: contents")
    out = os.path.join(work, "out-photos")
    r = card.run("get", {"path": HOME + "/照片", "dest": out, "names": "windows"})
    expect(r["files"] == 3, f"get photos: {r}")
    expect(sha256(os.path.join(out, "晴天.jpg")) == photo, "photo round trip")
    expect(sha256(os.path.join(out, "sub", "note.txt")) == note, "note round trip")
    expect(card.run("get", {"path": HOME + "/照片", "dest": out}, ok=False)["code"] == "exists",
           "get onto an existing path")

    # rm, path rules.
    card.run("rm", {"path": HOME + "/照片/sub"})
    entries = card.run("ls", {"path": HOME + "/照片"})["entries"]
    expect("sub" not in [e["name"] for e in entries], "rm")
    summary["absent"].append(f"{HOME}/照片/sub")
    for bad in ("device", HOME + "/../apps", HOME, HOME + "/Case/link/inbox"):
        expect(card.run("rm", {"path": bad}, ok=False)["code"] == "forbidden", f"rm {bad}")

    install_tests(card, work, summary)

    r = card.run("close")
    expect(r["check"]["ok"] is True, f"close: {r}")
    r = card.run("open")
    expect((r["state"], r["writable"]) == ("clean", True), f"reopen: {r}")
    if sys.platform == "win32":
        handle_tests(card, work, summary)
    with open(a.summary, "w", encoding="utf-8") as f:
        json.dump(summary, f, ensure_ascii=False, indent=1)
    print("windows smoke test passed", flush=True)


if __name__ == "__main__":
    main()
