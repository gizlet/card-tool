"""gizlet-card tests. Run through scripts/test.sh."""

import errno
import json
import os
import shutil
import signal
import struct
import subprocess
import sys
import time
import unicodedata

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from lib import (BIN, GiB, HOME, HOME_DIR_MODE, HOME_FILE_MODE, HOME_GID, HOME_UID,
                 IMAGE, MiB, P3_START, PROFILE, UUID, Failure,
                 Serve, cat, check, debugfs, dumpe2fs_h, eq, fresh_dir, fsck,
                 fsck_preen, gc, ls_tree, main, make_disk, mbr, mkfs, patch_sb,
                 path, read_sb, run, sb_state, sha256_file, test, tool,
                 write_random)

VALID_FS = 1
ERROR_FS = 2


def base_fs(name="base.img", size=256 * MiB):
    """A fresh synthetic data filesystem, cached."""
    cached = path("cache-" + name)
    if not os.path.exists(cached):
        mkfs(cached, size)
    img = path(name)
    shutil.copyfile(cached, img)
    return img


def tree_snapshot(img, root, offset=0):
    """Listing plus file hashes below root, to prove nothing else changed."""
    import hashlib
    t = ls_tree(img, root, offset)
    return {k: (v, hashlib.sha256(cat(img, f"/{root}/{k}", offset)).hexdigest()
                if v[0] & 0o170000 == 0o100000 else None)
            for k, v in t.items()}


def make_host_tree(root, layout):
    """layout: {relative path: bytes or None (directory)}."""
    for rel, data in layout.items():
        p = os.path.join(root, rel)
        if data is None:
            os.makedirs(p, exist_ok=True)
        else:
            os.makedirs(os.path.dirname(p), exist_ok=True)
            with open(p, "wb") as f:
                f.write(data)


def system_dir(root, tag="v0.5.1"):
    d = os.path.join(root, f"system-{tag}")
    make_host_tree(d, {
        "manifest.json": json.dumps({"tag": tag, "ota": {
            "runtime": {"path": "runtime/gizlet-runtime-1.sqfs"},
            "launcher": {"path": "launcher/gizlet-launcher-0.5.1.gizlet"}}}).encode(),
        "manifest.json.sig": b"sig" * 21,
        "runtime/gizlet-runtime-1.sqfs": os.urandom(300000),
        "launcher/gizlet-launcher-0.5.1.gizlet": os.urandom(200000),
    })
    return d


def package(root, name, size, seed):
    p = os.path.join(root, name)
    sha = write_random(p, size, seed)
    return {"name": name, "src": p, "size": size, "sha256": sha}


def plan_for(files, dirs=(), uninstall=()):
    changes = [{"op": "uninstall", "id": u, "kind": "app"} for u in uninstall]
    for f in files:
        changes.append({"op": "install", "file": f["name"], "id": f["name"].split("-")[0],
                        "version": "1.0.0", "kind": "app", "size": f["size"],
                        "sha256": f["sha256"], "repo": "github.com/gizlet/x",
                        "repository_id": 901234567, "channel": "stable",
                        "favorite": True})
    for d in dirs:
        changes.append({"op": "system", "tag": d["name"][len("system-"):], "dir": d["name"]})
    return {"schema": 1, "id": "20261207T093012Z-7f3a", "from": "gizlet-card tests",
            "created": "2026-12-07T09:30:12Z", "changes": changes}


# ---------------------------------------------------------------- open

@test
def test_open_and_check():
    img = base_fs()
    r = gc("open", dev=img)
    eq(r["state"], "clean")
    eq(r["writable"], True)
    eq(r["block_size"], 4096)
    eq(r["uuid"], UUID)
    check(r["free_bytes"] > 100 * MiB, "free bytes")
    r = gc("check", dev=img)
    eq(r, {"ok": True, "problems": []})
    # The handheld's figure: statvfs f_bavail = free - reserved - min(2%, 4096 blocks).
    info = dumpe2fs_h(img)
    free = int(info["Free blocks"]) - int(info["Reserved block count"]) - \
        min(int(info["Block count"]) // 50, 4096)
    eq(gc("open", dev=img)["free_bytes"], free * 4096, "free_bytes")
    # Opening and reading change nothing.
    with open(img, "rb") as f:
        before = f.read()
    gc("info", dev=img)
    gc("ls", {"path": HOME}, dev=img)
    with open(img, "rb") as f:
        eq(f.read() == before, True, "read-only operations wrote to the card")


@test
def test_open_rejects():
    img = path("other-uuid.img")
    mkfs(img, 64 * MiB, uuid="00010203-0405-0607-0809-0a0b0c0d0e0f")
    e = gc("open", dev=img, ok="invalid")
    check("UUID" in e["message"], e["message"])
    eq(gc("open", dev=img, extra=["--any-uuid"])["state"], "clean")
    gc("info", dev=img, ok="invalid")
    zeros = path("zeros.img")
    with open(zeros, "wb") as f:
        f.truncate(8 * MiB)
    gc("open", dev=zeros, ok="invalid")
    gc("open", dev=path("missing.img"), ok="not_found")
    # A feature libext2fs does not know.
    img = base_fs()
    patch_sb(img, 0, lambda sb: struct.pack_into(
        "<I", sb, 0x60, struct.unpack_from("<I", sb, 0x60)[0] | 0x40000000))
    gc("open", dev=img, ok="unsupported")
    # A filesystem larger than its partition.
    disk = path("disk-small-part.img")
    make_disk(disk, base_fs(), 700 * MiB)
    with open(disk, "r+b") as f:
        f.write(mbr([(0x0E, 32768, 131072), (0x83, 163840, 524288), (0x83, P3_START, 1000)]))
    gc("open", dev=disk, offset=P3_START * 512, ok="invalid")


@test
def test_readonly_device():
    if os.geteuid() == 0:
        return "skipped as root"
    img = base_fs()
    os.chmod(img, 0o444)
    try:
        r = gc("open", dev=img)
        eq((r["state"], r["writable"]), ("clean", False))
        src = path("ro.txt")
        with open(src, "w") as f:
            f.write("x")
        gc("put", {"src": src, "path": HOME}, dev=img, ok="forbidden")
        gc("stage", {"plan": None}, dev=img, ok="forbidden")
    finally:
        os.chmod(img, 0o644)


# ---------------------------------------------------------------- info

@test
def test_info():
    img = base_fs()
    d = fresh_dir("info")
    files = {
        "app.json": json.dumps({"schema": 3, "kind": "app", "id": "io.gizlet.hello", "version": "0.1.0",
                                "name": "hello", "runner": "github.com/gizlet/rt", "runtimes": ["io.gizlet.extra"]}),
        "svc.json": json.dumps({"id": "io.gizlet.share", "version": "1.0.3"}),
        "rt.json": json.dumps({"schema": 3, "kind": "runtime", "id": "io.gizlet.rt", "version": "1.0.0",
                               "name": "rt", "tier": "lite", "target": "aarch64-unknown-linux-gnu",
                               "rootfs": "rt.sqfs", "runtimes": ["io.gizlet.extra"]}),
        "rt_origin.json": json.dumps({"repo": "github.com/gizlet/rt", "category": None,
                                      "repository_id": 7, "version": "1.0.0", "tag": "v1.0.0",
                                      "sha256": "aa" * 32, "channel": "stable"}),
        "extra.json": json.dumps({"schema": 3, "kind": "runtime", "id": "io.gizlet.extra", "version": "2.0.0",
                                  "name": "extra", "tier": "lite", "target": "aarch64-unknown-linux-gnu",
                                  "rootfs": "extra.sqfs"}),
        "bad.json": "{not json",
        "origins.json": json.dumps({"io.gizlet.hello": {"repo": "github.com/gizlet/hello",
                                                        "repository_id": 1, "channel": "stable"}}),
        "info.json": json.dumps({"schema": 1, "model": "R36S V30", "tier": "lite", "inbox": 1}),
        "plan.json": json.dumps({"schema": 1, "id": "p1", "changes": []}),
        "results.json": json.dumps({"schema": 1, "plan": "p0", "finished": None, "results": []}),
        "pkg.gzl": "x" * 5000,
        "other.ini": "created = 5\nname =  Xiao Hong \n",
    }
    for name, text in files.items():
        with open(os.path.join(d, name), "w") as f:
            f.write(text)
    second = "fedcba9876543210"
    debugfs(img, [
        "mkdir /device/packages", "mkdir /device/packages/apps",
        "mkdir /device/packages/services", "mkdir /device/packages/runtimes",
        "mkdir /device/store", "mkdir /device/inbox",
        "mkdir /device/packages/apps/io.gizlet.hello",
        f"write {d}/app.json /device/packages/apps/io.gizlet.hello/manifest.json",
        "mkdir /device/packages/apps/io.gizlet.broken",
        f"write {d}/bad.json /device/packages/apps/io.gizlet.broken/manifest.json",
        "mkdir /device/packages/apps/.staging",
        f"write {d}/app.json /device/packages/apps/.staging/manifest.json",
        "mkdir /device/packages/services/io.gizlet.share",
        f"write {d}/svc.json /device/packages/services/io.gizlet.share/manifest.json",
        "mkdir /device/packages/runtimes/io.gizlet.rt",
        f"write {d}/rt.json /device/packages/runtimes/io.gizlet.rt/manifest.json",
        f"write {d}/rt_origin.json /device/packages/runtimes/io.gizlet.rt/origin.json",
        "mkdir /device/packages/runtimes/io.gizlet.extra",
        f"write {d}/extra.json /device/packages/runtimes/io.gizlet.extra/manifest.json",
        "mkdir /device/packages/runtimes/.staging",
        f"write {d}/extra.json /device/packages/runtimes/.staging/manifest.json",
        f"write {d}/origins.json /device/store/origins.json",
        f"write {d}/info.json /device/info.json",
        f"write {d}/plan.json /device/inbox/plan.json",
        f"write {d}/results.json /device/inbox/results.json",
        f"write {d}/pkg.gzl /device/inbox/a-1.0.0-aarch64-unknown-linux-gnu-lite.gzl",
        "mkdir /device/inbox/system-v0.5.1",
        f"write {d}/pkg.gzl /device/inbox/system-v0.5.1/manifest.json",
        f"mkdir /profiles/{second}", f"write {d}/other.ini /profiles/{second}/profile.ini",
        "mkdir /profiles/.new-0000000000000000",
        "mkdir /profiles/aaaaaaaaaaaaaaaa",
    ], write=True)
    r = gc("info", dev=img)
    eq(sorted((p["kind"], p["id"]) for p in r["packages"]),
       [("app", "io.gizlet.hello"), ("runtime", "io.gizlet.extra"), ("runtime", "io.gizlet.rt"),
        ("service", "io.gizlet.share")])
    eq([p["manifest"] for p in r["packages"] if p["id"] == "io.gizlet.hello"][0],
       json.loads(files["app.json"]))
    rt_pkg = [p for p in r["packages"] if p["id"] == "io.gizlet.rt"][0]
    eq(rt_pkg["origin"], json.loads(files["rt_origin.json"]), "runtime origin")
    eq(rt_pkg["dependents"], ["io.gizlet.hello"], "runtime direct dependents")
    extra_pkg = [p for p in r["packages"] if p["id"] == "io.gizlet.extra"][0]
    check("origin" not in extra_pkg, "runtime without origin.json has no origin field")
    eq(extra_pkg["dependents"], ["io.gizlet.hello"], "runtime transitive dependents")
    eq(r["origins"], json.loads(files["origins.json"]))
    eq(r["info"], json.loads(files["info.json"]))
    eq(r["plan"], json.loads(files["plan.json"]))
    eq(r["results"], json.loads(files["results.json"]))
    eq(sorted((e["name"], e["bytes"]) for e in r["inbox"]),
       [("a-1.0.0-aarch64-unknown-linux-gnu-lite.gzl", 5000), ("plan.json", len(files["plan.json"])),
        ("results.json", len(files["results.json"])), ("system-v0.5.1", 5000)])
    eq(r["profiles"], [{"id": PROFILE, "name": "Xiao Ming"}, {"id": second, "name": "Xiao Hong"}])
    eq(r["free_bytes"], gc("open", dev=img)["free_bytes"])
    # Not a zip: no unpacked size.
    pkg = [e for e in r["inbox"] if e["name"].endswith(".gzl")][0]
    eq(sorted(pkg), ["bytes", "name"])
    # Without device/store, info.json and the inbox.
    r = gc("info", dev=base_fs())
    eq((r["packages"], r["origins"], r["info"], r["plan"], r["results"], r["inbox"]),
       ([], {}, None, None, None, []))


def zip_bytes(entries, zip64=False, comment=b""):
    """A stored zip whose central directory claims `entries` [(name, size)],
    with zip64 extra fields and end records when zip64, so sizes past 4 GiB
    need no such file. Local data is a few bytes: info reads only the
    central directory."""
    body, cd = bytearray(), bytearray()
    for name, size in entries:
        n = name.encode()
        off = len(body)
        body += struct.pack("<IHHHHHIIIHH", 0x04034b50, 20, 0, 0, 0, 0, 0, 0, 0, len(n), 0) + n
        if zip64:
            extra = struct.pack("<HHQQQ", 1, 24, size, 0, off)
            sizes, offset = (0, 0xFFFFFFFF), 0xFFFFFFFF
        else:
            extra, sizes, offset = b"", (0, size), off
        cd += struct.pack("<IHHHHHHIIIHHHHHII", 0x02014b50, 0x31E, 20, 0, 0, 0, 0, 0,
                          sizes[0], sizes[1], len(n), len(extra), 0, 0, 0, 0, offset) + n + extra
    cd_off = len(body)
    out = body + cd
    count, cd_size = len(entries), len(cd)
    if zip64:
        z64 = len(out)
        out += struct.pack("<IQHHIIQQQQ", 0x06064b50, 44, 45, 45, 0, 0, count, count, cd_size, cd_off)
        out += struct.pack("<IIQI", 0x07064b50, 0, z64, 1)
        count, cd_size, cd_off = 0xFFFF, 0xFFFFFFFF, 0xFFFFFFFF
    out += struct.pack("<IHHHHIIH", 0x06054b50, 0, 0, count, count, cd_size, cd_off,
                       len(comment)) + comment
    return bytes(out)


@test
def test_info_unpacked():
    """info: an inbox package's unpacked size from its zip central directory."""
    import zipfile
    img = base_fs()
    d = fresh_dir("info-unpacked")
    real = os.path.join(d, "real.gzl")
    manifest = json.dumps({"id": "io.gizlet.a"}).encode()
    with zipfile.ZipFile(real, "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr("manifest.json", manifest)
        z.writestr("bin/", b"")
        z.writestr("bin/a", os.urandom(70000))
        z.writestr("data/b.txt", b"b" * 300000)
        # A comment that looks like an end record (which fools Python's zipfile).
        z.comment = b"PK\x05\x06 not an end record"
    want = (len(manifest) + 70000 + 300000, 4)
    big = [("bin/", 0), ("big.bin", 5 << 30), ("small", 123)]
    # The locator names something that is not a zip64 end record.
    bad64 = bytearray(zip_bytes(big, zip64=True))
    bad64[-(56 + 20 + 22)] ^= 0xFF
    made = {
        "a-1.0.0-aarch64-unknown-linux-gnu-lite.gzl": open(real, "rb").read(),
        "b-1.0.0-aarch64-unknown-linux-gnu-lite.gzl": zip_bytes(big, zip64=True),
        "c-1.0.0-aarch64-unknown-linux-gnu-lite.gzl": zip_bytes(big[2:], comment=b"c" * 1000),
        "d-1.0.0-aarch64-unknown-linux-gnu-lite.gzl": zip_bytes([]),
        "cut-1.0.0-aarch64-unknown-linux-gnu-lite.gzl": open(real, "rb").read()[:-5],
        "tail-1.0.0-aarch64-unknown-linux-gnu-lite.gzl": open(real, "rb").read() + b"\0",
        "bad64-1.0.0-aarch64-unknown-linux-gnu-lite.gzl": bad64,
        "notes.zip": open(real, "rb").read(),
    }
    cmds = ["mkdir /device/inbox", "mkdir /device/inbox/dir.gzl"]
    for name, data in made.items():
        with open(os.path.join(d, name), "wb") as f:
            f.write(data)
        cmds.append(f"write {d}/{name} /device/inbox/{name}")
    debugfs(img, cmds, write=True)
    inbox = {e["name"]: e for e in gc("info", dev=img)["inbox"]}
    got = {n: (e.get("unpacked_bytes"), e.get("unpacked_entries")) for n, e in inbox.items()}
    eq(got, {
        "a-1.0.0-aarch64-unknown-linux-gnu-lite.gzl": want,
        "b-1.0.0-aarch64-unknown-linux-gnu-lite.gzl": ((5 << 30) + 123, 3),
        "c-1.0.0-aarch64-unknown-linux-gnu-lite.gzl": (123, 1),
        "d-1.0.0-aarch64-unknown-linux-gnu-lite.gzl": (0, 0),
        "cut-1.0.0-aarch64-unknown-linux-gnu-lite.gzl": (None, None),
        "tail-1.0.0-aarch64-unknown-linux-gnu-lite.gzl": (None, None),
        "bad64-1.0.0-aarch64-unknown-linux-gnu-lite.gzl": (None, None),
        "notes.zip": (None, None),
        "dir.gzl": (None, None),
    })
    eq(inbox["a-1.0.0-aarch64-unknown-linux-gnu-lite.gzl"]["bytes"], os.path.getsize(real))
    # A package stage wrote reads the same, in serve too.
    staged = {"name": "e-1.0.0-aarch64-unknown-linux-gnu-lite.gzl", "src": real,
              "size": os.path.getsize(real), "sha256": sha256_file(real)}
    s = Serve(img)
    s.request("stage", plan=plan_for([staged]), files=[staged], dirs=[])
    r, _ = s.request("info")
    eq([(e["name"], e.get("unpacked_bytes"), e.get("unpacked_entries")) for e in r["inbox"]
        if e["name"].endswith(".gzl")], [(staged["name"], want[0], want[1])])
    s.request("close")
    eq(s.finish(), 0)
    fsck(img)


# ---------------------------------------------------------------- stage

@test
def test_stage():
    img = base_fs()
    d = fresh_dir("stage")
    outside = tree_snapshot(img, "profiles")
    files = [package(d, "io.gizlet.live-0.9.1-aarch64-unknown-linux-gnu-lite.gzl", 3 * MiB + 17, 1),
             package(d, "io.gizlet.hello-0.1.0-aarch64-unknown-linux-gnu-lite.gzl", 4096, 2)]
    sysdir = system_dir(d)
    dirs = [{"name": "system-v0.5.1", "src": sysdir}]
    plan = plan_for(files, dirs, uninstall=["io.gizlet.old"])
    s = Serve(img)
    r, progress = s.request("stage", plan=plan, files=files, dirs=dirs)
    total = sum(f["size"] for f in files) + sum(
        os.path.getsize(os.path.join(dp, n)) for dp, _, ns in os.walk(sysdir) for n in ns)
    eq(r, {"written": total, "verified": True})
    check(progress, "progress events")
    check(all(set(p) == {"done", "total", "name"} for p in progress), "progress fields")
    check(all(p["done"] <= p["total"] for p in progress), "done <= total")
    eq(s.request("close")[0]["check"], {"ok": True, "problems": []})
    eq(s.finish(), 0)
    eq(sb_state(img) & VALID_FS, VALID_FS, "valid flag restored")
    fsck(img)
    tree = ls_tree(img, "device/inbox")
    eq(sorted(tree), sorted([f["name"] for f in files] + ["plan.json", "system-v0.5.1",
        "system-v0.5.1/manifest.json", "system-v0.5.1/manifest.json.sig",
        "system-v0.5.1/runtime", "system-v0.5.1/runtime/gizlet-runtime-1.sqfs",
        "system-v0.5.1/launcher", "system-v0.5.1/launcher/gizlet-launcher-0.5.1.gizlet"]))
    for name, (mode, uid, gid, size) in tree.items():
        want = 0o40700 if mode & 0o40000 else 0o100600
        eq((mode, uid, gid), (want, 0, 0), f"owner and mode of {name}")
    inbox = ls_tree(img, "device")["inbox"]
    eq(inbox[:3], (0o40700, 0, 0), "inbox")
    eq(json.loads(cat(img, "/device/inbox/plan.json")), plan)
    for f in files:
        import hashlib
        eq(hashlib.sha256(cat(img, f"/device/inbox/{f['name']}")).hexdigest(), f["sha256"])
    eq(cat(img, "/device/inbox/system-v0.5.1/runtime/gizlet-runtime-1.sqfs"),
       open(os.path.join(sysdir, "runtime/gizlet-runtime-1.sqfs"), "rb").read())
    eq(tree_snapshot(img, "profiles"), outside, "profiles/ unchanged")
    gc("info", dev=img)  # parses the staged plan
    eq(gc("info", dev=img)["plan"], plan)

    # Garbage the handheld or a cut-short write left, and results.json.
    g = fresh_dir("stage-garbage")
    with open(os.path.join(g, "x"), "w") as f:
        f.write("garbage")
    debugfs(img, [f"write {g}/x /device/inbox/.leftover.gzl.part", f"write {g}/x /device/inbox/junk",
                  "mkdir /device/inbox/system-v0.4.0", f"write {g}/x /device/inbox/system-v0.4.0/m",
                  f"write {g}/x /device/inbox/results.json"], write=True)
    # Same files again plus a new one: only the new one is written.
    new = package(d, "io.gizlet.more-2.0.0-aarch64-unknown-linux-gnu-lite.gzl", 100000, 3)
    plan2 = plan_for(files + [new], dirs)
    r = gc("stage", {"plan": plan2, "files": files + [new], "dirs": dirs}, dev=img)
    eq(r, {"written": new["size"], "verified": True})
    fsck(img)
    eq(sorted(n for n in ls_tree(img, "device/inbox") if "/" not in n),
       sorted([f["name"] for f in files] + [new["name"], "plan.json", "results.json",
                                            "system-v0.5.1"]))
    eq(json.loads(cat(img, "/device/inbox/plan.json")), plan2)

    # A changed file with the same name is replaced.
    changed = package(d, files[1]["name"], 4096, 9)
    r = gc("stage", {"plan": plan_for([changed]), "files": [changed]}, dev=img)
    eq(r["written"], 4096)
    eq(sorted(ls_tree(img, "device/inbox")), sorted([changed["name"], "plan.json", "results.json"]))
    fsck(img)

    # Stage a runtime install + uninstall plan as Schema 3 desktop clients do.
    rt_pkg = package(d, "io.gizlet.rt-1.0.0-aarch64-unknown-linux-gnu-lite.gzl", 4096, 11)
    rt_plan = {
        "schema": 1,
        "id": "20261211T000000Z-rt01",
        "from": "gizlet-card tests",
        "created": "2026-12-11T00:00:00Z",
        "changes": [
            {"op": "install", "file": rt_pkg["name"], "id": "io.gizlet.rt",
             "version": "1.0.0", "kind": "runtime", "size": rt_pkg["size"],
             "sha256": rt_pkg["sha256"], "repo": "github.com/gizlet/rt",
             "repository_id": 77, "channel": "stable", "favorite": False},
            {"op": "uninstall", "id": "io.gizlet.oldrt", "kind": "runtime"},
        ],
    }
    r = gc("stage", {"plan": rt_plan, "files": [rt_pkg]}, dev=img)
    eq(r, {"written": rt_pkg["size"], "verified": True})
    eq(gc("info", dev=img)["plan"], rt_plan)
    fsck(img)

    # No plan: plan.json goes, and with it everything else but results.json.
    r = gc("stage", {"plan": None, "files": [], "dirs": []}, dev=img)
    eq(r, {"written": 0, "verified": True})
    eq(sorted(ls_tree(img, "device/inbox")), ["results.json"])
    fsck(img)
    eq(tree_snapshot(img, "profiles"), outside, "profiles/ unchanged")


@test
def test_stage_rejects():
    img = base_fs()
    d = fresh_dir("stage-rejects")
    f = package(d, "a-1.0.0-aarch64-unknown-linux-gnu-lite.gzl", 10000, 4)
    with open(img, "rb") as fh:
        before = fh.read()
    bad_sha = dict(f, sha256="0" * 64)
    gc("stage", {"plan": plan_for([bad_sha]), "files": [bad_sha]}, dev=img, ok="checksum")
    bad_size = dict(f, size=9999)
    gc("stage", {"plan": None, "files": [bad_size]}, dev=img, ok="checksum")
    gc("stage", {"plan": None, "files": [dict(f, src=path("nope"))]}, dev=img, ok="not_found")
    for name in ("../x.gzl", "a/b.gzl", ".hidden.gzl", "plan.json", "results.json", "", "x" * 250):
        gc("stage", {"plan": None, "files": [dict(f, name=name)]}, dev=img, ok="invalid")
    gc("stage", {"plan": plan_for([f]), "files": []}, dev=img, ok="invalid")
    other = dict(f, sha256="1" * 64)
    gc("stage", {"plan": plan_for([other]), "files": [f]}, dev=img, ok="invalid")
    gc("stage", {"plan": {"changes": [{"op": "system", "dir": "system-v9"}]}}, dev=img, ok="invalid")
    gc("stage", {"plan": [1], "files": []}, dev=img, ok="invalid")
    gc("stage", {"plan": None, "files": [f, f]}, dev=img, ok="invalid")
    with open(img, "rb") as fh:
        eq(fh.read() == before, True, "a rejected stage wrote to the card")


@test
def test_stage_no_space():
    img = base_fs("small.img", 64 * MiB)
    d = fresh_dir("stage-space")
    free = gc("open", dev=img)["free_bytes"]
    f = package(d, "big-1.0.0-aarch64-unknown-linux-gnu-lite.gzl", free + 4096, 5)
    with open(img, "rb") as fh:
        before = fh.read()
    e = gc("stage", {"plan": plan_for([f]), "files": [f]}, dev=img, ok="no_space")
    eq(e["free"], free)
    check(e["needed"] > free, "needed")
    with open(img, "rb") as fh:
        eq(fh.read() == before, True, "no_space wrote to the card")
    small = package(d, "small-1.0.0-aarch64-unknown-linux-gnu-lite.gzl", free // 2, 6)
    gc("stage", {"plan": plan_for([small]), "files": [small]}, dev=img)
    fsck(img)


@test
def test_stage_keep():
    """Entries without src keep what the inbox already has."""
    import hashlib
    img = base_fs()
    d = fresh_dir("stage-keep")
    a = package(d, "a-1.0.0-aarch64-unknown-linux-gnu-lite.gzl", 300000, 31)
    x = package(d, "x-1.0.0-aarch64-unknown-linux-gnu-lite.gzl", 5000, 32)
    sysdir = {"name": "system-v0.5.1", "src": system_dir(d)}
    gc("stage", {"plan": plan_for([a, x], [sysdir]), "files": [a, x], "dirs": [sysdir]}, dev=img)
    sys_before = tree_snapshot(img, "device/inbox/system-v0.5.1")

    # A and the system update kept, B new, X no longer named.
    kept_a = {k: a[k] for k in ("name", "size", "sha256")}
    kept_dir = {"name": "system-v0.5.1"}
    b = package(d, "b-2.0.0-aarch64-unknown-linux-gnu-lite.gzl", 70000, 33)
    plan = plan_for([kept_a, b], [kept_dir])
    s = Serve(img)
    r, progress = s.request("stage", plan=plan, files=[kept_a, b], dirs=[kept_dir])
    eq(r, {"written": b["size"], "verified": True})
    check(progress and progress[-1]["done"] == progress[-1]["total"], f"progress: {progress[-3:]}")
    eq(s.request("close")[0]["check"]["ok"], True)
    eq(s.finish(), 0)
    fsck(img)
    eq(sorted(n for n in ls_tree(img, "device/inbox") if "/" not in n),
       sorted([a["name"], b["name"], "plan.json", "system-v0.5.1"]))
    eq(hashlib.sha256(cat(img, f"/device/inbox/{a['name']}")).hexdigest(), a["sha256"])
    eq(tree_snapshot(img, "device/inbox/system-v0.5.1"), sys_before, "kept directory unchanged")
    eq(json.loads(cat(img, "/device/inbox/plan.json")), plan)
    # "src": null means the same as no src.
    gc("stage", {"plan": plan, "files": [dict(kept_a, src=None), dict(b, src=None)],
                 "dirs": [dict(kept_dir, src=None)]}, dev=img)
    eq(json.loads(cat(img, "/device/inbox/plan.json")), plan)

    with open(img, "rb") as fh:
        before = fh.read()
    # Missing, a different SHA-256, a different size, a directory missing.
    gone = {"name": "gone-1.0.0-aarch64-unknown-linux-gnu-lite.gzl", "size": 10, "sha256": "0" * 64}
    gc("stage", {"plan": None, "files": [gone]}, dev=img, ok="not_found")
    gc("stage", {"plan": None, "files": [dict(kept_a, sha256="1" * 64)]}, dev=img, ok="checksum")
    gc("stage", {"plan": None, "files": [dict(kept_a, size=a["size"] + 1)]}, dev=img, ok="checksum")
    gc("stage", {"plan": None, "dirs": [{"name": "system-v9.9.9"}]}, dev=img, ok="not_found")
    gc("stage", {"plan": None, "files": [{"name": "system-v0.5.1", "size": 1, "sha256": "0" * 64}]},
       dev=img, ok="checksum")
    gc("stage", {"plan": None, "dirs": [{"name": a["name"]}]}, dev=img, ok="not_found")
    # The plan must still agree with a kept entry.
    gc("stage", {"plan": plan_for([dict(kept_a, sha256="2" * 64)]), "files": [kept_a]},
       dev=img, ok="invalid")
    gc("stage", {"plan": plan_for([kept_a]), "files": [dict(kept_a, src=5)]}, dev=img, ok="invalid")
    with open(img, "rb") as fh:
        eq(fh.read() == before, True, "a rejected stage wrote to the card")

    # A kept directory may hold only regular files and directories.
    debugfs(img, ["symlink /device/inbox/system-v0.5.1/link /device"], write=True)
    gc("stage", {"plan": None, "files": [kept_a], "dirs": [kept_dir]}, dev=img, ok="invalid")
    fsck(img)


@test
def test_stage_and_info_inbox_v2():
    """Inbox v2: plan.json schema 2 with companion .gzla assets (staged and reused),
    and info reporting unpacked_bytes/unpacked_entries for .gzla files."""
    import zipfile
    img = base_fs()
    d = fresh_dir("inbox-v2")
    code_path = os.path.join(d, "io.gizlet.svc-0.2.0-aarch64-unknown-linux-gnu-lite.gzl")
    with zipfile.ZipFile(code_path, "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr("manifest.json", b'{"schema":4,"kind":"service"}')
        z.writestr("bin/svc", b"s" * 40000)
    asset_path = os.path.join(d, "io.gizlet.svc-assets-models.gzla")
    with zipfile.ZipFile(asset_path, "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr("asset.json", b'{"schema":1,"id":"io.gizlet.svc","name":"models","mount":"models"}')
        z.writestr("CHECKSUMS", b"")
        z.writestr("weights.bin", b"w" * 120000)

    f_code = {"name": os.path.basename(code_path), "src": code_path,
              "size": os.path.getsize(code_path), "sha256": sha256_file(code_path)}
    f_asset = {"name": os.path.basename(asset_path), "src": asset_path,
               "size": os.path.getsize(asset_path), "sha256": sha256_file(asset_path)}

    plan_v2 = {
        "schema": 2,
        "id": "20261216T000000Z-v2",
        "from": "gizlet-card tests",
        "changes": [
            {
                "op": "install",
                "file": f_code["name"],
                "id": "io.gizlet.svc",
                "version": "0.2.0",
                "kind": "service",
                "size": f_code["size"],
                "sha256": f_code["sha256"],
                "assets": [
                    {
                        "name": "models",
                        "file": f_asset["name"],
                        "mount": "models",
                        "size": f_asset["size"],
                        "sha256": f_asset["sha256"],
                    },
                    {
                        "name": "cached",
                        "mount": "cached",
                        "size": 1024,
                        "sha256": "aa" * 32,
                        "reuse": True,
                    },
                ],
                "repo": "gizlet.io/alice/svc",
                "channel": "stable",
            }
        ],
    }

    r = gc("stage", {"plan": plan_v2, "files": [f_code, f_asset], "dirs": []}, dev=img)
    eq(r, {"written": f_code["size"] + f_asset["size"], "verified": True})
    fsck(img)

    info = gc("info", dev=img)
    eq(info["plan"], plan_v2, "info returns schema 2 plan")
    inbox = {e["name"]: e for e in info["inbox"]}
    eq((inbox[f_code["name"]]["unpacked_bytes"], inbox[f_code["name"]]["unpacked_entries"]),
       (len(b'{"schema":4,"kind":"service"}') + 40000, 2), "code .gzl unpacked")
    eq((inbox[f_asset["name"]]["unpacked_bytes"], inbox[f_asset["name"]]["unpacked_entries"]),
       (len(b'{"schema":1,"id":"io.gizlet.svc","name":"models","mount":"models"}') + 120000, 3),
       "companion .gzla unpacked")

    # Keeping the staged .gzla without src works cleanly.
    kept_asset = {k: f_asset[k] for k in ("name", "size", "sha256")}
    kept_code = {k: f_code[k] for k in ("name", "size", "sha256")}
    r2 = gc("stage", {"plan": plan_v2, "files": [kept_code, kept_asset]}, dev=img)
    eq(r2, {"written": 0, "verified": True})
    fsck(img)

    # Validation rejections leave card untouched.
    before = sha256_file(img)
    # 1. Unsupported plan schema 4.
    gc("stage", {"plan": dict(plan_v2, schema=4), "files": [kept_code, kept_asset]},
       dev=img, ok="invalid")
    # 2. Schema 1 with non-empty install assets.
    gc("stage", {"plan": dict(plan_v2, schema=1), "files": [kept_code, kept_asset]},
       dev=img, ok="invalid")
    # 3. Missing companion .gzla in files[].
    gc("stage", {"plan": plan_v2, "files": [kept_code]}, dev=img, ok="invalid")
    # 4. Non-reuse asset without file.
    bad_no_file = json.loads(json.dumps(plan_v2))
    del bad_no_file["changes"][0]["assets"][0]["file"]
    gc("stage", {"plan": bad_no_file, "files": [kept_code, kept_asset]}, dev=img, ok="invalid")
    # 5. Asset file not ending in .gzla.
    bad_ext = json.loads(json.dumps(plan_v2))
    bad_ext["changes"][0]["assets"][0]["file"] = f_code["name"]
    bad_ext["changes"][0]["assets"][0]["size"] = f_code["size"]
    bad_ext["changes"][0]["assets"][0]["sha256"] = f_code["sha256"]
    gc("stage", {"plan": bad_ext, "files": [kept_code]}, dev=img, ok="invalid")
    # 6. Asset sha256 mismatch with staged file.
    bad_sha = json.loads(json.dumps(plan_v2))
    bad_sha["changes"][0]["assets"][0]["sha256"] = "0" * 64
    gc("stage", {"plan": bad_sha, "files": [kept_code, kept_asset]}, dev=img, ok="invalid")
    # 7. Asset size mismatch with staged file.
    bad_sz = json.loads(json.dumps(plan_v2))
    bad_sz["changes"][0]["assets"][0]["size"] = f_asset["size"] + 1
    gc("stage", {"plan": bad_sz, "files": [kept_code, kept_asset]}, dev=img, ok="invalid")
    # 8. Invalid asset name / duplicate name / forbidden mount.
    bad_name = json.loads(json.dumps(plan_v2))
    bad_name["changes"][0]["assets"][0]["name"] = "Bad_Name"
    gc("stage", {"plan": bad_name, "files": [kept_code, kept_asset]}, dev=img, ok="invalid")
    bad_dup = json.loads(json.dumps(plan_v2))
    bad_dup["changes"][0]["assets"][1]["name"] = "models"
    gc("stage", {"plan": bad_dup, "files": [kept_code, kept_asset]}, dev=img, ok="invalid")
    bad_mnt = json.loads(json.dumps(plan_v2))
    bad_mnt["changes"][0]["assets"][0]["mount"] = ".gizlet/x"
    gc("stage", {"plan": bad_mnt, "files": [kept_code, kept_asset]}, dev=img, ok="invalid")
    eq(sha256_file(img), before, "rejected inbox v2 stages wrote nothing")
    fsck(img)


@test
def test_stage_inbox_v3():
    """Inbox v3: plan.json schema 3 with asset_add (flat & nested) and asset_remove."""
    import zipfile
    img = base_fs()
    d = fresh_dir("inbox-v3")
    dlc_path = os.path.join(d, "io.gizlet.pm-gta-sa-assets-zh-patch.gzla")
    with zipfile.ZipFile(dlc_path, "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr("asset.json", b'{"schema":1,"id":"io.gizlet.pm-gta-sa","name":"zh-patch","mount":"patches/zh"}')
        z.writestr("CHECKSUMS", b"")
        z.writestr("ui.dat", b"z" * 16384)
    f_dlc = {"name": os.path.basename(dlc_path), "src": dlc_path,
             "size": os.path.getsize(dlc_path), "sha256": sha256_file(dlc_path)}

    plan_v3 = {
        "schema": 3,
        "id": "20261217T000000Z-v3",
        "from": "gizlet-card tests",
        "changes": [
            {
                "op": "asset_add",
                "id": "io.gizlet.pm-gta-sa",
                "kind": "app",
                "name": "zh-patch",
                "mount": "patches/zh",
                "file": f_dlc["name"],
                "size": f_dlc["size"],
                "sha256": f_dlc["sha256"],
            },
            {
                "op": "asset_remove",
                "id": "io.gizlet.pm-gta-sa",
                "kind": "app",
                "name": "hd-textures",
            },
        ],
    }
    r = gc("stage", {"plan": plan_v3, "files": [f_dlc], "dirs": []}, dev=img)
    eq(r, {"written": f_dlc["size"], "verified": True})
    fsck(img)
    eq(gc("info", dev=img)["plan"], plan_v3, "info returns schema 3 plan")

    # Nested asset object form in plan schema 3 is also accepted.
    kept_dlc = {k: f_dlc[k] for k in ("name", "size", "sha256")}
    plan_v3_nested = {
        "schema": 3,
        "id": "20261217T000001Z-v3",
        "from": "gizlet-card tests",
        "changes": [
            {
                "op": "asset_add",
                "id": "io.gizlet.pm-gta-sa",
                "kind": "app",
                "asset": {
                    "name": "zh-patch",
                    "mount": "patches/zh",
                    "file": f_dlc["name"],
                    "size": f_dlc["size"],
                    "sha256": f_dlc["sha256"],
                },
            },
        ],
    }
    r2 = gc("stage", {"plan": plan_v3_nested, "files": [kept_dlc]}, dev=img)
    eq(r2, {"written": 0, "verified": True})
    fsck(img)

    before = sha256_file(img)
    # Schema 2 rejects asset_add and asset_remove.
    gc("stage", {"plan": dict(plan_v3, schema=2), "files": [kept_dlc]}, dev=img, ok="invalid")
    gc("stage", {"plan": {"schema": 2, "id": "x", "changes": [plan_v3["changes"][1]]},
                 "files": []}, dev=img, ok="invalid")
    # Missing .gzla in files[], wrong sha256, wrong size, bad name, bad mount, bad ext.
    gc("stage", {"plan": plan_v3, "files": []}, dev=img, ok="invalid")
    bad = json.loads(json.dumps(plan_v3))
    bad["changes"][0]["sha256"] = "0" * 64
    gc("stage", {"plan": bad, "files": [kept_dlc]}, dev=img, ok="invalid")
    bad = json.loads(json.dumps(plan_v3))
    bad["changes"][0]["size"] = f_dlc["size"] + 1
    gc("stage", {"plan": bad, "files": [kept_dlc]}, dev=img, ok="invalid")
    bad = json.loads(json.dumps(plan_v3))
    bad["changes"][0]["mount"] = ".gizlet/bad"
    gc("stage", {"plan": bad, "files": [kept_dlc]}, dev=img, ok="invalid")
    bad = json.loads(json.dumps(plan_v3))
    bad["changes"][1]["name"] = "BadName"
    gc("stage", {"plan": bad, "files": [kept_dlc]}, dev=img, ok="invalid")
    eq(sha256_file(img), before, "rejected inbox v3 stages wrote nothing")
    fsck(img)


# ---------------------------------------------------------------- files

def nfd(s):
    return unicodedata.normalize("NFD", s)


@test
def test_put_ls_get_rm():
    img = base_fs()
    src = fresh_dir("put-src")
    music = os.path.join(src, "Music")
    layout = {
        "Music/晴天.mp3": os.urandom(5000),
        "Music/sub/b.txt": b"hello\n",
        "Music/empty": None,
        "Music/._晴天.mp3": b"apple double",
        "Music/.DS_Store": b"ds",
        "Music/sub/Thumbs.db": b"t",
        "Music/sub/Desktop.ini": b"d",
        "Music/.hidden": b"kept",
        "Music/" + nfd("Café.txt"): b"nfd name",
    }
    make_host_tree(src, layout)
    os.symlink("晴天.mp3", os.path.join(music, "link.mp3"))
    os.mkfifo(os.path.join(music, "fifo"))
    outside = tree_snapshot(img, "device")
    r = gc("put", {"src": music, "path": HOME}, dev=img)
    eq((r["files"], r["bytes"]), (4, 5000 + 6 + 4 + 8))
    eq(sorted((s["path"], s["reason"]) for s in r["skipped"]), sorted([
        ("Music/._晴天.mp3", "system"), ("Music/.DS_Store", "system"),
        ("Music/sub/Thumbs.db", "system"), ("Music/sub/Desktop.ini", "system"),
        ("Music/link.mp3", "link"), ("Music/fifo", "special")]))
    fsck(img)
    eq(sb_state(img) & VALID_FS, VALID_FS)
    tree = ls_tree(img, HOME)
    eq(sorted(tree), sorted(["Music", "Music/晴天.mp3", "Music/sub", "Music/sub/b.txt", "Music/empty",
                             "Music/.hidden", "Music/Café.txt"]))
    check("Music/" + nfd("Café.txt") not in tree or nfd("Café.txt") == "Café.txt", "NFC")
    for name, (mode, uid, gid, size) in tree.items():
        want = HOME_DIR_MODE if mode & 0o40000 else HOME_FILE_MODE
        eq((oct(mode), uid, gid), (oct(want), HOME_UID, HOME_GID),
           f"owner and mode of {name}")
    eq(cat(img, f"/{HOME}/Music/晴天.mp3"), layout["Music/晴天.mp3"])
    eq(tree_snapshot(img, "device"), outside, "device/ unchanged")

    ls = gc("ls", {"path": HOME + "/Music"}, dev=img)["entries"]
    eq([(e["name"], e["type"], e["bytes"]) for e in ls], [
        (".hidden", "file", 4), ("Café.txt", "file", 8), ("empty", "dir", 0),
        ("sub", "dir", 0), ("晴天.mp3", "file", 5000)])
    mtime = int(os.lstat(os.path.join(music, "晴天.mp3")).st_mtime)
    eq([e["mtime"] for e in ls if e["name"] == "晴天.mp3"], [mtime], "mtime kept")

    # The same folder again: "Music (2)"; the same file again: "晴天 (2).mp3".
    gc("put", {"src": music, "path": HOME}, dev=img)
    gc("put", {"src": os.path.join(music, "晴天.mp3"), "path": HOME + "/Music"}, dev=img)
    gc("put", {"src": os.path.join(music, "晴天.mp3"), "path": HOME + "/Music"}, dev=img)
    names = [e["name"] for e in gc("ls", {"path": HOME}, dev=img)["entries"]]
    eq(names, ["Music", "Music (2)"])
    names = [e["name"] for e in gc("ls", {"path": HOME + "/Music"}, dev=img)["entries"]]
    check({"晴天 (2).mp3", "晴天 (3).mp3"} <= set(names), names)
    fsck(img)
    # Into a folder root made: the new file is the home user's, the folder
    # stays as it was.
    debugfs(img, [f"mkdir /{HOME}/rooted"], write=True)
    gc("put", {"src": os.path.join(music, "sub", "b.txt"), "path": HOME + "/rooted"}, dev=img)
    tree = ls_tree(img, HOME)
    eq((oct(tree["rooted"][0]),) + tree["rooted"][1:3], (oct(0o40755), 0, 0), "rooted folder")
    eq((oct(tree["rooted/b.txt"][0]),) + tree["rooted/b.txt"][1:3],
       (oct(HOME_FILE_MODE), HOME_UID, HOME_GID), "rooted/b.txt")
    gc("rm", {"path": HOME + "/rooted"}, dev=img)
    fsck(img)

    # Out again.
    out = path("put-out")
    shutil.rmtree(out, ignore_errors=True)
    r = gc("get", {"path": HOME + "/Music", "dest": out, "names": "macos"}, dev=img)
    eq((r["files"], r["skipped"]), (6, 0))
    eq(open(os.path.join(out, "晴天.mp3"), "rb").read(), layout["Music/晴天.mp3"])
    eq(open(os.path.join(out, "sub", "b.txt"), "rb").read(), b"hello\n")
    check(os.path.isdir(os.path.join(out, "empty")), "empty folder")
    eq(int(os.path.getmtime(os.path.join(out, "晴天.mp3"))), mtime, "mtime out")
    gc("get", {"path": HOME + "/Music", "dest": out}, dev=img, ok="exists")
    one = path("one.mp3")
    if os.path.exists(one):
        os.remove(one)
    eq(gc("get", {"path": HOME + "/Music/晴天.mp3", "dest": one}, dev=img)["files"], 1)
    eq(open(one, "rb").read(), layout["Music/晴天.mp3"])

    # Remove a file and a tree.
    free0 = gc("open", dev=img)["free_bytes"]
    gc("rm", {"path": HOME + "/Music/晴天 (2).mp3"}, dev=img)
    gc("rm", {"path": HOME + "/Music (2)"}, dev=img)
    gc("rm", {"path": HOME + "/Music (2)"}, dev=img, ok="not_found")
    eq([e["name"] for e in gc("ls", {"path": HOME}, dev=img)["entries"]], ["Music"])
    check(gc("open", dev=img)["free_bytes"] > free0, "space comes back")
    fsck(img)
    gc("rm", {"path": HOME + "/Music"}, dev=img)
    eq(gc("ls", {"path": HOME}, dev=img)["entries"], [])
    fsck(img)
    eq(tree_snapshot(img, "device"), outside, "device/ unchanged")


@test
def test_put_too_long_and_no_space():
    img = base_fs("small.img", 64 * MiB)
    src = fresh_dir("put-long")
    # U+0958 is 3 bytes and has no composed form: NFC doubles it to 6.
    long_name = "क़" * 80 + ".txt"
    try:
        with open(os.path.join(src, long_name), "w") as f:
            f.write("x")
        made = True
    except OSError:
        made = False
    if made:
        r = gc("put", {"src": src, "path": HOME}, dev=img)
        eq([s["reason"] for s in r["skipped"]], ["too_long"])
        fsck(img)
    free = gc("open", dev=img)["free_bytes"]
    big = path("big.bin")
    with open(big, "wb") as f:
        f.truncate(free + 1)
    with open(img, "rb") as fh:
        before = fh.read()
    e = gc("put", {"src": big, "path": HOME}, dev=img, ok="no_space")
    eq(e["free"], free)
    check(e["needed"] > free, "needed")
    with open(img, "rb") as fh:
        eq(fh.read() == before, True, "no_space wrote to the card")
    return "" if made else "long names not supported by this host filesystem"


@test
def test_get_names():
    img = base_fs()
    src = fresh_dir("names-src")
    names = ["12:30 录音.mp3", "a.txt", 'q?"<>|*.txt', "CON.txt", "trail.", "back\\slash",
             "a (2).txt", "CONIN$", "conout$.log", "COM¹.txt", "com0", "LPT³", "con .txt",
             "COM10.txt", "CONINX.txt", "lpt¹x"]
    made = []
    for n in names:
        try:
            with open(os.path.join(src, n), "w") as f:
                f.write(n)
            made.append(n)
        except OSError:
            pass
    gc("put", {"src": src, "path": HOME}, dev=img)
    # A name that differs only in case, which this computer may not allow.
    upper = path("upper.txt")
    with open(upper, "w") as f:
        f.write("A.txt")
    debugfs(img, [f"write {upper} /{HOME}/names-src/A.txt",
                  f"write {upper} /{HOME}/names-src/.x.gizlet-part"], write=True)
    eq(sorted(e["name"] for e in gc("ls", {"path": HOME + "/names-src"}, dev=img)["entries"]),
       sorted(made + ["A.txt"]), "ls hides .gizlet-part")
    win = path("names-win")
    shutil.rmtree(win, ignore_errors=True)
    r = gc("get", {"path": HOME + "/names-src", "dest": win, "names": "windows"}, dev=img)
    eq(r["files"], len(made) + 1)
    got = {n: open(os.path.join(win, n)).read() for n in os.listdir(win)}
    expect = {"12_30 录音.mp3": "12:30 录音.mp3", "q______.txt": 'q?"<>|*.txt',
              "CON_.txt": "CON.txt", "trail_": "trail.", "back_slash": "back\\slash",
              "A.txt": "A.txt", "a (3).txt": "a.txt", "a (2).txt": "a (2).txt",
              # Every device name Windows keeps, as gizlet/windows' WindowsNames.
              "CONIN$_": "CONIN$", "conout$_.log": "conout$.log", "COM¹_.txt": "COM¹.txt",
              "com0_": "com0", "LPT³_": "LPT³", "con _.txt": "con .txt",
              "COM10.txt": "COM10.txt", "CONINX.txt": "CONINX.txt", "lpt¹x": "lpt¹x"}
    expect = {k: v for k, v in expect.items() if v in made or v == "A.txt"}
    if not (os.path.exists(os.path.join(win, "A.txt")) and os.path.exists(os.path.join(win, "a.txt"))):
        # A case-insensitive computer: compare without case.
        eq({k.lower(): v for k, v in got.items()}, {k.lower(): v for k, v in expect.items()})
    else:
        eq(got, expect)
    mac = path("names-mac")
    shutil.rmtree(mac, ignore_errors=True)
    r = gc("get", {"path": HOME + "/names-src", "dest": mac, "names": "macos"}, dev=img)
    got = {n: open(os.path.join(mac, n)).read() for n in os.listdir(mac)}
    check(got.get("A.txt") == "A.txt" and got.get("a (3).txt") == "a.txt",
          f"case collision in macos mode: {sorted(got)}")
    check("12:30 录音.mp3" not in made or got.get("12:30 录音.mp3") == "12:30 录音.mp3",
          "macos keeps :")


@test
def test_path_rules():
    img = base_fs()
    debugfs(img, [f"symlink /{HOME}/evil /device", f"mkdir /{HOME}/real",
                  f"symlink /profiles/{PROFILE}/link /profiles/{PROFILE}/home"], write=True)
    src = path("escape.txt")
    with open(src, "w") as f:
        f.write("x")
    before = tree_snapshot(img, "device")
    bad = ["", "/" + HOME, "device", "device/inbox", "profiles", f"profiles/{PROFILE}",
           f"profiles/{PROFILE}/apps", f"profiles/{PROFILE}/home/../apps",
           f"profiles/{PROFILE}/home/./real", f"profiles/{PROFILE}//home",
           f"profiles/{PROFILE}/home/", "profiles/../device/home", f"{HOME}/evil",
           f"{HOME}/evil/inbox", f"profiles/{PROFILE}/link", f"profiles/{PROFILE}/link/real",
           "profiles/./home", "profiles/.new-x/home", "x/" + PROFILE + "/home"]
    for p in bad:
        gc("ls", {"path": p}, dev=img, ok="forbidden")
        gc("put", {"src": src, "path": p}, dev=img, ok="forbidden")
        gc("get", {"path": p, "dest": path("escape-out")}, dev=img, ok="forbidden")
        if p not in (f"{HOME}/evil",):
            gc("rm", {"path": p}, dev=img, ok="forbidden")
    gc("rm", {"path": HOME}, dev=img, ok="forbidden")
    gc("ls", {"path": "profiles/ffffffffffffffff/home"}, dev=img, ok="not_found")
    check(not os.path.exists(path("escape-out")), "nothing copied out")
    # Removing the link itself is fine; what it points to stays.
    gc("rm", {"path": f"{HOME}/evil"}, dev=img)
    eq(tree_snapshot(img, "device"), before, "device/ unchanged")
    fsck(img)


@test
def test_deep_tree():
    img = base_fs()
    src = fresh_dir("deep")
    rel = "/".join(f"d{i:02d}" for i in range(60))
    make_host_tree(src, {rel + "/leaf.txt": b"deep", "d00/top.txt": b"top"})
    many = os.path.join(src, "d00", "many")
    os.makedirs(many)
    for i in range(600):
        with open(os.path.join(many, f"file-{i:04d}.txt"), "w") as f:
            f.write(str(i))
    r = gc("put", {"src": os.path.join(src, "d00"), "path": HOME}, dev=img)
    eq(r["files"], 602)
    fsck(img)
    eq(cat(img, f"/{HOME}/{rel}/leaf.txt"), b"deep")
    eq(len(gc("ls", {"path": HOME + "/d00/many"}, dev=img)["entries"]), 600)
    out = path("deep-out")
    shutil.rmtree(out, ignore_errors=True)
    eq(gc("get", {"path": HOME + "/d00", "dest": out}, dev=img)["files"], 602)
    eq(open(os.path.join(out, rel[4:], "leaf.txt"), "rb").read(), b"deep")
    gc("rm", {"path": HOME + "/d00"}, dev=img)
    fsck(img)
    eq(dumpe2fs_h(img)["Free inodes"], dumpe2fs_h(path("cache-base.img"))["Free inodes"])


@test
def test_large_file():
    size = int(os.environ.get("GC_TEST_LARGE_MB", "4200")) * MiB
    img = path("large.img")
    if os.path.exists(img):
        os.remove(img)
    mkfs(img, size + 2 * GiB)
    big = path("large.bin")
    sha = write_random(big, size, 7)
    r = gc("put", {"src": big, "path": HOME}, dev=img)
    eq(r["bytes"], size)
    os.remove(big)
    fsck(img)
    if size > 2 * GiB:
        check("large_file" in dumpe2fs_h(img)["Filesystem features"], "large_file feature")
    out = path("large.out")
    if os.path.exists(out):
        os.remove(out)
    s = Serve(img)
    r, progress = s.request("get", path=HOME + "/large.bin", dest=out)
    eq(s.finish(), 0)
    eq(r["bytes"], size)
    check(len(progress) >= 1 and progress[-1]["total"] == size, "get progress")
    eq(sha256_file(out), sha, "large file round trip")
    os.remove(out)
    gc("rm", {"path": HOME + "/large.bin"}, dev=img)
    fsck(img)
    os.remove(img)
    return f"{size // MiB} MiB"


# ---------------------------------------------------------------- states

@test
def test_interrupted_flag():
    img = base_fs()
    patch_sb(img, 0, lambda sb: struct.pack_into("<H", sb, 0x3A, 0))
    r = gc("open", dev=img)
    eq((r["state"], r["writable"]), ("interrupted", False))
    gc("info", dev=img)
    gc("ls", {"path": HOME}, dev=img)
    src = path("i.txt")
    with open(src, "w") as f:
        f.write("x")
    gc("put", {"src": src, "path": HOME}, dev=img, ok="interrupted")
    gc("stage", {"plan": None}, dev=img, ok="interrupted")
    eq(sb_state(img), 0, "interrupted card left alone")
    rc, out = fsck_preen(img)
    check(rc in (0, 1), out)
    eq(gc("open", dev=img)["state"], "clean")
    # Errors recorded in the superblock.
    patch_sb(img, 0, lambda sb: struct.pack_into("<H", sb, 0x3A, VALID_FS | ERROR_FS))
    r = gc("open", dev=img)
    eq((r["state"], r["writable"]), ("errors", False))
    gc("put", {"src": src, "path": HOME}, dev=img, ok="fs_errors")


@test
def test_check_finds_corruption():
    img = base_fs()
    out = run([tool("dumpe2fs"), img]).stdout.decode()
    import re
    blk = int(re.search(r"Block bitmap at (\d+)", out).group(1))
    with open(img, "r+b") as f:
        f.seek(blk * 4096 + 2000)
        b = f.read(1)
        f.seek(blk * 4096 + 2000)
        f.write(bytes([b[0] ^ 0xFF]))
    r = gc("check", dev=img)
    eq(r["ok"], False)
    check(r["problems"], "problems")
    src = path("c.txt")
    with open(src, "w") as f:
        f.write("x")
    s = Serve(img)
    s.request("put", ok="fs_errors", src=src, path=HOME)
    r, _ = s.request("open")
    eq((r["state"], r["writable"]), ("errors", False))
    s.request("close")
    eq(s.finish(), 0)


@test
def test_killed_write():
    img = base_fs()
    big = path("killed.bin")
    write_random(big, 120 * MiB, 8)
    s = Serve(img)
    s.send_raw(json.dumps({"id": 1, "op": "put", "src": big, "path": HOME}))
    while True:
        ev = s.read()
        check("progress" in ev, f"put finished before it was killed: {ev}")
        if ev["progress"]["done"] > 20 * MiB:
            break
    s.kill()
    r = gc("open", dev=img)
    eq((r["state"], r["writable"]), ("interrupted", False))
    eq(gc("ls", {"path": HOME}, dev=img)["entries"], [], "no half file shown")
    rc, out = fsck_preen(img)
    check(rc in (0, 1), f"e2fsck -p: {rc} {out}")
    fsck(img)
    eq(gc("open", dev=img)["state"], "clean")
    check(any(n.endswith(".gizlet-part") for n in ls_tree(img, HOME)), "the part file is there")
    small = path("small.txt")
    with open(small, "w") as f:
        f.write("small")
    gc("put", {"src": small, "path": HOME}, dev=img)
    eq(sorted(ls_tree(img, HOME)), ["small.txt"], "the part file is gone")
    fsck(img)


@test
def test_stop_signal():
    img = base_fs()
    big = path("stopped.bin")
    write_random(big, 120 * MiB, 9)
    s = Serve(img)
    s.send_raw(json.dumps({"id": 1, "op": "put", "src": big, "path": HOME}))
    while True:
        ev = s.read()
        if ev["progress"]["done"] > 10 * MiB:
            break
    s.p.send_signal(signal.SIGTERM)
    while True:
        ev = s.read()
        if "progress" not in ev:
            break
    eq((ev["ok"], ev["error"]["code"]), (False, "interrupted"))
    eq(s.p.wait(30), 0)
    eq(sb_state(img) & VALID_FS, VALID_FS, "stopping restores the valid flag")
    eq(sorted(ls_tree(img, HOME)), [], "the partial file is removed")
    fsck(img)


@test
def test_journal_replay():
    img = base_fs()
    d = fresh_dir("journal")
    a, b = os.path.join(d, "a.bin"), os.path.join(d, "b.bin")
    with open(a, "wb") as f:
        f.write(b"A" * 8192)
    with open(b, "wb") as f:
        f.write(b"B" * 8192)
    gc("put", {"src": a, "path": HOME}, dev=img)
    out = debugfs(img, [f"bmap /{HOME}/a.bin 0", f"bmap /{HOME}/a.bin 1"])
    blocks = [l.strip() for l in out.splitlines() if l.strip().isdigit()]
    eq(len(blocks), 2)
    # Two transactions: block 0 of a.bin becomes B; block 1 is written and
    # then revoked, so it must keep A.
    debugfs(img, ["jo -c", f"jw -b {blocks[0]},{blocks[1]} {b}", "jc",
                  "jo", f"jw -r {blocks[1]}", "jc"], write=True)
    check("needs_recovery" in dumpe2fs_h(img)["Filesystem features"], "needs recovery")
    replayed_by_e2fsck = path("journal-e2fsck.img")
    shutil.copyfile(img, replayed_by_e2fsck)
    fsck(replayed_by_e2fsck, fix=True)
    r = gc("open", dev=img)
    eq((r["state"], r["writable"]), ("recovered", True))
    check("needs_recovery" not in dumpe2fs_h(img)["Filesystem features"], "recovered")
    fsck(img)
    content = cat(img, f"/{HOME}/a.bin")
    eq(content, b"B" * 4096 + b"A" * 4096)
    eq(content, cat(replayed_by_e2fsck, f"/{HOME}/a.bin"), "same as e2fsck's replay")
    # A read-only card cannot be replayed.
    debugfs(img, ["jo -c", f"jw -b {blocks[1]} {b}", "jc"], write=True)
    os.chmod(img, 0o444)
    try:
        if os.geteuid() != 0:
            gc("open", dev=img, ok="forbidden")
    finally:
        os.chmod(img, 0o644)


@test
def test_journal_replay_mounted():
    """A card the kernel had mounted when the power went (Linux, root)."""
    if os.environ.get("GC_TEST_MOUNT") != "1":
        return "skipped (GC_TEST_MOUNT=1 on Linux with sudo)"
    img = base_fs()
    mnt = fresh_dir("mnt")
    snap = path("mounted-snapshot.img")
    run(["sudo", "mount", "-o", "loop", img, mnt])
    try:
        home = os.path.join(mnt, HOME)
        run(["sudo", "mkdir", "-p", f"{home}/Photos/2026"])
        for i in range(50):
            run(["sudo", "sh", "-c", f"head -c {1000 + i * 3000} /dev/urandom > {home}/Photos/2026/p{i}.jpg"])
        run(["sudo", "rm", f"{home}/Photos/2026/p7.jpg"])
        run(["sudo", "mkdir", f"{mnt}/device/inbox"])
        run(["sudo", "sh", "-c", f"echo '{{}}' > {mnt}/device/inbox/results.json"])
        run(["sync"])
        hashes = {}
        for i in range(50):
            if i != 7:
                hashes[f"p{i}.jpg"] = run(["sudo", "sha256sum", f"{home}/Photos/2026/p{i}.jpg"]
                                          ).stdout.decode().split()[0]
        run(["sudo", "cp", "--sparse=always", img, snap])
        run(["sudo", "chown", str(os.getuid()), snap])
    finally:
        run(["sudo", "umount", mnt])
    check("needs_recovery" in dumpe2fs_h(snap)["Filesystem features"], "snapshot needs recovery")
    by_e2fsck = path("mounted-e2fsck.img")
    shutil.copyfile(snap, by_e2fsck)
    fsck(by_e2fsck, fix=True)
    eq(gc("open", dev=snap)["state"], "recovered")
    fsck(snap)
    eq(gc("check", dev=snap)["ok"], True)
    names = sorted(e["name"] for e in gc("ls", {"path": HOME + "/Photos/2026"}, dev=snap)["entries"])
    eq(names, sorted(hashes))
    import hashlib
    for name, h in hashes.items():
        eq(hashlib.sha256(cat(snap, f"/{HOME}/Photos/2026/{name}")).hexdigest(), h, name)
    eq(ls_tree(snap, "profiles"), ls_tree(by_e2fsck, "profiles"), "same tree as e2fsck's replay")
    eq(gc("info", dev=snap)["results"], {})
    # And it takes writes afterwards.
    src = path("after.txt")
    with open(src, "w") as f:
        f.write("after")
    gc("put", {"src": src, "path": HOME}, dev=snap)
    fsck(snap)


# ---------------------------------------------------------------- crashes

def crash_fixture(d):
    """A small card with a staged plan and some files in the home folder,
    and the requests of a session that changes all of it."""
    img = path("crash-base.img")
    mkfs(img, 48 * MiB)
    keep = package(d, "keep-1.0.0-aarch64-unknown-linux-gnu-lite.gzl", 20000, 21)
    old = package(d, "change-1.0.0-aarch64-unknown-linux-gnu-lite.gzl", 30000, 22)
    gone = package(d, "gone-1.0.0-aarch64-unknown-linux-gnu-lite.gzl", 10000, 23)
    olddir = {"name": "system-v0.5.0", "src": system_dir(d, "v0.5.0")}
    old_plan = plan_for([keep, old, gone], [olddir])
    gc("stage", {"plan": old_plan, "files": [keep, old, gone], "dirs": [olddir]}, dev=img)
    src = fresh_dir("crash-src")
    make_host_tree(src, {"Old/a.txt": b"a" * 5000, "Old/sub/b.txt": b"b" * 9000,
                         "Same.txt": b"first"})
    gc("put", {"src": os.path.join(src, "Old"), "path": HOME}, dev=img)
    gc("put", {"src": os.path.join(src, "Same.txt"), "path": HOME}, dev=img)
    fsck(img)
    new_d = os.path.join(d, "new")
    os.makedirs(new_d, exist_ok=True)
    changed = package(new_d, old["name"], 30000, 24)
    added = package(new_d, "added-2.0.0-aarch64-unknown-linux-gnu-lite.gzl", 15000, 25)
    newdir = {"name": "system-v0.5.0", "src": system_dir(new_d, "v0.5.0")}
    new_plan = plan_for([keep, changed, added], [newdir])
    new_plan["id"] = "20261207T120000Z-beef"
    make_host_tree(src, {"New/x.txt": b"x" * 7000, "New/deep/y.txt": b"y" * 100,
                         "Same.txt": b"second"})
    kept = {k: keep[k] for k in ("name", "size", "sha256")}  # no src: already in the inbox
    requests = [
        {"op": "stage", "plan": new_plan, "files": [kept, changed, added], "dirs": [newdir]},
        {"op": "put", "src": os.path.join(src, "New"), "path": HOME},
        {"op": "put", "src": os.path.join(src, "Same.txt"), "path": HOME},
        {"op": "rm", "path": HOME + "/Old"},
        {"op": "close"},
    ]
    return img, old_plan, new_plan, [keep, changed, added], requests


def run_session(img, requests, crash_after=None):
    env = dict(os.environ)
    if crash_after is not None:
        env["GIZLET_CARD_TEST_CRASH_AFTER"] = str(crash_after)
    text = "".join(json.dumps(dict(r, id=i)) + "\n" for i, r in enumerate(requests))
    p = subprocess.run([BIN, "--device", img, "serve"], input=text.encode(),
                       capture_output=True, env=env)
    events = [json.loads(l) for l in p.stdout.decode().splitlines()]
    return p.returncode, [e for e in events if "progress" not in e]


@test
def test_crash_anywhere():
    """The card pulled before any write of a session: e2fsck -p (what the
    handheld runs) repairs it without asking, and plan.json is the old plan,
    the new plan with all its files, or absent."""
    import hashlib
    d = fresh_dir("crash")
    base, old_plan, new_plan, new_files, requests = crash_fixture(d)
    shutil.copyfile(base, path("crash-count.img"))
    rc, events = run_session(path("crash-count.img"), requests, crash_after=10 ** 9)
    eq(rc, 0, f"uncut session: {events}")
    check(all(e["ok"] for e in events), events)
    fsck(path("crash-count.img"))
    step = int(os.environ.get("GC_TEST_CRASH_STEP", "1"))
    img = path("crash.img")
    n, seen = 0, {"old": 0, "new": 0, "none": 0}
    while True:
        shutil.copyfile(base, img)
        rc, events = run_session(img, requests, crash_after=n)
        if rc == 0:
            break
        eq(rc, 99, f"crash exit at write {n}: {events}")
        if sb_state(img) & VALID_FS == 0:
            prc, out = fsck_preen(img)
            check(prc in (0, 1), f"e2fsck -p after write {n} returned {prc}:\n{out}")
        try:
            fsck(img)
        except Failure as e:
            raise Failure(f"after write {n} (and e2fsck -p): {e}")
        inbox = ls_tree(img, "device/inbox")
        if "plan.json" in inbox:
            plan = json.loads(cat(img, "/device/inbox/plan.json"))
            if plan == new_plan:
                seen["new"] += 1
                for f in new_files:
                    eq(hashlib.sha256(cat(img, f"/device/inbox/{f['name']}")).hexdigest(),
                       f["sha256"], f"{f['name']} with the new plan after write {n}")
            else:
                eq(plan, old_plan, f"plan.json after write {n}")
                seen["old"] += 1
        else:
            seen["none"] += 1
        names = [e["name"] for e in gc("ls", {"path": HOME}, dev=img)["entries"]]
        check(not any(x.endswith(".gizlet-part") for x in names), names)
        n += step
    check(events[-1]["ok"] and events[-1]["result"]["check"]["ok"], events[-1])
    return f"{n} writes, cut before each" + (f" {step}th" if step > 1 else "") + \
        f"; plan old/new/absent: {seen['old']}/{seen['new']}/{seen['none']}"


@test
def test_fd():
    """--fd: an inherited descriptor, as macOS authopen hands it over."""
    if os.name == "nt":
        return "skipped on Windows"
    disk = path("fd-disk.img")
    make_disk(disk, base_fs(), 700 * MiB)
    off = P3_START * 512
    src = path("fd.txt")
    with open(src, "w") as f:
        f.write("via fd")
    fd = os.open(disk, os.O_RDWR)
    try:
        for op, args in (("open", None), ("put", {"src": src, "path": HOME}), ("close", None)):
            cmd = [BIN, "--fd", str(fd), "--offset", str(off), op] + \
                ([json.dumps(args)] if args else [])
            p = subprocess.run(cmd, pass_fds=(fd,), capture_output=True)
            r = json.loads(p.stdout)
            check(r["ok"], r)
            if op == "open":
                eq((r["result"]["state"], r["result"]["writable"]), ("clean", True))
    finally:
        os.close(fd)
    fsck(disk, off)
    eq(cat(disk, f"/{HOME}/fd.txt", off), b"via fd")
    fd = os.open(disk, os.O_RDONLY)
    try:
        p = subprocess.run([BIN, "--fd", str(fd), "--offset", str(off), "open"],
                           pass_fds=(fd,), capture_output=True)
        r = json.loads(p.stdout)["result"]
        eq((r["state"], r["writable"]), ("clean", False))
    finally:
        os.close(fd)


@test
def test_handle_arguments():
    """--handle takes a Windows handle value; elsewhere it is unsupported."""
    img = base_fs()
    for args in (["--handle", "0"], ["--handle", "6"], ["--handle", "-4"], ["--handle", "x"],
                 ["--handle", str(1 << 32)], ["--handle", "4", "--device", img],
                 ["--handle", "4", "--fd", "3"], ["--handle"]):
        p = subprocess.run([BIN] + args + ["open"], capture_output=True)
        eq(p.returncode, 2, f"{args}: {p.stdout!r} {p.stderr!r}")
    if os.name != "nt":
        gc("open", extra=["--handle", "4"], ok="unsupported")


# ---------------------------------------------------------------- serve

@test
def test_serve_protocol():
    img = base_fs()
    s = Serve(img)
    r, _ = s.request("open")
    eq(r["state"], "clean")
    r, _ = s.request("open")
    eq(r["state"], "clean", "open is idempotent")
    s.send_raw(json.dumps({"id": "str-id", "op": "info"}))
    ev = s.read()
    eq((ev["id"], ev["ok"]), ("str-id", True))
    s.send_raw("{not json")
    ev = s.read()
    eq((ev["id"], ev["ok"], ev["error"]["code"]), (None, False, "invalid"))
    s.send_raw("")
    s.send_raw(json.dumps({"id": 7}))
    ev = s.read()
    eq((ev["id"], ev["error"]["code"]), (7, "invalid"))
    s.request("frobnicate", ok="unsupported")
    s.request("grow", ok="unsupported")
    src = path("serve.txt")
    with open(src, "w") as f:
        f.write("serve")
    s.request("put", src=src, path=HOME)
    eq(sb_state(img) & VALID_FS, 0, "valid flag cleared while writing")
    eq(s.finish(), 0, "end of input closes")
    eq(sb_state(img) & VALID_FS, VALID_FS, "end of input restores the valid flag")
    fsck(img)
    # One-shot commands close after themselves.
    gc("rm", {"path": HOME + "/serve.txt"}, dev=img)
    eq(sb_state(img) & VALID_FS, VALID_FS)
    eq(gc("close", dev=img), {"check": {"ok": True, "problems": []}})
    p = run([BIN, "--device", img, "ls", "not json"], check_rc=False)
    eq(p.returncode, 1)
    eq(json.loads(p.stdout)["error"]["code"], "invalid")
    gc_h = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "src", "gc.h")
    version = [l.split('"')[1] for l in open(gc_h) if l.startswith("#define GC_VERSION ")][0]
    eq(run([BIN, "--version"]).stdout.decode().strip(), f"gizlet-card {version}")


# ---------------------------------------------------------------- grow

def grow_disk(name, disk_bytes, fs_source=None):
    disk = path(name)
    if os.path.exists(disk):
        os.remove(disk)
    if fs_source is None and IMAGE:
        with open(disk, "wb") as out, open(IMAGE, "rb") as src:
            shutil.copyfileobj(src, out, 4 * MiB)
            out.truncate(disk_bytes)
    else:
        make_disk(disk, fs_source or path("cache-image128.img"), disk_bytes)
    return disk


def fs_numbers(img, offset):
    h = dumpe2fs_h(img, offset)
    return {k: int(h[k]) for k in ("Block count", "Inode count", "Free blocks", "Free inodes")}


@test
def test_grow():
    if not IMAGE:
        cached = path("cache-image128.img")
        if not os.path.exists(cached):
            mkfs(cached, 128 * MiB)
    off = P3_START * 512
    results = []
    for gib in (2, 32):
        size = gib * GiB
        disk = grow_disk(f"grow-{gib}.img", size)
        before = tree_snapshot(disk, "device", off)
        r = gc("grow", dev=disk)
        part = (size // 512) // 2048 * 2048 - P3_START
        eq((r["grown"], r["sectors"]), (True, part))
        eq(struct.unpack_from("<I", open(disk, "rb").read(512), 446 + 32 + 12)[0], part)
        fsck(disk, off)
        nums = fs_numbers(disk, off)
        eq(nums["Block count"], r["blocks"])
        check(r["blocks"] * 4096 <= part * 512 < r["blocks"] * 4096 + 2 * 32768 * 4096, "fills it")
        eq(tree_snapshot(disk, "device", off), before, "contents unchanged")
        # resize2fs on the same partition gives the same filesystem size.
        ref = path(f"grow-{gib}-resize2fs.img")
        with open(ref, "wb") as out:
            out.truncate(part * 512)
        src = IMAGE or path("cache-image128.img")
        with open(src, "rb") as f, open(ref, "r+b") as out:
            f.seek(off if IMAGE else 0)
            out.write(f.read(128 * MiB))
        run([tool("resize2fs"), "-f", ref])
        fsck(ref)
        eq(fs_numbers(ref, 0), nums, f"same as resize2fs at {gib} GiB")
        os.remove(ref)
        # Growing again does nothing; the grown filesystem takes writes.
        eq(gc("grow", dev=disk)["grown"], False)
        src_file = path("grown.bin")
        write_random(src_file, 50 * MiB, 10)
        r2 = gc("open", dev=disk, offset=off)
        check(r2["free_bytes"] > part * 512 * 0.85, f"space after grow: {r2['free_bytes']}")
        if not list(gc("info", dev=disk, offset=off)["profiles"]):
            ini = path("profile.ini")
            debugfs(disk, [f"mkdir /profiles/{PROFILE}", f"mkdir /profiles/{PROFILE}/home",
                           f"write {ini} /profiles/{PROFILE}/profile.ini"], off, write=True)
        gc("put", {"src": src_file, "path": HOME}, dev=disk, offset=off)
        fsck(disk, off)
        results.append(f"{gib} GiB: {r['blocks']} blocks")
        os.remove(disk)
    # Not the last partition, no room, read-only, --offset.
    disk = grow_disk("grow-nolast.img", 2 * GiB)
    with open(disk, "r+b") as f:
        raw = bytearray(f.read(512))
        struct.pack_into("<B", raw, 446 + 48 + 4, 0x83)
        struct.pack_into("<II", raw, 446 + 48 + 8, (2 * GiB // 512) - 4096, 2048)
        f.seek(0)
        f.write(raw)
    eq(gc("grow", dev=disk)["grown"], False)
    disk = grow_disk("grow-full.img", P3_START * 512 + 128 * MiB + 512 * 1024)
    eq(gc("grow", dev=disk)["grown"], False)
    gc("grow", dev=disk, offset=P3_START * 512, ok="invalid")
    return "; ".join(results)


def _exfat_boot_csum(data):
    s = 0
    for i, b in enumerate(data):
        if i in (106, 107, 112):
            continue
        s = (((s & 1) << 31) | (s >> 1)) + b
        s &= 0xFFFFFFFF
    return s


def _exfat_table_csum(data):
    s = 0
    for b in data:
        s = (((s & 1) << 31) | (s >> 1)) + b
        s &= 0xFFFFFFFF
    return s


def _exfat_set_csum(data):
    s = 0
    for i, b in enumerate(data):
        if i in (2, 3):
            continue
        s = (((s & 1) << 15) | (s >> 1)) + b
        s &= 0xFFFF
    return s


def _exfat_name_hash(name):
    u = name.upper().encode("utf-16le")
    h = 0
    for b in u:
        h = (((h & 1) << 15) | (h >> 1)) + b
        h &= 0xFFFF
    return h


def _extract_sparse_slice(src_path, dst_path, offset, length):
    with open(src_path, "rb") as src, open(dst_path, "wb") as dst:
        dst.truncate(length)
        end = offset + length
        if hasattr(os, "SEEK_DATA") and hasattr(os, "SEEK_HOLE"):
            fd = src.fileno()
            cur = offset
            try:
                while cur < end:
                    data_start = os.lseek(fd, cur, os.SEEK_DATA)
                    if data_start >= end:
                        break
                    hole_start = os.lseek(fd, data_start, os.SEEK_HOLE)
                    run_end = min(hole_start, end)
                    os.lseek(fd, data_start, os.SEEK_SET)
                    dst.seek(data_start - offset)
                    rem = run_end - data_start
                    while rem > 0:
                        buf = os.read(fd, min(rem, 4 * MiB))
                        if not buf:
                            break
                        dst.write(buf)
                        rem -= len(buf)
                    cur = run_end
                return
            except OSError as e:
                if e.errno == errno.ENXIO:
                    return
        src.seek(offset)
        rem, pos = length, 0
        while rem > 0:
            chunk = src.read(min(rem, 4 * MiB))
            if not chunk:
                break
            if chunk.count(0) != len(chunk):
                dst.seek(pos)
                dst.write(chunk)
            pos += len(chunk)
            rem -= len(chunk)


def verify_exfat_p4(disk, p4_start, p4_sectors, expect_label="GIZLETDATA",
                    expect_dirs=("apps", "shared"), run_os_fsck=True):
    """Validates MBR entry 4 and its exFAT filesystem against the Microsoft
    exFAT specification, plus Apple fsck_exfat (macOS) or exfatprogs fsck.exfat
    (Linux) when available."""
    part_off = p4_start * 512
    with open(disk, "rb") as f:
        mbr_bytes = f.read(512)
        eq(mbr_bytes[510:512], b"\x55\xaa", "MBR signature")
        e4 = mbr_bytes[494:510]
        eq(e4[4], 0x07, "MBR p4 type 0x07")
        eq(struct.unpack_from("<II", e4, 8), (p4_start, p4_sectors), "MBR p4 LBA/sectors")
        p3_start, p3_sectors = struct.unpack_from("<II", mbr_bytes, 446 + 32 + 8)
        check(p4_start >= p3_start + p3_sectors, "p4 after p3")
        check((p4_start + p4_sectors) * 512 <= os.path.getsize(disk), "p4 inside disk")

        # Main and Backup Boot Regions (12 sectors each)
        f.seek(part_off)
        main_boot = f.read(12 * 512)
        backup_boot = f.read(12 * 512)
        eq(main_boot, backup_boot, "backup boot region matches main")
        eq(main_boot[0:3], b"\xeb\x76\x90", "JumpBoot")
        eq(main_boot[3:11], b"EXFAT   ", "FileSystemName")
        eq(main_boot[11:64], b"\x00" * 53, "MustBeZero")
        part_off_field, vol_len = struct.unpack_from("<QQ", main_boot, 64)
        fat_off, fat_len, heap_off, cluster_cnt, root_cl, serial = struct.unpack_from("<6I", main_boot, 80)
        fs_rev, vol_flags = struct.unpack_from("<HH", main_boot, 104)
        bps_shift, spc_shift, num_fats, drive_sel, pct_in_use = struct.unpack_from("<5B", main_boot, 108)
        eq(part_off_field, p4_start, "PartitionOffset")
        eq(vol_len, p4_sectors, "VolumeLength")
        eq(bps_shift, 9, "512-byte sectors")
        check(spc_shift in (3, 6, 8), f"SectorsPerClusterShift {spc_shift}")
        eq(num_fats, 1, "NumberOfFats")
        eq(fs_rev, 0x0100, "FileSystemRevision 1.00")
        eq(vol_flags, 0, "VolumeFlags clean")
        eq(drive_sel, 0x80, "DriveSelect")
        check(serial != 0, "non-zero VolumeSerialNumber")
        eq(main_boot[510:512], b"\x55\xaa", "BootSignature")
        for s in range(1, 9):
            eq(main_boot[s * 512 + 508:s * 512 + 512], b"\x00\x00\x55\xaa", f"ext boot sig {s}")
        eq(main_boot[9 * 512:11 * 512], b"\x00" * 1024, "OEM & reserved sectors zero")
        want_csum = _exfat_boot_csum(main_boot[:11 * 512])
        eq(main_boot[11 * 512:12 * 512], struct.pack("<I", want_csum) * 128, "BootChecksum sector")

        spc = 1 << spc_shift
        cl_bytes = spc * 512
        check(fat_off >= 24 and fat_off + fat_len <= heap_off, "FAT bounds")
        check(heap_off + cluster_cnt * spc <= vol_len, "Cluster heap bounds")
        check(fat_len * 128 >= cluster_cnt + 2, "FAT covers all clusters")

        # Root directory entries
        heap_byte_off = part_off + heap_off * 512
        f.seek(heap_byte_off + (root_cl - 2) * cl_bytes)
        root_data = f.read(cl_bytes)
        # Entry 0: Volume Label (0x83)
        e0 = root_data[0:32]
        eq(e0[0], 0x83, "volume label entry")
        llen = e0[1]
        eq(e0[2:2 + 2 * llen].decode("utf-16le"), expect_label, "volume label")
        # Entry 1: Allocation Bitmap (0x81)
        e1 = root_data[32:64]
        eq(e1[0], 0x81, "bitmap entry")
        eq(e1[1], 0, "bitmap flags")
        bm_cl, bm_len = struct.unpack_from("<IQ", e1, 20)
        eq(bm_cl, 2, "bitmap starts at cluster 2")
        eq(bm_len, (cluster_cnt + 7) // 8, "bitmap length")
        # Entry 2: Up-case Table (0x82)
        e2 = root_data[64:96]
        eq(e2[0], 0x82, "upcase entry")
        up_csum = struct.unpack_from("<I", e2, 4)[0]
        up_cl, up_len = struct.unpack_from("<IQ", e2, 20)
        eq((up_len, up_csum), (5836, 0xE619D30D), "standard Microsoft upcase table")
        f.seek(heap_byte_off + (up_cl - 2) * cl_bytes)
        up_bytes = f.read(up_len)
        eq(_exfat_table_csum(up_bytes), 0xE619D30D, "upcase data checksum")

        # Subdirectories (apps/, shared/)
        found_dirs = []
        extra_clusters = []
        pos = 96
        while pos < len(root_data) and root_data[pos] != 0:
            eq(root_data[pos], 0x85, "file entry")
            sec_cnt = root_data[pos + 1]
            eq(sec_cnt, 2, "short ASCII dir entry set")
            eset = root_data[pos:pos + 96]
            eq(struct.unpack_from("<H", eset, 2)[0], _exfat_set_csum(eset), "entry set checksum")
            eq(struct.unpack_from("<H", eset, 4)[0], 0x0010, "directory attribute")
            eq(eset[22:25], b"\x80\x80\x80", "UTC offsets valid")
            eq(eset[32], 0xC0, "stream extension")
            eq(eset[33], 0x03, "AllocationPossible | NoFatChain")
            nlen = eset[35]
            nhash = struct.unpack_from("<H", eset, 36)[0]
            vdl = struct.unpack_from("<Q", eset, 40)[0]
            dcl = struct.unpack_from("<I", eset, 52)[0]
            dlen = struct.unpack_from("<Q", eset, 56)[0]
            eq(eset[64], 0xC1, "file name entry")
            eq(eset[65], 0x00, "file name flags")
            dname = eset[66:66 + 2 * nlen].decode("utf-16le")
            eq(nhash, _exfat_name_hash(dname), f"NameHash for {dname}")
            eq((vdl, dlen), (cl_bytes, cl_bytes), f"dir size for {dname}")
            f.seek(heap_byte_off + (dcl - 2) * cl_bytes)
            ddata = f.read(cl_bytes)
            if dname == "shared":
                # shared/ contains launcher/ -> README.md
                lset = ddata[0:96]
                eq(lset[0], 0x85, "launcher file entry")
                eq(lset[1], 2, "launcher entry set count")
                eq(struct.unpack_from("<H", lset, 2)[0], _exfat_set_csum(lset), "launcher checksum")
                eq(struct.unpack_from("<H", lset, 4)[0], 0x0010, "launcher dir attr")
                eq(lset[32], 0xC0, "launcher stream ext")
                eq(lset[33], 0x03, "launcher NoFatChain")
                eq(lset[35], 8, "launcher name len")
                eq(struct.unpack_from("<H", lset, 36)[0], _exfat_name_hash("launcher"), "launcher NameHash")
                lcl = struct.unpack_from("<I", lset, 52)[0]
                eq(lset[66:66 + 16].decode("utf-16le"), "launcher", "launcher name")
                eq(ddata[96:], b"\x00" * (cl_bytes - 96), "shared/ zero tail")

                f.seek(heap_byte_off + (lcl - 2) * cl_bytes)
                ldata = f.read(cl_bytes)
                rset = ldata[0:96]
                eq(rset[0], 0x85, "README.md file entry")
                eq(rset[1], 2, "README.md entry set count")
                eq(struct.unpack_from("<H", rset, 2)[0], _exfat_set_csum(rset), "README.md checksum")
                eq(struct.unpack_from("<H", rset, 4)[0], 0x0020, "README.md archive attr")
                eq(rset[32], 0xC0, "README.md stream ext")
                eq(rset[33], 0x03, "README.md NoFatChain")
                eq(rset[35], 9, "README.md name len")
                eq(struct.unpack_from("<H", rset, 36)[0], _exfat_name_hash("README.md"), "README.md NameHash")
                rvdl = struct.unpack_from("<Q", rset, 40)[0]
                rcl = struct.unpack_from("<I", rset, 52)[0]
                rdlen = struct.unpack_from("<Q", rset, 56)[0]
                eq(rvdl, rdlen, "README.md ValidDataLength == DataLength")
                check(0 < rdlen < 4096, f"README.md size {rdlen}")
                eq(rset[66:66 + 18].decode("utf-16le"), "README.md", "README.md name")
                eq(ldata[96:], b"\x00" * (cl_bytes - 96), "launcher/ zero tail")

                f.seek(heap_byte_off + (rcl - 2) * cl_bytes)
                rdata = f.read(cl_bytes)
                rtext = rdata[:rdlen].decode("utf-8")
                check("GIZLETDATA/shared/launcher/" in rtext, "README.md mentions shared/launcher")
                eq(rdata[rdlen:], b"\x00" * (cl_bytes - rdlen), "README.md cluster zero tail")
                extra_clusters = [lcl, rcl]
            else:
                eq(ddata, b"\x00" * cl_bytes, f"{dname}/ cluster is empty")
            found_dirs.append((dname, dcl))
            pos += 96
        eq([n for n, _ in found_dirs], list(expect_dirs), "root subdirectories")
        eq(root_data[pos:], b"\x00" * (len(root_data) - pos), "root dir zero tail")

        # Verify FAT entries and zero tail
        bm_cls = (bm_len + cl_bytes - 1) // cl_bytes
        up_cls = (up_len + cl_bytes - 1) // cl_bytes
        used_cls = bm_cls + up_cls + 1 + len(found_dirs) + len(extra_clusters)
        f.seek(part_off + fat_off * 512)
        fat_head = struct.unpack(f"<{used_cls + 4}I", f.read((used_cls + 4) * 4))
        eq(fat_head[0], 0xFFFFFFF8, "FAT[0]")
        eq(fat_head[1], 0xFFFFFFFF, "FAT[1]")
        for i in range(bm_cls):
            want = bm_cl + i + 1 if i + 1 < bm_cls else 0xFFFFFFFF
            eq(fat_head[bm_cl + i], want, f"FAT bitmap[{i}]")
        for i in range(up_cls):
            want = up_cl + i + 1 if i + 1 < up_cls else 0xFFFFFFFF
            eq(fat_head[up_cl + i], want, f"FAT upcase[{i}]")
        eq(fat_head[root_cl], 0xFFFFFFFF, "FAT root")
        for _, dcl in found_dirs:
            eq(fat_head[dcl], 0, "FAT NoFatChain dir entry zero")
        for ecl in extra_clusters:
            eq(fat_head[ecl], 0, "FAT NoFatChain launcher/readme entry zero")
        # Check last sector of FAT is zero
        f.seek(part_off + (fat_off + fat_len - 1) * 512)
        eq(f.read(512), b"\x00" * 512, "FAT tail zero")

        # Verify Allocation Bitmap bits
        f.seek(heap_byte_off)
        bm_data = f.read(bm_len)
        want_bm = bytearray(bm_len)
        for i in range(used_cls):
            want_bm[i // 8] |= 1 << (i % 8)
        eq(bm_data, bytes(want_bm), "allocation bitmap exact")

    if run_os_fsck:
        if sys.platform == "darwin" and os.path.exists("/sbin/fsck_exfat") and shutil.which("hdiutil"):
            out = run(["hdiutil", "attach", "-imagekey", "diskimage-class=CRawDiskImage",
                       "-nomount", disk]).stdout.decode()
            dev_root = out.splitlines()[0].split()[0]
            try:
                p = run(["/sbin/fsck_exfat", "-n", dev_root + "s4"], check_rc=False)
                if p.returncode != 0:
                    raise Failure(f"fsck_exfat failed ({p.returncode}):\n"
                                  f"{p.stdout.decode(errors='replace')}{p.stderr.decode(errors='replace')}")
            finally:
                run(["hdiutil", "detach", dev_root], check_rc=False)
        else:
            fsck_exfat = shutil.which("fsck.exfat") or (
                "/sbin/fsck.exfat" if os.path.exists("/sbin/fsck.exfat") else
                "/usr/sbin/fsck.exfat" if os.path.exists("/usr/sbin/fsck.exfat") else None)
            if fsck_exfat:
                p4_slice = path("p4-fsck.img")
                _extract_sparse_slice(disk, p4_slice, part_off, p4_sectors * 512)
                try:
                    p = run([fsck_exfat, "-n", p4_slice], check_rc=False)
                    if p.returncode != 0:
                        raise Failure(f"fsck.exfat failed ({p.returncode}):\n"
                                      f"{p.stdout.decode(errors='replace')}{p.stderr.decode(errors='replace')}")
                finally:
                    if os.path.exists(p4_slice):
                        os.remove(p4_slice)
    return serial


@test
def test_four_partition_card():
    """4-partition TF1 cards (p3 GIZLETVAR or GIZLETDATA, p4 0x07 exFAT):
    open/info/check/stage/files work normally and p4 is never modified."""
    import hashlib
    off = P3_START * 512
    for label in ("GIZLETVAR", "GIZLETDATA"):
        fs_img = path(f"fourpart-{label.lower()}-fs.img")
        mkfs(fs_img, 128 * MiB, label=label)
        p4_start = P3_START + (128 * MiB // 512)
        p4_sectors = 64 * MiB // 512
        disk_size = (p4_start + p4_sectors) * 512
        disk = path(f"fourpart-{label.lower()}-disk.img")
        make_disk(disk, fs_img, disk_size, p4=(0x07, p4_start, p4_sectors))
        # Write recognizable non-zero sentinel bytes across p4 and p1/p2.
        p4_sentinel = os.urandom(1 * MiB)
        with open(disk, "r+b") as f:
            f.seek(p4_start * 512)
            f.write(p4_sentinel)
            f.seek(disk_size - 4096)
            f.write(b"\x5A\xA5" * 2048)
            f.seek(0)
            mbr_before = f.read(512)
            f.seek(p4_start * 512)
            p4_before_sha = hashlib.sha256(f.read(p4_sectors * 512)).hexdigest()

        r = gc("open", dev=disk, offset=off)
        eq((r["state"], r["writable"], r["uuid"]), ("clean", True, UUID))
        eq(gc("check", dev=disk, offset=off), {"ok": True, "problems": []})
        info = gc("info", dev=disk, offset=off)
        eq(info["profiles"], [{"id": PROFILE, "name": "Xiao Ming"}])

        # Stage + put + get + rm in a serve session on the 4-partition card.
        d = fresh_dir(f"fourpart-{label.lower()}")
        pkg = package(d, "io.gizlet.demo-1.0.0-aarch64-unknown-linux-gnu-lite.gzl", 65536, 41)
        src_dir = os.path.join(d, "Saves")
        make_host_tree(d, {"Saves/s1.bin": b"save-data" * 500, "Saves/del.txt": b"gone"})
        s = Serve(disk, off)
        s.request("stage", plan=plan_for([pkg]), files=[pkg], dirs=[])
        s.request("put", src=src_dir, path=HOME)
        s.request("rm", path=HOME + "/Saves/del.txt")
        out = os.path.join(d, "out")
        s.request("get", path=HOME + "/Saves", dest=out)
        eq(os.listdir(out), ["s1.bin"])
        eq(s.request("close")[0]["check"], {"ok": True, "problems": []})
        eq(s.finish(), 0)
        fsck(disk, off)

        # Plain grow on an existing 4-partition card is a safe no-op.
        gr = gc("grow", dev=disk)
        eq((gr["grown"], gr["sectors"]), (False, 128 * MiB // 512))

        # Verify MBR and every byte of p4 are 100% preserved.
        with open(disk, "rb") as f:
            eq(f.read(512), mbr_before, f"{label}: MBR untouched")
            f.seek(p4_start * 512)
            eq(hashlib.sha256(f.read(p4_sectors * 512)).hexdigest(), p4_before_sha,
               f"{label}: p4 completely untouched")
        os.remove(disk)
        os.remove(fs_img)


@test
def test_invalid_mbr_p4_rejected():
    """Invalid, out-of-bounds, or overlapping MBR entry 4 is rejected by both
    open and grow without modifying a single byte."""
    fs_img = path("badp4-fs.img")
    mkfs(fs_img, 128 * MiB, label="GIZLETVAR")
    p3_sectors = 128 * MiB // 512
    p3_end = P3_START + p3_sectors
    disk_sectors = p3_end + (64 * MiB // 512)
    disk_size = disk_sectors * 512
    off = P3_START * 512
    disk = path("badp4-disk.img")

    def write_custom_mbr(p4_bytes):
        make_disk(disk, fs_img, disk_size)
        with open(disk, "r+b") as f:
            raw = bytearray(f.read(512))
            raw[494:510] = p4_bytes
            f.seek(0)
            f.write(raw)
        return sha256_file(disk)

    def entry(ptype, start, sectors):
        e = bytearray(16)
        e[4] = ptype
        struct.pack_into("<II", e, 8, start, sectors)
        return bytes(e)

    bad_cases = [
        ("overlap-p3-middle", entry(0x07, P3_START + 1000, 4096)),
        ("overlap-p3-edge", entry(0x07, p3_end - 1, 4096)),
        ("overlap-p1", entry(0x07, 40000, 4096)),
        ("before-p3-gap", entry(0x07, 2048, 4096)),
        ("past-disk-end", entry(0x07, p3_end, (64 * MiB // 512) + 1)),
        ("zero-sectors", entry(0x07, p3_end, 0)),
        ("zero-start", entry(0x07, 0, 4096)),
        ("type0-nonzero", entry(0x00, p3_end, 4096)),
    ]
    for name, e4 in bad_cases:
        before = write_custom_mbr(e4)
        gc("open", dev=disk, offset=off, ok="invalid")
        gc("grow", dev=disk, ok="invalid")
        gc("grow", {"target_bytes": 128 * MiB, "create_exfat_p4": True}, dev=disk, ok="invalid")
        eq(sha256_file(disk), before, f"{name} wrote nothing")

    # Non-0x07 p4 type (e.g. 0x05 extended, 0x83 Linux, 0xee GPT) is rejected by
    # open and by grow --create-exfat-p4.
    for ptype in (0x05, 0x83, 0xEE):
        before = write_custom_mbr(entry(ptype, p3_end, 4096))
        gc("open", dev=disk, offset=off, ok="invalid")
        gc("grow", {"target_bytes": 128 * MiB, "create_exfat_p4": True}, dev=disk, ok="invalid")
        eq(sha256_file(disk), before, f"type {ptype:#x} wrote nothing")

    os.remove(disk)
    os.remove(fs_img)


@test
def test_grow_capped_and_exfat_p4():
    """Capped p3 growth (--target-bytes / JSON) and exFAT p4 creation
    (--create-exfat-p4 / JSON) across all cluster-size tiers."""
    import hashlib
    off = P3_START * 512
    fs128 = path("cache-image128-var.img")
    if not os.path.exists(fs128):
        mkfs(fs128, 128 * MiB, label="GIZLETVAR")

    # 1. Capped p3 grow WITHOUT p4: CLI flag (after grow) + unaligned target aligns down to 1 MiB.
    disk = grow_disk("grow-cap.img", 4 * GiB, fs_source=fs128)
    r = gc("grow", dev=disk, extra=["--target-bytes", str(512 * MiB + 123456)])
    eq((r["grown"], r["sectors"]), (True, 512 * MiB // 512))
    check("p4_created" not in r, "no p4 fields when create_exfat_p4 not requested")
    with open(disk, "rb") as f:
        mbr_bytes = f.read(512)
    eq(mbr_bytes[494:510], b"\x00" * 16, "entry 4 stays zero")
    fsck(disk, off)
    nums = fs_numbers(disk, off)
    eq(nums["Block count"], r["blocks"])
    # Compare with resize2fs on the exact 512 MiB partition.
    ref = path("grow-cap-ref.img")
    with open(ref, "wb") as out:
        out.truncate(512 * MiB)
    with open(fs128, "rb") as s, open(ref, "r+b") as out:
        out.write(s.read())
    run([tool("resize2fs"), "-f", ref])
    fsck(ref)
    eq(fs_numbers(ref, 0), nums, "capped grow matches resize2fs")
    os.remove(ref)
    # Growing again with the same target does nothing.
    eq(gc("grow", {"target_bytes": 512 * MiB}, dev=disk)["grown"], False)
    # Now add p4 on top of the already-grown p3 (grown=False, p4_created=True).
    r2 = gc("grow", dev=disk, extra=["--target-bytes=536870912", "--create-exfat-p4"])
    eq((r2["grown"], r2["p4_created"], r2["sectors"]), (False, True, 512 * MiB // 512))
    eq(r2["p4_start"], P3_START + 512 * MiB // 512)
    eq(r2["p4_sectors"], (4 * GiB // 512) - r2["p4_start"])
    verify_exfat_p4(disk, r2["p4_start"], r2["p4_sectors"])
    os.remove(disk)

    # 2. Capped p3 grow WITH --create-exfat-p4 across all 3 cluster-size tiers
    #    (4 KiB < 256 MiB, 32 KiB < 32 GiB, 128 KiB >= 32 GiB), with reused-card garbage.
    tiers = [
        ("p4-4k.img", 1 * GiB, 512 * MiB, "cli-after"),
        ("p4-32k.img", 4 * GiB, 1536 * MiB, "json"),
        ("p4-128k.img", 40 * GiB, 4096 * MiB, "cli-before"),
    ]
    serials = []
    notes = []
    for name, disk_sz, target_p3, style in tiers:
        disk = grow_disk(name, disk_sz, fs_source=fs128)
        expect_p4_start = P3_START + target_p3 // 512
        expect_p4_sectors = (disk_sz // 512) // 2048 * 2048 - expect_p4_start
        # Dirty the future p4 boot/FAT/heap regions to prove reused SD cards are scrubbed.
        with open(disk, "r+b") as f:
            f.seek(expect_p4_start * 512)
            f.write(b"\xA5" * (8 * MiB))
        if style == "cli-after":
            p = run([BIN, "--device", disk, "grow", "--target-bytes", str(target_p3),
                     "--create-exfat-p4"])
            r = json.loads(p.stdout.decode())["result"]
        elif style == "cli-before":
            r = gc("grow", dev=disk, extra=["--target-bytes", str(target_p3), "--create-exfat-p4"])
        else:
            r = gc("grow", {"target_bytes": target_p3, "create_exfat_p4": True}, dev=disk)
        eq((r["grown"], r["sectors"], r["p4_created"]), (True, target_p3 // 512, True), name)
        eq((r["p4_start"], r["p4_sectors"]), (expect_p4_start, expect_p4_sectors), name)
        fsck(disk, off)
        eq(fs_numbers(disk, off)["Block count"], r["blocks"], f"{name} block count")
        serial = verify_exfat_p4(disk, r["p4_start"], r["p4_sectors"])
        serials.append(serial)

        # Idempotent 2nd call leaves p3 and p4 untouched.
        with open(disk, "rb") as f:
            f.seek(r["p4_start"] * 512)
            p4_head_before = f.read(64 * 1024)
        r_again = gc("grow", {"target_bytes": target_p3, "create_exfat_p4": True}, dev=disk)
        eq((r_again["grown"], r_again["p4_created"], r_again["p4_start"], r_again["p4_sectors"]),
           (False, False, expect_p4_start, expect_p4_sectors), f"{name} idempotent")
        with open(disk, "rb") as f:
            f.seek(r["p4_start"] * 512)
            eq(f.read(64 * 1024), p4_head_before, f"{name} idempotent p4 preserved")

        # Open and write to p3 on the newly created 4-partition card; p4 stays intact.
        src = path("p4-put.txt")
        with open(src, "w") as f:
            f.write(f"on {name}")
        gc("put", {"src": src, "path": HOME}, dev=disk, offset=off)
        fsck(disk, off)
        with open(disk, "rb") as f:
            f.seek(r["p4_start"] * 512)
            eq(f.read(64 * 1024), p4_head_before, f"{name} p4 untouched by p3 write")
        notes.append(f"{disk_sz // GiB}GiB(p3={target_p3 // MiB}M,p4={expect_p4_sectors // 2048}M)")
        os.remove(disk)

    eq(len(set(serials)), len(serials), f"unique exFAT volume serials: {serials}")

    # 3. Validation errors & edge cases write nothing.
    disk = grow_disk("grow-err.img", 600 * MiB, fs_source=fs128)
    before = sha256_file(disk)
    # create_exfat_p4 without target_bytes
    gc("grow", {"create_exfat_p4": True}, dev=disk, ok="invalid")
    gc("grow", dev=disk, extra=["--create-exfat-p4"], ok="invalid")
    # target_bytes < 1 MiB (e.g. MiB/bytes confusion) or bad types / unknown keys / duplicates
    gc("grow", {"target_bytes": 2048}, dev=disk, ok="invalid")
    gc("grow", {"target_bytes": -1}, dev=disk, ok="invalid")
    gc("grow", {"target_bytes": 1.5}, dev=disk, ok="invalid")
    gc("grow", {"target_bytes": "2048"}, dev=disk, ok="invalid")
    gc("grow", {"create_exfat_p4": "yes", "target_bytes": 256 * MiB}, dev=disk, ok="invalid")
    gc("grow", {"unknown_key": 1}, dev=disk, ok="invalid")
    gc("grow", {"target_bytes": 256 * MiB}, dev=disk, extra=["--target-bytes", str(256 * MiB)],
       ok="invalid")
    gc("grow", {"target_bytes": 256 * MiB, "create_exfat_p4": True}, dev=disk,
       extra=["--create-exfat-p4"], ok="invalid")
    # Not enough room for p4 (600 MiB disk - 336 MiB - 256 MiB = 8 MiB < 16 MiB minimum)
    e = gc("grow", {"target_bytes": 256 * MiB, "create_exfat_p4": True}, dev=disk, ok="no_space")
    eq(e["needed"], 16 * MiB)
    eq(e["free"], 8 * MiB)
    # CLI usage errors (exit code 2): grow flags on non-grow command, non-positive target
    for bad_args in (["--device", disk, "--target-bytes", str(256 * MiB), "open"],
                     ["--device", disk, "--create-exfat-p4", "info"],
                     ["--device", disk, "grow", "--target-bytes", "0"],
                     ["--device", disk, "grow", "--target-bytes"]):
        p = run([BIN] + bad_args, check_rc=False)
        eq(p.returncode, 2, f"usage error for {bad_args}")
    eq(sha256_file(disk), before, "all rejected grow calls wrote nothing")

    # 4. Read-back verify failure inside p4 fails BEFORE publishing MBR entry 4.
    disk_v = grow_disk("grow-p4-verify.img", 1 * GiB, fs_source=fs128)
    p4_off = (P3_START + 256 * MiB // 512) * 512
    env = dict(os.environ, GIZLET_CARD_TEST_DROP_WRITES_FROM=str(p4_off))
    e = gc("grow", {"target_bytes": 256 * MiB, "create_exfat_p4": True},
           dev=disk_v, ok="verify", env=env)
    eq(e["offset"], p4_off, f"p4 verify offset: {e}")
    with open(disk_v, "rb") as f:
        eq(f.read(512)[494:510], b"\x00" * 16, "MBR entry 4 not written after p4 verify failure")
    os.remove(disk_v)
    os.remove(disk)
    return "; ".join(notes)


@test
def test_grow_verify_failure():
    if not IMAGE:
        cached = path("cache-image128.img")
        if not os.path.exists(cached):
            mkfs(cached, 128 * MiB)
    # Fake-capacity card: writes past 16 GiB silently vanish. Group 125's backup
    # superblock sits at ~15.95 GiB (kept); group 127's backup descriptor block
    # sits at ~16.20 GiB (dropped, first failing block in ascending order).
    disk = grow_disk("grow-fake16g.img", 20 * GiB)
    g127 = P3_START * 512 + 127 * 32768 * 4096
    with open(disk, "r+b") as f:
        f.seek(g127)
        f.write(b"\x5a" * 4096)
    env = dict(os.environ, GIZLET_CARD_TEST_DROP_WRITES_FROM=str(16 * GiB))
    e = gc("grow", dev=disk, ok="verify", env=env)
    eq(e["offset"], g127, f"verify offset: {e}")
    os.remove(disk)
    # Dropping the MBR write itself reports offset 0.
    disk = grow_disk("grow-badmbr.img", 2 * GiB)
    env = dict(os.environ, GIZLET_CARD_TEST_DROP_WRITES_FROM="0")
    e = gc("grow", dev=disk, ok="verify", env=env)
    eq(e["offset"], 0, f"mbr verify offset: {e}")
    os.remove(disk)
    return "16 GiB cutoff + MBR"


@test
def test_ext2_error_messages():
    img = base_fs("bad-gdesc.img")
    # Corrupt group 0's block bitmap block number in the group descriptor block
    # (block 1 = offset 4096) so ext2fs_check_desc returns EXT2_ET_GDESC_BAD_BLOCK_MAP.
    with open(img, "r+b") as f:
        f.seek(4096)
        f.write(struct.pack("<I", 0x1FFFFFFF))
    r = gc("check", dev=img)
    eq(r["ok"], False)
    joined = "; ".join(r["problems"])
    check("Unknown code ext2" not in joined, f"uninitialized com_err table: {joined}")
    check("Corrupt group descriptor: bad block for block bitmap" in joined,
          f"expected human-readable ext2 error: {joined}")
    return r["problems"][0]


@test
def test_uninit_inode_table_dirty():
    """Growing a card leaves new groups without EXT2_BG_INODE_ZEROED, so a
    reused card's inode table holds stale non-zero bytes. Allocating files and
    directories across group 0 -> group 1 must zero unused inode-table tails,
    succeed, stay clean under e2fsck -fn, and survive a crash at any write."""
    cached = path("cache-image128.img")
    if not os.path.exists(cached):
        mkfs(cached, 128 * MiB)
    off = P3_START * 512
    disk = grow_disk("dirty-grow.img", off + 3 * 128 * MiB, fs_source=cached)
    # Fill the metadata and leading data area of groups 1 and 2 with 0xAA.
    with open(disk, "r+b") as f:
        for g in (1, 2):
            f.seek(off + g * 32768 * 4096)
            f.write(b"\xAA" * (256 * 4096))
    eq(gc("grow", dev=disk)["grown"], True)
    fsck(disk, off)

    # Read group 0 free inode count and fill it up with 0-byte files via put.
    sb = read_sb(disk, off)
    ipg = struct.unpack_from("<I", sb, 0x28)[0]
    isz = struct.unpack_from("<H", sb, 0x58)[0]
    ipb = 4096 // isz
    with open(disk, "rb") as f:
        f.seek(off + 4096)
        g0_fi = struct.unpack_from("<H", f.read(64), 14)[0]
        f.seek(off + 4096 + 64)
        g1_itable = struct.unpack_from("<I", f.read(64), 8)[0]
    fill = fresh_dir("dirty-fill")
    for i in range(g0_fi):
        with open(os.path.join(fill, f"f{i:04d}"), "wb"):
            pass
    # Put all files individually (one directory `fill` + g0_fi - 1 files = g0_fi inodes).
    os.remove(os.path.join(fill, f"f{g0_fi - 1:04d}"))
    gc("put", {"src": fill, "path": HOME}, dev=disk, offset=off)
    with open(disk, "rb") as f:
        f.seek(off + 4096)
        eq(struct.unpack_from("<H", f.read(64), 14)[0], 0, "group 0 inodes full")

    # 0. Crash before every write on the very first crossing into group 1
    #    (while group 1 still has INODE_UNINIT | BLOCK_UNINIT and 0xAA on disk).
    tree = fresh_dir("dirty-tree")
    make_host_tree(tree, {
        "a.txt": b"hello",
        "sub/b.txt": b"",
        "sub/deep/c.bin": os.urandom(9000),
    })
    crash_img = path("dirty-crash.img")
    n0 = 0
    while True:
        shutil.copyfile(disk, crash_img)
        env = dict(os.environ, GIZLET_CARD_TEST_CRASH_AFTER=str(n0))
        p = subprocess.run([BIN, "--device", crash_img, "--offset", str(off),
                            "put", json.dumps({"src": tree, "path": HOME})],
                           capture_output=True, env=env)
        if p.returncode == 0:
            break
        eq(p.returncode, 99, f"dirty fresh crash exit at write {n0}: {p.stdout} {p.stderr}")
        if sb_state(crash_img, off) & VALID_FS == 0:
            prc, out = fsck_preen(crash_img, off)
            check(prc in (0, 1), f"dirty fresh e2fsck -p after write {n0} returned {prc}:\n{out}")
        fsck(crash_img, off)
        n0 += 1
    fsck(crash_img, off)

    # 1. Cross into group 1 with a single 0-byte file (no block allocation).
    one = path("dirty-one.txt")
    with open(one, "wb"):
        pass
    gc("put", {"src": one, "path": HOME}, dev=disk, offset=off)
    fsck(disk, off)
    with open(disk, "rb") as f:
        f.seek(off + 4096 + 64)
        gd1 = f.read(64)
        g1_flags = struct.unpack_from("<H", gd1, 18)[0]
        g1_unused = struct.unpack_from("<H", gd1, 28)[0]
        f.seek(off + g1_itable * 4096 + isz)
        rest = f.read(ipg * isz - isz)
    eq(g1_unused, ipg - 1, "one inode allocated in group 1")
    check(g1_flags & 0x0004, f"EXT2_BG_INODE_ZEROED set on group 1: 0x{g1_flags:x}")
    eq(rest, b"\x00" * len(rest), "entire remaining group 1 inode table zeroed")

    # 2. Simulate reopening a card left by an older writer (without
    #    EXT2_BG_INODE_ZEROED) whose unused tail in group 1's inode table still
    #    contains 0xAA, then create a nested directory tree and crash-test it.
    debugfs(disk, [f"set_bg 1 flags {g1_flags & ~0x0004}", "set_bg 1 checksum calc"], off, write=True)
    with open(disk, "r+b") as f:
        f.seek(off + g1_itable * 4096 + isz)
        f.write(b"\xAA" * (ipg * isz - isz))
    snap = path("dirty-snap.img")
    shutil.copyfile(disk, snap)
    gc("put", {"src": tree, "path": HOME}, dev=disk, offset=off)
    fsck(disk, off)
    with open(disk, "rb") as f:
        f.seek(off + 4096 + 64)
        gd1 = f.read(64)
        g1_flags2 = struct.unpack_from("<H", gd1, 18)[0]
        g1_used = ipg - struct.unpack_from("<H", gd1, 28)[0]
        check(1 < g1_used < ipb, f"unexpected g1_used={g1_used}")
        f.seek(off + g1_itable * 4096 + g1_used * isz)
        tail = f.read(ipg * isz - g1_used * isz)
    check(g1_flags2 & 0x0004, f"EXT2_BG_INODE_ZEROED restored on group 1: 0x{g1_flags2:x}")
    eq(tail, b"\x00" * len(tail), "unused group 1 inode-table tail zeroed")

    # 3. Crash before every write while crossing into the dirty partial block.
    step = int(os.environ.get("GC_TEST_CRASH_STEP", "1"))
    n = 0
    while True:
        shutil.copyfile(snap, crash_img)
        env = dict(os.environ, GIZLET_CARD_TEST_CRASH_AFTER=str(n))
        p = subprocess.run([BIN, "--device", crash_img, "--offset", str(off),
                            "put", json.dumps({"src": tree, "path": HOME})],
                           capture_output=True, env=env)
        if p.returncode == 0:
            break
        eq(p.returncode, 99, f"dirty crash exit at write {n}: {p.stdout} {p.stderr}")
        if sb_state(crash_img, off) & VALID_FS == 0:
            prc, out = fsck_preen(crash_img, off)
            check(prc in (0, 1), f"dirty e2fsck -p after write {n} returned {prc}:\n{out}")
        fsck(crash_img, off)
        n += step
    fsck(crash_img, off)
    os.remove(crash_img)
    os.remove(snap)

    # 4. Reusing a deleted inode that had a non-zero i_generation for a new dir.
    small = base_fs("reuse-gen.img")
    old_file = path("old-gen.txt")
    with open(old_file, "w") as f:
        f.write("x")
    gc("put", {"src": old_file, "path": HOME}, dev=small)
    debugfs(small, [f"set_inode_field /{HOME}/old-gen.txt generation 0x12345678"], write=True)
    fsck(small)
    gc("rm", {"path": f"{HOME}/old-gen.txt"}, dev=small)
    new_dir = fresh_dir("new-gen")
    make_host_tree(new_dir, {"x": b"ok"})
    gc("put", {"src": new_dir, "path": HOME}, dev=small)
    fsck(small)
    os.remove(small)
    # 5. Also verify crossing a block boundary (ipb inodes) inside group 1.
    many = fresh_dir("dirty-many")
    for i in range(ipb + 2):
        with open(os.path.join(many, f"m{i:02d}"), "wb") as f:
            f.write(b"z")
    gc("put", {"src": many, "path": HOME}, dev=disk, offset=off)
    fsck(disk, off)
    os.remove(disk)
    return f"g1_used={g1_used}, {n0}+{n} crash points"


@test
def test_write_failure_keeps_valid_clear():
    """If a write fails with fs_errors after EXT2_VALID_FS was cleared, further
    writes in the session are refused and close leaves EXT2_VALID_FS cleared so
    the handheld runs e2fsck -p."""
    img = base_fs("write-fail.img")
    # Put a directory and find its block, then corrupt it on disk after opening.
    sub = fresh_dir("wf-sub")
    gc("put", {"src": sub, "path": HOME}, dev=img)
    out = run([tool("debugfs"), "-R", f"blocks /{HOME}/wf-sub", img]).stdout.decode().strip()
    dir_blk = int(out.split()[0])
    a = path("wf-a.txt")
    b = path("wf-b.txt")
    with open(a, "w") as f:
        f.write("a")
    with open(b, "w") as f:
        f.write("b")
    # Clear EXT2_VALID_FS via stage (which does not walk HOME or populate
    # card.fs's block cache with wf-sub), then corrupt wf-sub on disk.
    s = Serve(img)
    s.request("open")
    s.request("stage", plan=None, files=[], dirs=[])
    # Corrupt wf-sub's directory block on disk after card.check already ran,
    # then restore it before close so card_check passes and card.write_failed is
    # what keeps EXT2_VALID_FS cleared.
    with open(img, "r+b") as f:
        f.seek(dir_blk * 4096)
        saved_blk = f.read(4096)
        f.seek(dir_blk * 4096)
        f.write(b"\xFF" * 4096)
    s.request("put", ok="fs_errors", src=b, path=f"{HOME}/wf-sub")
    st, _ = s.request("open")
    eq((st["state"], st["writable"]), ("errors", False))
    s.request("put", ok="fs_errors", src=b, path=HOME)
    with open(img, "r+b") as f:
        f.seek(dir_blk * 4096)
        f.write(saved_blk)
    cr, _ = s.request("close")
    eq(cr["check"]["ok"], True, "card_check passes after restoring block")
    eq(s.finish(), 0)
    eq(sb_state(img) & VALID_FS, 0, "EXT2_VALID_FS stays cleared after fs_errors")
    os.remove(img)


@test
def test_real_image():
    if not IMAGE:
        return "skipped (no GC_IMAGE)"
    disk = path("real.img")
    shutil.copyfile(IMAGE, disk)
    off = struct.unpack_from("<I", open(disk, "rb").read(512), 446 + 32 + 8)[0] * 512
    runtime = tree_snapshot(disk, "device", off)
    r = gc("open", dev=disk, offset=off)
    eq((r["state"], r["writable"], r["uuid"]), ("clean", True, UUID))
    eq(gc("check", dev=disk, offset=off), {"ok": True, "problems": []})
    info = gc("info", dev=disk, offset=off)
    eq(info["packages"], [])
    # The released data partition (128 MiB in v0.6.4) is nearly all
    # runtime: grown to the card first, as after writing the image.
    with open(disk, "r+b") as f:
        f.truncate(os.path.getsize(IMAGE) + 256 * MiB)
    eq(gc("grow", dev=disk)["grown"], True)
    check(gc("info", dev=disk, offset=off)["free_bytes"] > 128 * MiB, "room after grow")
    ini = path("profile.ini")
    with open(ini, "w") as f:
        f.write("name = Xiao Ming\ncreated = 1700000000\n")
    debugfs(disk, [f"mkdir /profiles/{PROFILE}", f"mkdir /profiles/{PROFILE}/home",
                   f"write {ini} /profiles/{PROFILE}/profile.ini"], off, write=True)
    d = fresh_dir("real")
    files = [package(d, "io.gizlet.hello-0.1.0-aarch64-unknown-linux-gnu-lite.gzl", 1 * MiB, 11)]
    sysdir = system_dir(d)
    dirs = [{"name": "system-v0.5.1", "src": sysdir}]
    s = Serve(disk, off)
    s.request("stage", plan=plan_for(files, dirs), files=files, dirs=dirs)
    src = fresh_dir("real-put")
    make_host_tree(src, {"Saves/slot1.sav": os.urandom(70000), "Saves/notes.txt": b"n"})
    s.request("put", src=os.path.join(src, "Saves"), path=HOME)
    s.request("rm", path=HOME + "/Saves/notes.txt")
    out = path("real-out")
    shutil.rmtree(out, ignore_errors=True)
    s.request("get", path=HOME + "/Saves", dest=out)
    eq(os.listdir(out), ["slot1.sav"])
    r, _ = s.request("close")
    eq(r["check"]["ok"], True)
    eq(s.finish(), 0)
    fsck(disk, off)
    after = tree_snapshot(disk, "device", off)
    eq({k: v for k, v in after.items() if not k.startswith("inbox")}, runtime,
       "only device/inbox changed")
    eq(gc("info", dev=disk, offset=off)["plan"], plan_for(files, dirs))
    # The boot and system partitions are untouched; of the MBR, only
    # partition 3's entry changed (grow).
    with open(IMAGE, "rb") as a, open(disk, "rb") as b:
        x, y = a.read(off), b.read(off)
    eq(x[:446 + 32] == y[:446 + 32] and x[446 + 48:] == y[446 + 48:], True,
       "partitions 1 and 2 unchanged")
    os.remove(disk)


if __name__ == "__main__":
    sys.exit(main())
