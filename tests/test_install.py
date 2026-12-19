"""install and uninstall, against the handheld's own installer.

    GIZLET_REF=.../gizlet-cli GC_BIN=... E2FS_SBIN=... GC_WORK=... \\
        python3 tests/test_install.py [TEST-NAME-FILTER...]

The reference is the CLI of the gizlet/os v0.7.2 launcher (`cargo build
--bin gizlet-cli` in launcher/). Each case starts from one card image: the
image gets the changes from gizlet-card, and a copy of its files (debugfs
rdump) gets the same changes from `gizlet inbox apply`, run under umask 077
as on the handheld; then the two trees must be the same (paths, contents,
modes, owners), lock files, cut-short *.tmp files, device/info.json and
the inbox's own files aside. Run as root (as CI does) the owners are
compared too. v0.5.1 still makes every folder 0700; the installer of a
Gizlet OS where apps do not run as root makes package folders 0755 and
device/packages/ and its apps/ 0711, as gizlet-card does, so the
reference's folders are compared with those modes (no_root_modes). Without
GIZLET_REF only the cases that need no reference run.
GC_STORE=1 also installs two packages downloaded from the Store.
"""

import hashlib
import json
import os
import re
import shutil
import stat
import struct
import subprocess
import sys
import urllib.request
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import lib  # noqa: E402
from lib import MiB, Failure, check, eq, test  # noqa: E402

REF = os.environ.get("GIZLET_REF", "")
STORE = os.environ.get("GC_STORE") == "1"
TARGET = "aarch64-unknown-linux-gnu"
PROFILE = lib.PROFILE
APPS = "device/packages/apps"
RUNTIMES = "device/packages/runtimes"


def sha(b):
    return hashlib.sha256(b).hexdigest()


def need_ref():
    if not REF:
        raise Skip("no GIZLET_REF")


class Skip(Exception):
    pass


def skippable(fn):
    def wrapped():
        try:
            return fn()
        except Skip as e:
            return f"skipped ({e})"
    wrapped.__name__ = fn.__name__
    return test(wrapped)


# ---- packages ----

def deflate(data, finish=True):
    c = zlib.compressobj(9, zlib.DEFLATED, -15)
    return c.compress(data) + (c.flush() if finish else c.flush(zlib.Z_SYNC_FLUSH))


def zip_bytes(entries, eocd=None):
    """A zip with full control of each entry: name (str or bytes), data,
    mode (Unix st_mode, or None), method, made_by, flags, extra, comment,
    local_name, local_sig, size, compressed."""
    out, cd = bytearray(), bytearray()
    for e in entries:
        name = e["name"].encode() if isinstance(e["name"], str) else e["name"]
        data = e.get("data", b"")
        method = e.get("method", 8)
        if "compressed" in e:
            comp = e["compressed"]
        elif method == 8:
            comp = deflate(data)
        else:
            comp = data
        mode = e.get("mode", 0o100644)
        made_by = e.get("made_by", 0x031e if mode is not None else 0x0014)
        external = (mode << 16) if mode is not None else 0
        if name.endswith(b"/"):
            external |= 0x10
        flags = e.get("flags", 0x800)
        size = e.get("size", len(data))
        local_name = e.get("local_name", name)
        extra, comment = e.get("extra", b""), e.get("comment", b"")
        offset = len(out)
        out += struct.pack("<IHHHHHIIIHH", e.get("local_sig", 0x04034b50), 20, flags, method,
                           0, 0, zlib.crc32(data), len(comp), size, len(local_name), 0)
        out += local_name + comp
        cd += struct.pack("<IHHHHHHIIIHHHHHII", 0x02014b50, made_by, 20, flags, method, 0, 0,
                          zlib.crc32(data), len(comp), size, len(name), len(extra),
                          len(comment), 0, 0, external, offset)
        cd += name + extra + comment
    n = len(entries)
    eo = dict(disk=0, cd_disk=0, here=n, total=n, cd_size=len(cd), cd_off=len(out))
    eo.update(eocd or {})
    out += cd
    out += struct.pack("<IHHHHIIH", 0x06054b50, eo["disk"], eo["cd_disk"], eo["here"],
                       eo["total"], eo["cd_size"], eo["cd_off"], 0)
    return bytes(out)


def manifest(app, version="1.0.0", target=TARGET, tier="lite", entry="bin/run", **more):
    m = {"id": app, "name": f"Test {app}", "version": version, "tier": tier, "target": target}
    if entry is not None:
        m["entry"] = entry
    m.update(more)
    return json.dumps(m).encode()


def elf(interp):
    """A 64-bit little-endian ELF header with two program headers, one of
    them PT_INTERP (3) when interp."""
    h = bytearray(64)
    h[:6] = b"\x7fELF\x02\x01"
    struct.pack_into("<QHH", h, 32, 64, 0, 0)
    struct.pack_into("<HHH", h, 54, 56, 2, 0)
    ph = struct.pack("<II", 1, 5) + bytes(48) + struct.pack("<II", 3 if interp else 4, 4) + bytes(48)
    return bytes(h) + ph + b"\x00" * 100


def app_files(version="1.0.0", seed=1):
    import random
    r = random.Random(seed)
    big = bytes(r.getrandbits(8) for _ in range(150000))
    return [
        dict(name="bin/", mode=0o040755),
        dict(name="bin/run", data=b"#!/bin/sh\necho " + version.encode() + b"\n", mode=0o100644),
        dict(name="assets/deep/a/b/c.txt", data=b"deep " * 300),
        dict(name="assets/big.bin", data=big, mode=0o100600),
        dict(name="tool", data=b"tool " + version.encode(), mode=0o100700),
        dict(name="stored.txt", data=b"stored, not deflated\n" * 50, method=0),
        dict(name="empty", data=b""),
        dict(name="dos.bin", data=b"made on DOS", mode=0o100755, made_by=0x0014),
        dict(name="no-mode.txt", data=b"no mode", mode=None),
        dict(name="Mixed Case/ünïcode ✓.txt", data="你好".encode()),
        dict(name="dirmode", mode=0o040750),
        dict(name="share/locale/zh/x.mo", data=version.encode() * 1000, mode=0o100664),
    ]


def is_file(f):
    name = f["name"] if isinstance(f["name"], str) else f["name"].decode(errors="replace")
    return not name.endswith("/") and not (f.get("mode") or 0) & 0o040000


def package(app, version="1.0.0", files=None, mf=None, sums=None, extra_entries=(),
            eocd=None, **mfargs):
    """A .gzl: files, manifest.json and CHECKSUMS listing every file."""
    files = list(app_files(version) if files is None else files)
    files.append(dict(name="manifest.json", data=mf if mf is not None else manifest(app, version, **mfargs)))
    if sums is None:
        sums = "".join(f"{sha(f.get('data', b''))}  "
                       f"{f['name'] if isinstance(f['name'], str) else f['name'].decode(errors='replace')}\n"
                       for f in files if is_file(f))
    files.append(dict(name="CHECKSUMS", data=sums if isinstance(sums, bytes) else sums.encode()))
    return zip_bytes(files + list(extra_entries), eocd)


def write_pkg(name, data):
    p = lib.path("pkgs", name)
    os.makedirs(os.path.dirname(p), exist_ok=True)
    with open(p, "wb") as f:
        f.write(data)
    return p


# ---- images and trees ----

def base_image(name, size=96 * MiB, boot_profile=True, dirs=True, cmds=()):
    img = lib.path(name)
    lib.mkfs(img, size)
    with open(lib.path("boot-profile"), "w") as f:
        f.write(PROFILE + "\n")
    c = []
    if dirs:
        c += ["mkdir /device/packages", f"mkdir /{APPS}", "mkdir /device/store"]
    if boot_profile:
        c += [f"write {lib.path('boot-profile')} /device/boot-profile"]
    lib.debugfs(img, c + list(cmds), write=True)
    return img


def put_file(img, path, data, mode=None):
    src = lib.path("put.tmp")
    with open(src, "wb") as f:
        f.write(data)
    cmds = [f'write {src} "{path}"']
    if mode is not None:
        cmds.append(f'sif "{path}" mode 0{0o100000 | mode:o}')
    lib.debugfs(img, cmds, write=True)


def rdump(img, dest):
    shutil.rmtree(dest, ignore_errors=True)
    os.makedirs(dest)
    lib.debugfs(img, [f'rdump /device /profiles "{dest}"'])
    restore_mtimes(img, dest)
    return dest


def restore_mtimes(img, dest):
    """rdump sets whole seconds; the install stamp is the manifest's mtime
    to the nanosecond, as the handheld's stat(2) reads it."""
    for folder in (APPS, RUNTIMES):
        root = os.path.join(dest, folder)
        names = sorted(n for n in os.listdir(root)
                       if os.path.isfile(os.path.join(root, n, "manifest.json"))
                       and not os.path.islink(os.path.join(root, n, "manifest.json"))) \
            if os.path.isdir(root) else []
        if not names:
            continue
        out = lib.debugfs(img, [f'stat "/{folder}/{n}/manifest.json"' for n in names])
        times = re.findall(r"^\s*mtime: 0x([0-9a-f]+)(?::([0-9a-f]+))? --", out, re.M)
        eq(len(times), len(names), f"{folder} mtimes")
        for n, (lo, extra) in zip(names, times):
            sec = struct.unpack("<i", struct.pack("<I", int(lo, 16)))[0]
            ns = 0
            if extra:
                sec += (int(extra, 16) & 3) << 32
                ns = int(extra, 16) >> 2
            p = os.path.join(root, n, "manifest.json")
            os.utime(p, ns=(os.stat(p).st_atime_ns, sec * 10**9 + ns), follow_symlinks=False)


def ignored(rel):
    base = rel.rsplit("/", 1)[-1]
    return (rel in ("device/info.json", "device/store/inbox-names.json", f"{APPS}/.lock",
                    f"{RUNTIMES}/.lock", "device/store/.lock", "device/packages/services/.lock",
                    "profiles/.lock")
            or rel == "device/inbox" or rel.startswith("device/inbox/")
            or rel == "device/cache" or rel.startswith("device/cache/")
            or rel.startswith("device/store/inbox-run")
            or rel.startswith(f"{APPS}/.running-") or rel.startswith(f"{RUNTIMES}/.running-")
            or base.endswith(".tmp"))


def host_tree(root, skip=()):
    out = {}
    for dirpath, dirnames, filenames in os.walk(root):
        for n in sorted(dirnames + filenames):
            p = os.path.join(dirpath, n)
            rel = os.path.relpath(p, root).replace(os.sep, "/")
            if ignored(rel) or rel in skip:
                continue
            st = os.lstat(p)
            if stat.S_ISDIR(st.st_mode):
                kind = ("dir",)
            elif stat.S_ISLNK(st.st_mode):
                kind = ("link", os.readlink(p))
            else:
                with open(p, "rb") as f:
                    kind = ("file", sha(f.read()))
            out[rel] = kind + (oct(stat.S_IMODE(st.st_mode)), st.st_uid, st.st_gid)
    return out


# Folder modes of a Gizlet OS where apps do not run as root (src/gc.h).
PACKAGES_MODE = 0o711
PACKAGE_DIR_MODE = 0o755


def no_root_modes(tree):
    """The reference's tree with the folders it made under umask 077 given
    the modes the no-root installer gives them: device/packages/, apps/ and
    runtimes/ 0711, package folders and theirs 0755."""
    out = {}
    for rel, v in tree.items():
        if v[0] == "dir" and v[1] == oct(0o700):
            if rel in ("device/packages", APPS, RUNTIMES):
                v = (v[0], oct(PACKAGES_MODE)) + v[2:]
            elif rel.startswith(APPS + "/") or rel.startswith(RUNTIMES + "/"):
                v = (v[0], oct(PACKAGE_DIR_MODE)) + v[2:]
        out[rel] = v
    return out


def tree_diff(a, b):
    lines = []
    for k in sorted(set(a) | set(b)):
        if a.get(k) != b.get(k):
            lines.append(f"  {k}: card {a.get(k)} / reference {b.get(k)}")
    return "\n".join(lines[:40]) + (f"\n  ... {len(lines)} differences" if len(lines) > 40 else "")


def run_ref(prefix, args, check_rc=True):
    env = dict(os.environ, GIZLET_PREFIX=prefix, GIZLET_TARGET=TARGET,
               GIZLET_MIRROR="http://127.0.0.1:9", HOME=lib.path("ref-home"))
    env.pop("GIZLET_TIER", None)
    os.makedirs(env["HOME"], exist_ok=True)
    p = subprocess.run([REF] + args, env=env, capture_output=True,
                       preexec_fn=lambda: os.umask(0o077))
    if check_rc and p.returncode:
        raise Failure(f"gizlet {' '.join(args)} failed ({p.returncode}): "
                      f"{p.stdout.decode(errors='replace')}{p.stderr.decode(errors='replace')}")
    return p


class Pair:
    """A card image, changed by gizlet-card, and a copy of its files,
    changed by the reference."""
    plans = 0

    def __init__(self, name, img):
        need_ref()
        self.name, self.img = name, img
        self.ref = rdump(img, lib.path(name + "-ref"))

    def install(self, pkg_path, app, version="1.0.0", origin=None, favorite=False,
                expect=True, inbox=None, kind="app"):
        """expect: True, or the error code gizlet-card must give (the
        reference must reject the change too)."""
        data = open(pkg_path, "rb").read()
        args = {"app": app, "size": len(data), "sha256": sha(data), "origin": origin,
                "favorite": favorite}
        if inbox:
            args["inbox"] = inbox
        else:
            args["src"] = pkg_path
        ours = lib.gc("install", args, dev=self.img, ok=expect)
        change = {"op": "install", "id": app, "kind": kind, "file": inbox or "p.gzl",
                  "version": version, "size": len(data), "sha256": sha(data),
                  "favorite": favorite}
        if origin:
            change.update(origin)
        theirs = self.apply([change], {change["file"]: data})
        want = "done" if expect is True else "rejected"
        eq(theirs[0]["status"], want, f"reference outcome for {app} ({theirs[0]})")
        return ours, theirs[0]

    def uninstall(self, app, removed=True, kind="app", expect=True):
        ours = lib.gc("uninstall", {"app": app, "kind": kind} if kind != "app" else {"app": app},
                      dev=self.img, ok=expect)
        if expect is True:
            eq(ours, {"removed": removed}, "uninstall result")
        theirs = self.apply([{"op": "uninstall", "id": app, "kind": kind}], {})
        want = "done" if expect is True else "rejected"
        eq(theirs[0]["status"], want, f"reference uninstall ({theirs[0]})")
        return ours

    def apply(self, changes, files):
        Pair.plans += 1
        inbox = os.path.join(self.ref, "device", "inbox")
        os.makedirs(inbox, mode=0o700, exist_ok=True)
        for n, b in files.items():
            with open(os.path.join(inbox, n), "wb") as f:
                f.write(b)
        plan = {"schema": 1, "id": f"test-{Pair.plans}", "from": "test", "changes": changes}
        with open(os.path.join(inbox, "plan.json"), "w") as f:
            json.dump(plan, f)
        run_ref(self.ref, ["inbox", "apply"])
        with open(os.path.join(inbox, "results.json")) as f:
            return json.load(f)["results"]

    def compare(self, skip=()):
        ours = host_tree(rdump(self.img, lib.path(self.name + "-card")), skip)
        theirs = no_root_modes(host_tree(self.ref, skip))
        if ours != theirs:
            raise Failure(f"{self.name}: the trees differ:\n{tree_diff(ours, theirs)}")
        lib.fsck(self.img)
        return len(ours)


def origins_bytes(root):
    p = os.path.join(root, "device", "store", "origins.json")
    return open(p, "rb").read() if os.path.exists(p) else None


ORIGIN = {"repo": "github.com/gizlet-test/hello", "repository_id": 4242, "channel": "stable"}


# ---- equivalence ----

@skippable
def test_install_update_uninstall():
    img = base_image("iu.img")
    pair = Pair("iu", img)
    v1 = write_pkg("hello-1.gzl", package("io.test.hello", "1.0.0"))
    ours, _ = pair.install(v1, "io.test.hello", "1.0.0", ORIGIN, favorite=True)
    eq((ours["id"], ours["version"], ours["replaced"], ours["starred"]),
       ("io.test.hello", "1.0.0", None, True), "first install")
    eq(ours["files"], len(app_files()) - 2 + 2, "files")
    pair.compare()
    v2 = write_pkg("hello-2.gzl", package("io.test.hello", "2.0.0", files=app_files("2.0.0", 2)))
    ours, _ = pair.install(v2, "io.test.hello", "2.0.0", dict(ORIGIN, channel="dev"), favorite=True)
    eq((ours["replaced"], ours["starred"]), ("1.0.0", True), "update")
    pair.compare()
    # A second app, starred after the first.
    other = write_pkg("other.gzl", package("io.test.other", "0.1.0", files=app_files("0.1.0", 3)))
    pair.install(other, "io.test.other", "0.1.0", None, favorite=True)
    n = pair.compare()
    eq(lib.cat(img, f"/profiles/{PROFILE}/launcher/inbox-stars"),
       b"io.test.hello\nio.test.other\n", "inbox-stars")
    pair.uninstall("io.test.hello")
    pair.compare()
    pair.uninstall("io.test.other")
    pair.compare()
    eq(lib.gc("uninstall", {"app": "io.test.other"}, dev=img), {"removed": False}, "not installed")
    return f"{n} paths identical"


@skippable
def test_origin_rules():
    img = base_image("or.img")
    pair = Pair("or", img)
    app = "io.test.origin"
    v1 = write_pkg("or-1.gzl", package(app, "1.0.0"))
    pair.install(v1, app, "1.0.0", ORIGIN)
    v2 = write_pkg("or-2.gzl", package(app, "1.1.0", files=app_files("1.1.0", 5)))
    # Another repository, or another repository at the same path, replaces
    # it, and its origin replaces the recorded one.
    pair.install(v2, app, "1.1.0", dict(ORIGIN, repo="github.com/someone/else"))
    pair.compare()
    eq(json.loads(origins_bytes(pair.ref))[app]["repo"], "github.com/someone/else", "origin replaced")
    pair.install(v1, app, "1.0.0", dict(ORIGIN, repository_id=1))
    pair.compare()
    eq(json.loads(origins_bytes(pair.ref))[app]["repository_id"], 1, "renamed repository's origin")
    # A local package replaces it and drops its origin.
    pair.install(v2, app, "1.1.0", None)
    pair.compare()
    check(app not in json.loads(origins_bytes(pair.ref)), "origin dropped")
    # Installed from a file: a Store package replaces it too.
    pair.install(v1, app, "1.0.0", ORIGIN)
    pair.compare()
    # Not installed: any origin goes.
    pair.uninstall(app)
    pair.install(v1, app, "1.0.0", dict(ORIGIN, channel="dev"))
    return f"{pair.compare()} paths identical"


TRICKY_ORIGINS = rb'''{"io.test.keep": {"repo": "github.com/gizlet-test/hello", "category": "tools",
  "repository_id": 4242, "version": "0.9", "tag": "v0.9", "sha256": "00", "channel": "dev",
  "future": {"b": 2, "a": [1, -1, 0.5], "b": 3}, "aaa": "\u00e9\ud83d\ude00\u001f\/\b\f", "raw": "RAW"},
 "io.test.b-other": {"repo": "github.com/o/other", "category": null, "version": "1", "tag": "v1",
  "sha256": "ab", "channel": "nightly",
  "floats": [0.1, -0.0, 1e-7, 1e16, 1e15, 0.000001, 1.5e300, 5e-324, 1e-400,
   2.2250738585072014e-308, 1.7976931348623157e308, 123456789012345678901234567890,
   9007199254740993.0, 0.30000000000000004441, 100000000000000000000000.0, 3.0e-5,
   1.2345678901234567890123e-30, 18446744073709551616, 299792458e-5, 7e22, 8.5e22],
  "ints": [18446744073709551615, -9223372036854775808, -0, 0, 12],
  "e": {}, "x": [], "n": null, "t": true}}'''.replace(b"RAW", "é😀".encode())


@skippable
def test_origins_round_trip():
    """origins.json as serde_json reads and writes it: unknown fields kept
    and sorted, floats as the launcher's parser and ryu make them."""
    img = base_image("rt.img")
    put_file(img, "/device/store/origins.json", TRICKY_ORIGINS)
    pair = Pair("rt", img)
    app = "io.test.keep"
    pkg = write_pkg("keep.gzl", package(app, "1.0.0"))
    pair.install(pkg, app, "1.0.0", ORIGIN)
    pair.compare()
    got = json.loads(origins_bytes(pair.ref))
    eq((got[app]["category"], got[app]["future"]["b"]), ("tools", 3), "category and fields kept")
    # Another app's origin, dropped by an uninstall.
    lib.debugfs(img, [f"mkdir /{APPS}/io.test.b-other"], write=True)
    put_file(img, f"/{APPS}/io.test.b-other/manifest.json",
             manifest("io.test.b-other", "1", entry="x"))
    os.makedirs(os.path.join(pair.ref, APPS, "io.test.b-other"), exist_ok=True)
    shutil.copy(lib.path("put.tmp"), os.path.join(pair.ref, APPS, "io.test.b-other", "manifest.json"))
    os.chmod(os.path.join(pair.ref, APPS, "io.test.b-other", "manifest.json"), 0o644)
    os.chmod(os.path.join(pair.ref, APPS, "io.test.b-other"), 0o755)
    pair.uninstall("io.test.b-other")
    pair.compare()
    # An origins.json that does not parse (no tag) reads as none: an
    # uninstall writes {}.
    put_file(img, "/device/store/origins.json",
             b'{"io.test.keep": {"repo": "github.com/gizlet-test/hello", "version": "1", "sha256": "x"}}')
    shutil.copy(lib.path("put.tmp"), os.path.join(pair.ref, "device/store/origins.json"))
    pair.uninstall(app)
    n = pair.compare()
    eq(origins_bytes(pair.ref), b"{}", "origins.json")
    return f"{n} paths identical"


@skippable
def test_recovery_first():
    """What a cut-short install left: recovery runs before the next one."""
    img = base_image("rc.img")
    old = package("io.test.cut", "1.0.0")
    pair_img = img
    # The old version as .old-<id> with no <id>, junk staging and removal
    # folders, and pending.json of an install that landed for another app.
    pkg = write_pkg("cut.gzl", old)
    lib.gc("install", {"app": "io.test.cut", "src": pkg, "size": len(old), "sha256": sha(old),
                       "origin": ORIGIN}, dev=img)
    land = package("io.test.landed", "3.0.0", files=app_files("3.0.0", 9))
    lpkg = write_pkg("landed.gzl", land)
    lib.gc("install", {"app": "io.test.landed", "src": lpkg, "size": len(land), "sha256": sha(land),
                       "origin": None}, dev=img)
    pending = json.dumps(["io.test.landed", {"repo": "github.com/x/landed", "repository_id": 7,
                                             "version": "3.0.0", "tag": "v3.0.0",
                                             "sha256": "11" * 32, "channel": "stable",
                                             "extra": [1.5]}, "1.000000000"]).encode()
    put_file(img, "/device/store/pending.json", pending, 0o600)
    lib.debugfs(img, [f"cd /{APPS}", "link io.test.cut .old-io.test.cut", "unlink io.test.cut",
                      "mkdir .install-4711", "mkdir .install-4711/sub", "mkdir .remove-io.test.x-12"],
                write=True)
    pair = Pair("rc", pair_img)
    other = write_pkg("rc-other.gzl", package("io.test.next", "1.0.0", files=app_files("1.0.0", 4)))
    pair.install(other, "io.test.next", "1.0.0", None)
    n = pair.compare()
    tree = lib.ls_tree(img, APPS)
    check("io.test.cut/manifest.json" in tree and ".old-io.test.cut" not in tree, "backup restored")
    check("io.test.landed" in json.loads(origins_bytes(pair.ref)), "pending origin committed")
    return f"{n} paths identical"


@skippable
def test_package_variants():
    """Packages both installers accept, unpacked identically."""
    img = base_image("pv.img")
    pair = Pair("pv", img)
    cases = []
    files = app_files("1.0.0", 11)
    # CHECKSUMS: uppercase hex, CRLF, blank lines, any order.
    listed = [f for f in files + [dict(name="manifest.json", data=manifest("io.test.sums"))] if is_file(f)]
    sums = "\r\n".join(f"{sha(f.get('data', b'')).upper()}  {f['name']}" for f in reversed(listed))
    cases.append(("io.test.sums", "1.0.0", package("io.test.sums", files=files, sums="\n  \n" + sums + "\r\n\r\n")))
    # schema 2 app, unknown fields with lone surrogates, runtime 1.
    mf = (b'{"schema": 2, "kind": "app", "runtime": 1, "id": "io.test.schema2", "name": "S", '
          b'"version": "1", "tier": "lite", "target": "' + TARGET.encode() +
          b'", "entry": "bin/run", "later": {"x": "\\ud800", "y": [1e999999999999]}, '
          b'"names": {"zh": "\\u4e2d"}}')
    deep = b'{"schema": 1, "zz": ' + b"[" * 300 + b"]" * 300 + b"," + manifest("io.test.deep")[1:]
    cases.append(("io.test.schema2", "1", package("io.test.schema2", "1", mf=mf)))
    cases.append(("io.test.deep", "1.0.0", package("io.test.deep", mf=deep)))
    # A static musl program, and a full-tier package's twin for lite.
    musl = [dict(name="bin/run", data=elf(False), mode=0o100755), dict(name="lib/x.so", data=elf(True))]
    cases.append(("io.test.musl", "1.0.0", package("io.test.musl", files=musl,
                                                    target="aarch64-unknown-linux-musl")))
    # Bytes after a deflate stream's end, files with no folder entries, a
    # 128-character ID, an entry file with no execute bit.
    long_id = "io." + "a" * 60 + "." + "b" * 61
    trailing = [dict(name="bin/run", data=b"x" * 5000, compressed=deflate(b"x" * 5000) + b"junk"),
                dict(name="a/b/c/d/e/f/g.txt", data=b"g")]
    cases.append((long_id, "1.0.0", package(long_id, files=trailing)))
    for app, version, data in cases:
        p = write_pkg(app + ".gzl", data)
        pair.install(p, app, version)
    n = pair.compare()
    modes = lib.ls_tree(img, f"{APPS}/io.test.sums")
    eq(oct(modes["bin/run"][0]), oct(0o100755), "the entry is executable")
    eq(oct(modes["tool"][0]), oct(0o100755), "an executable file")
    eq(oct(modes["dos.bin"][0]), oct(0o100644), "a DOS entry's mode is ignored")
    eq(oct(modes["assets/big.bin"][0]), oct(0o100644), "0600 becomes 0644")
    eq(oct(modes["assets"][0]), oct(0o040000 | PACKAGE_DIR_MODE), "folders 0755")
    eq(modes["bin/run"][1:3], (0, 0), "root's")
    return f"{len(cases)} packages, {n} paths identical"


def zip_manifest(data):
    import io
    import zipfile
    return zipfile.ZipFile(io.BytesIO(data)).read("manifest.json")


def listing(files, app):
    return "".join(f"{sha(x.get('data', b''))}  {x['name']}\n" for x in files if is_file(x)) + \
        f"{sha(manifest(app))}  manifest.json\n"


def bad_packages():
    """(label, app, package, gizlet-card's code): packages both refuse."""
    app = "io.test.bad"
    f = app_files("1.0.0", 7)
    big = [dict(name=f"n{i}", data=b"", method=0) for i in range(20001)]
    out = [
        ("split archive", package(app, eocd=dict(disk=1)), "invalid"),
        ("counts differ", package(app, eocd=dict(here=3)), "invalid"),
        ("ZIP64 count", package(app, eocd=dict(here=0xffff, total=0xffff)), "invalid"),
        ("ZIP64 size", package(app, eocd=dict(cd_size=0xffffffff)), "invalid"),
        ("too many files", package(app, files=big), "invalid"),
        ("directory over 16 MiB", package(app, files=f + [dict(name=f"c{i}", data=b"", comment=b"c" * 65000)
                                                          for i in range(260)]), "invalid"),
        ("encrypted", package(app, files=f + [dict(name="enc", data=b"x", flags=0x801)]), "invalid"),
        ("strong encryption", package(app, files=f + [dict(name="enc", data=b"x", flags=0x840)]), "invalid"),
        ("not ASCII, no UTF-8 flag", package(app, files=f + [dict(name="café", data=b"x", flags=0)]), "invalid"),
        ("not UTF-8", package(app, files=f + [dict(name=b"bad\xff", data=b"x")]), "invalid"),
        ("Unicode Path extra", package(app, files=f + [dict(name="up", data=b"x",
                                                            extra=struct.pack("<HH", 0x7075, 1) + b"\x01")]), "invalid"),
        ("folder by mode, method 99", package(app, files=f + [dict(name="d", mode=0o040755, method=99)]), "invalid"),
        ("symbolic link", package(app, files=f + [dict(name="ln", data=b"bin/run", mode=0o120777)]), "invalid"),
        ("device", package(app, files=f + [dict(name="dev", data=b"", mode=0o020644)]), "invalid"),
        ("setuid", package(app, files=f + [dict(name="su", data=b"x", mode=0o104755)]), "invalid"),
        ("method 12", package(app, files=f + [dict(name="bz", data=b"x", method=12, compressed=b"x")]), "invalid"),
        ("ASCII case twins", package(app, files=f + [dict(name="Read.me", data=b"1"), dict(name="read.ME", data=b"2")]), "invalid"),
        ("Unicode case twins", package(app, files=f + [dict(name="Été", data=b"1"),
                                                       dict(name="été", data=b"2")]), "invalid"),
        ("dotted I twins", package(app, files=f + [dict(name="İ", data=b"1"), dict(name="i̇", data=b"2")]), "invalid"),
        ("final sigma twins", package(app, files=f + [dict(name="ΟΣ", data=b"1"), dict(name="ος", data=b"2")]), "invalid"),
        ("file and folder", package(app, files=f + [dict(name="data", data=b"1"), dict(name="DATA/x", data=b"2")]), "invalid"),
        ("over 8 GiB", package(app, files=f + [dict(name=f"h{i}", data=b"", size=0xfffffff0, method=0) for i in range(3)]), "invalid"),
        ("manifest over 64 KiB", package(app, mf=manifest(app, pad="x" * 70000)), "invalid"),
        ("CHECKSUMS over 4 MiB", package(app, files=f, sums=listing(f, app) + "\n" * (4 * MiB)), "invalid"),
        ("local name differs", package(app, files=f + [dict(name="ln.txt", data=b"x", local_name=b"other.txt")]), "invalid"),
        ("local header damaged", package(app, files=f + [dict(name="ls.txt", data=b"x", local_sig=0x12345678)]), "invalid"),
        ("no manifest", zip_bytes(f + [dict(name="CHECKSUMS", data=b"")]), "invalid"),
        ("no CHECKSUMS", zip_bytes(f + [dict(name="manifest.json", data=manifest(app))]), "invalid"),
        ("wrong size", package(app, files=f + [dict(name="short", data=b"abc", size=4)]), "checksum"),
        ("corrupt deflate", package(app, files=f + [dict(name="cd", data=b"y" * 100, compressed=b"\xff" * 20)]), "invalid"),
        ("incomplete deflate", package(app, files=f + [dict(name="inc", data=b"z" * 5000,
                                                            compressed=deflate(b"z" * 5000, False))]), "invalid"),
        ("deflate longer than its size", package(app, files=f + [dict(name="long", data=b"z" * 50, size=49)]), "checksum"),
        ("checksum mismatch", package(app, files=f, sums="".join(f"{'0' * 64}  {x['name']}\n" for x in f if x.get("data") is not None)), "checksum"),
        ("bad CHECKSUMS line", package(app, files=f, sums="abc def\n"), "checksum"),
        ("CHECKSUMS lists itself", package(app, files=[dict(name="bin/run", data=b"r")],
                                           sums=f"{sha(b'r')}  bin/run\n{sha(manifest(app))}  manifest.json\n{'0' * 64}  CHECKSUMS\n"), "checksum"),
        ("CHECKSUMS not UTF-8", package(app, files=[dict(name="bin/run", data=b"r")], sums=b"\xff\xfe\n"), "checksum"),
        ("a file not listed", package(app, files=[dict(name="bin/run", data=b"r"), dict(name="x", data=b"x")],
                                      sums=f"{sha(b'r')}  bin/run\n{sha(manifest(app))}  manifest.json\n"), "checksum"),
        ("listed twice", package(app, files=[dict(name="bin/run", data=b"r")],
                                 sums=f"{sha(b'r')}  bin/run\n{sha(b'r')}  bin/run\n{sha(manifest(app))}  manifest.json\n"), "checksum"),
        ("another app's ID", package("io.test.other"), "invalid"),
        ("a service", package(app, mf=manifest(app, schema=2, kind="service")), "unsupported"),
        ("not JSON", package(app, mf=b"{nope"), "invalid"),
        ("trailing comma", package(app, mf=manifest(app)[:-1] + b",}"), "invalid"),
        ("duplicate field", package(app, mf=b'{"id":"' + app.encode() + b'",' + manifest(app)[1:]), "invalid"),
        ("byte order mark", package(app, mf=b"\xef\xbb\xbf" + manifest(app)), "invalid"),
        ("an array", package(app, mf=b"[" + manifest(app) + b"]"), "invalid"),
        ("runtime 2", package(app, mf=manifest(app, runtime=2)), "invalid"),
        ("schema 2 without kind", package(app, mf=manifest(app, schema=2)), "invalid"),
        ("schema 3 without kind", package(app, mf=manifest(app, schema=3)), "invalid"),
        ("schema 1 service", package(app, mf=manifest(app, kind="service")), "invalid"),
        ("blank name", package(app, mf=manifest(app, name=" 　\t")), "invalid"),
        ("entry outside", package(app, entry="../run"), "invalid"),
        ("icon with a colon", package(app, icon="c:icon.png"), "invalid"),
        ("no entry file", package(app, entry="bin/missing"), "invalid"),
        ("entry is a folder", package(app, entry="bin"), "invalid"),
        ("schema as float", package(app, mf=manifest(app)[:-1] + b',"schema":1.0}'), "invalid"),
        ("two-part target", package(app, target="aarch64-linux"), "invalid"),
        ("another target", package(app, target="x86_64-unknown-linux-gnu"), "target"),
        ("full tier", package(app, tier="full"), "tier"),
        ("dynamic musl", package(app, files=[dict(name="bin/run", data=elf(True), mode=0o100755)],
                                 target="aarch64-unknown-linux-musl"), "target"),
        ("missing payload file", package(app, schema=3, kind="app", runner="io.test.rt", payload="missing.sqfs"), "invalid"),
        ("payload with slash", package(app, schema=3, kind="app", payload="sub/p.sqfs"), "invalid"),
        ("mount_names with slash", package(app, schema=3, kind="app", mount_names=["sub/m.sqfs"]), "invalid"),
        ("runner with dotdot", package(app, schema=3, kind="app", runner="../bad"), "invalid"),
        ("runtimes with leading slash", package(app, schema=3, kind="app", runtimes=["/abs/path"]), "invalid"),
        ("capabilities on app", package(app, schema=3, kind="app", capabilities=["CAP_NET_ADMIN"]), "invalid"),
    ]
    return [(label, app, data, code) for label, data, code in out]


@skippable
def test_rejections():
    """Every zip, CHECKSUMS and manifest rule: both refuse, nothing changes."""
    img = base_image("rj.img", size=64 * MiB)
    pair = Pair("rj", img)
    before = lib.sha256_file(img)
    codes = {}
    for label, app, data, code in bad_packages():
        p = write_pkg("bad.gzl", data)
        try:
            ours, theirs = pair.install(p, app, "1.0.0", expect=code)
        except Failure as e:
            raise Failure(f"{label}: {e}")
        codes[label] = (ours["code"], theirs.get("code"))
        eq(lib.sha256_file(img), before, f"{label}: the card is unchanged")
    pair.compare()
    return f"{len(codes)} packages refused by both"


@skippable
def test_profiles():
    """The stars go to the profile that boots next: boot-profile's, else the oldest."""
    old, new = "1111111111111111", "2222222222222222"
    with open(lib.path("p-old.ini"), "w") as f:
        f.write("name = Old\ncreated = +100\n")
    with open(lib.path("p-new.ini"), "w") as f:
        f.write("created = 50x\nname = New\ncreated = 200\n")
    img = base_image("pf.img", boot_profile=False, cmds=[
        f"mkdir /profiles/{old}", f"write {lib.path('p-old.ini')} /profiles/{old}/profile.ini",
        f"mkdir /profiles/{new}", f"write {lib.path('p-new.ini')} /profiles/{new}/profile.ini",
        f"mkdir /profiles/{new}/launcher"])
    # The fixture's own profile is created 1700000000: the oldest is `old`.
    eq(lib.gc("info", dev=img)["boot_profile"], old, "boot_profile")
    pair = Pair("pf", img)
    p = write_pkg("pf.gzl", package("io.test.star"))
    pair.install(p, "io.test.star", favorite=True)
    # The non-Gizlet OS reference writes boot-profile when there is none.
    pair.compare(skip={"device/boot-profile"})
    eq(lib.cat(img, f"/profiles/{old}/launcher/inbox-stars"), b"io.test.star\n", "starred")
    lib.debugfs(img, ["rm /device/boot-profile"], write=True)
    put_file(img, "/device/boot-profile", f"  {new}\n".encode(), 0o600)
    eq(lib.gc("info", dev=img)["boot_profile"], new, "boot_profile named")
    with open(os.path.join(pair.ref, "device/boot-profile"), "w") as f:
        f.write(f"  {new}\n")
    os.chmod(os.path.join(pair.ref, "device/boot-profile"), 0o600)
    # An existing stars file: invalid lines dropped on the rewrite.
    put_file(img, f"/profiles/{new}/launcher/inbox-stars", b" io.test.a \nnot an id\nio.test.a\n", 0o600)
    shutil.copy(lib.path("put.tmp"), os.path.join(pair.ref, f"profiles/{new}/launcher/inbox-stars"))
    os.chmod(os.path.join(pair.ref, f"profiles/{new}/launcher/inbox-stars"), 0o600)
    pair.install(p, "io.test.star", favorite=True)
    pair.compare()
    eq(lib.cat(img, f"/profiles/{new}/launcher/inbox-stars"), b"io.test.a\nio.test.star\n", "stars")
    return "boot-profile and oldest"


@test
def test_no_profile():
    """With no profile the star waits in device/inbox-stars."""
    img = base_image("np.img", boot_profile=False)
    lib.debugfs(img, [f"rmdir /profiles/{PROFILE}/home", f"rmdir /profiles/{PROFILE}/apps",
                      f"rm /profiles/{PROFILE}/profile.ini", f"rmdir /profiles/{PROFILE}"], write=True)
    eq(lib.gc("info", dev=img)["boot_profile"], None, "no boot profile")
    for app in ("io.test.one", "io.test.two", "io.test.one"):
        data = package(app)
        p = write_pkg(app + ".gzl", data)
        r = lib.gc("install", {"app": app, "src": p, "size": len(data), "sha256": sha(data),
                               "favorite": True}, dev=img)
        eq(r["starred"], True, "starred")
    eq(lib.cat(img, "/device/inbox-stars"), b"io.test.one\nio.test.two\n", "device/inbox-stars")
    eq(oct(lib.ls_tree(img, "device")["inbox-stars"][0]), oct(0o100600), "mode")
    lib.fsck(img)


@skippable
def test_htree_apps():
    """An apps folder big enough to be indexed (htree)."""
    img = base_image("ht.img", size=128 * MiB)
    lib.debugfs(img, [f"mkdir /{APPS}/io.test.filler-{i:03d}-{'x' * 40}" for i in range(250)], write=True)
    lib.run([lib.tool("e2fsck"), "-fyD", img], check_rc=False)
    lib.fsck(img)
    flags = lib.debugfs(img, [f"stat /{APPS}"])
    check("Flags: 0x1000" in flags or "Flags: 0x81000" in flags, f"htree: {flags[:300]}")
    pair = Pair("ht", img)
    p = write_pkg("ht.gzl", package("io.test.indexed"))
    pair.install(p, "io.test.indexed", origin=ORIGIN)
    p2 = write_pkg("ht2.gzl", package("io.test.indexed", "2.0.0", files=app_files("2.0.0", 8)))
    pair.install(p2, "io.test.indexed", "2.0.0", origin=ORIGIN)
    pair.compare()
    pair.uninstall("io.test.indexed")
    return f"{pair.compare()} paths identical"


@skippable
def test_inbox_source():
    """A package already in device/inbox, installed in place."""
    data = package("io.test.inbox")
    name = "io.test.inbox-1.0.0-aarch64-unknown-linux-gnu-lite.gzl"
    img = base_image("ib.img", cmds=["mkdir /device/inbox"])
    put_file(img, f"/device/inbox/{name}", data, 0o600)
    pair = Pair("ib", img)
    pair.install(write_pkg(name, data), "io.test.inbox", origin=ORIGIN, inbox=name)
    pair.compare()
    eq(lib.cat(img, f"/device/inbox/{name}"), data, "the inbox file stays")
    lib.gc("install", {"app": "io.test.inbox", "inbox": "nope.gzl", "size": 1, "sha256": "0" * 64},
           dev=img, ok="not_found")
    lib.gc("install", {"app": "io.test.inbox", "inbox": "../x.gzl", "size": 1, "sha256": "0" * 64},
           dev=img, ok="invalid")
    return "installed from device/inbox"


def fetch(url):
    return urllib.request.urlopen(urllib.request.Request(url, headers={"User-Agent": "gizlet-card-tests"}),
                                  timeout=300)


def store_package(repo):
    """A Store package of `repo` for the handheld: offer, file, checked."""
    url = f"https://gizlet.io/api/v1/gizlets/{repo}/install?target={TARGET}&tier=lite"
    offer = json.loads(fetch(url).read())
    pkg = offer["package"]
    path = lib.path("store", pkg["file"])
    os.makedirs(os.path.dirname(path), exist_ok=True)
    if not os.path.exists(path):
        with fetch(pkg["url"]) as r, open(path + ".part", "wb") as f:
            shutil.copyfileobj(r, f)
        os.rename(path + ".part", path)
    eq(lib.sha256_file(path), pkg["sha256"], f"{repo} package")
    return offer, path


@skippable
def test_store_packages():
    if not STORE:
        raise Skip("GC_STORE=1 downloads Store packages")
    img = base_image("st.img", size=256 * MiB)
    pair = Pair("st", img)
    names = []
    for repo in ("github.com/gizlet/lights-on", "github.com/gizlet/rayui-gallery"):
        offer, path = store_package(repo)
        origin = {"repo": offer["repo"], "repository_id": offer["repository_id"], "channel": "stable"}
        r, _ = pair.install(path, offer["id"], offer["version"], origin, favorite=True)
        names.append(f"{offer['id']} {offer['version']} ({r['files']} files, {r['bytes']} bytes)")
    n = pair.compare()
    pair.uninstall(offer["id"])
    pair.compare()
    return f"{', '.join(names)}: {n} paths identical"


# ---- without the reference ----

@test
def test_serve_install():
    """In serve, the request number is `id` and the app's ID is `app`."""
    img = base_image("sv.img")
    data = package("io.test.serve")
    p = write_pkg("serve.gzl", data)
    s = lib.Serve(img)
    s.send_raw(json.dumps({"id": "req-7", "op": "install", "app": "io.test.serve", "src": p,
                           "size": len(data), "sha256": sha(data), "origin": ORIGIN,
                           "favorite": True}))
    progress = []
    while True:
        ev = s.read()
        eq(ev["id"], "req-7", "event id")
        if "progress" in ev:
            progress.append(ev["progress"])
            continue
        break
    check(ev["ok"], f"install: {ev}")
    eq((ev["result"]["id"], ev["result"]["starred"]), ("io.test.serve", True), "result")
    check(progress and all(a["done"] <= a["total"] for a in progress), "progress")
    check(all(b["done"] >= a["done"] for a, b in zip(progress, progress[1:])), "progress grows")
    s.send_raw(json.dumps({"id": 8, "op": "info"}))
    info = s.read()
    pkgs = {x["id"]: x for x in info["result"]["packages"]}
    want = sum(len(f.get("data", b"")) for f in app_files()) + len(manifest("io.test.serve")) + \
        len(zip_manifest_sums(data))
    eq(pkgs["io.test.serve"]["bytes"], want, "info bytes")
    eq(info["result"]["boot_profile"], PROFILE, "boot_profile")
    eq(info["result"]["origins"]["io.test.serve"]["repository_id"], 4242, "origin")
    s.send_raw(json.dumps({"id": 9, "op": "uninstall", "app": "io.test.serve"}))
    r = s.read()
    eq((r["id"], r["result"]), (9, {"removed": True}), "uninstall")
    s.send_raw(json.dumps({"id": 10, "op": "uninstall", "app": "io.test.serve"}))
    eq(s.read()["result"], {"removed": False}, "again")
    s.send_raw(json.dumps({"id": 11, "op": "uninstall", "id_": 1}))
    eq(s.read()["error"]["code"], "invalid", "no app")
    eq(s.finish(), 0, "serve exit")
    lib.fsck(img)
    return f"{len(progress)} progress events"


def zip_manifest_sums(data):
    import io
    import zipfile
    return zipfile.ZipFile(io.BytesIO(data)).read("CHECKSUMS")


@test
def test_install_arguments():
    img = base_image("ar.img")
    data = package("io.test.args")
    p = write_pkg("args.gzl", data)
    good = {"app": "io.test.args", "src": p, "size": len(data), "sha256": sha(data)}
    for bad in ({"id": "io.test.args"}, {"app": "Bad.ID"}, {"src": None, "inbox": None},
                {"inbox": "x.gzl"}, {"size": -1}, {"sha256": sha(data)[:63]},
                {"origin": {"repo": "gitlab.com/a/b", "repository_id": 1, "channel": "stable"}},
                {"origin": dict(ORIGIN, channel="beta")}, {"origin": dict(ORIGIN, repository_id="1")},
                {"favorite": 1}):
        args = dict(good, **bad)
        for k in [k for k, v in args.items() if v is None]:
            del args[k]
        if "id" in bad:
            del args["app"]
        lib.gc("install", args, dev=img, ok="invalid")
    lib.gc("install", dict(good, size=len(data) + 1), dev=img, ok="checksum")
    # Upper case is fine; the origin records lower case.
    r = lib.gc("install", dict(good, sha256=sha(data).upper(), origin=ORIGIN), dev=img)
    eq(lib.gc("info", dev=img)["origins"]["io.test.args"]["sha256"], sha(data), "sha256 in lower case")
    lib.gc("uninstall", {"app": "io.test.args"}, dev=img)
    lib.gc("install", dict(good, sha256="0" * 64), dev=img, ok="checksum")
    lib.gc("install", dict(good, src=lib.path("pkgs", "missing.gzl")), dev=img, ok="not_found")
    lib.gc("uninstall", {"id": "io.test.args"}, dev=img, ok="invalid")
    lib.debugfs(img, ["mkdir /device/packages/services", "mkdir /device/packages/services/io.test.svc"],
                write=True)
    lib.gc("uninstall", {"app": "io.test.svc"}, dev=img, ok="unsupported")
    svc = package("io.test.svc")
    lib.gc("install", {"app": "io.test.svc", "src": write_pkg("svc.gzl", svc), "size": len(svc),
                       "sha256": sha(svc)}, dev=img, ok="invalid")
    lib.fsck(img)


@test
def test_no_space():
    img = base_image("ns.img", size=8 * MiB)
    import random
    r = random.Random(5)
    files = [dict(name="bin/run", data=b"r"), dict(name="blob", data=bytes(r.getrandbits(8) for _ in range(9 * MiB)), method=0)]
    data = package("io.test.big", files=files)
    p = write_pkg("big.gzl", data)
    before = lib.sha256_file(img)
    e = lib.gc("install", {"app": "io.test.big", "src": p, "size": len(data), "sha256": sha(data)},
               dev=img, ok="no_space")
    check(e["needed"] > e["free"], f"needed/free: {e}")
    eq(lib.sha256_file(img), before, "unchanged")


@test
def test_info_bytes_and_stamp():
    """info: each package's bytes; the manifest's mtime has nanoseconds."""
    img = base_image("in.img")
    data = package("io.test.info")
    p = write_pkg("info.gzl", data)
    args = {"app": "io.test.info", "src": p, "size": len(data), "sha256": sha(data)}
    lib.gc("install", args, dev=img)
    info = lib.gc("info", dev=img)
    pk = [x for x in info["packages"] if x["id"] == "io.test.info"][0]
    total = sum(len(f.get("data", b"")) for f in app_files()) + len(manifest("io.test.info")) + \
        len(zip_manifest_sums(data))
    eq(pk["bytes"], total, "bytes")
    st = lib.debugfs(img, [f"stat /{APPS}/io.test.info/manifest.json"])
    check(" mtime: 0x" in st and ":" in st, "mtime")
    stamps = set()
    for _ in range(3):
        lib.gc("install", args, dev=img)
        st = lib.debugfs(img, [f"stat /{APPS}/io.test.info/manifest.json"])
        line = [l for l in st.splitlines() if l.strip().startswith("mtime:")][0]
        stamps.add(line)
    eq(len(stamps), 3, "every install has its own stamp")
    lib.fsck(img)


@test
def test_folder_modes():
    """A card with no device/packages/ yet: gizlet-card makes it and its
    apps/ 0711 and the package's folders 0755, files 0755 or 0644, all
    root's, and no save folder; with a reference, the same tree."""
    img = base_image("fm.img", dirs=False)
    app = "io.test.modes"
    data = package(app)
    p = write_pkg("fm.gzl", data)
    if REF:
        pair = Pair("fm", img)
        pair.install(p, app)
        pair.compare()
    else:
        lib.gc("install", {"app": app, "src": p, "size": len(data), "sha256": sha(data)}, dev=img)
        lib.fsck(img)
    tree = lib.ls_tree(img, "device")
    dirs = {k: v for k, v in tree.items() if v[0] & 0o170000 == 0o040000}
    files = {k: v for k, v in tree.items() if v[0] & 0o170000 == 0o100000}
    for rel in ("packages", "packages/apps"):
        eq(oct(dirs[rel][0]), oct(0o040000 | PACKAGES_MODE), rel)
    pkg = [k for k in dirs if k.startswith(f"packages/apps/{app}")]
    check(len(pkg) > 5, f"package folders: {pkg}")
    for rel in pkg:
        eq(oct(dirs[rel][0]), oct(0o040000 | PACKAGE_DIR_MODE), rel)
    for rel, v in files.items():
        if rel.startswith(f"packages/apps/{app}/"):
            check(v[0] in (0o100755, 0o100644), f"{rel}: {oct(v[0])}")
    eq(oct(dirs["store"][0]), oct(0o040700), "device/store stays 0700")
    check(all(v[1:3] == (0, 0) for v in tree.values()), "all root's")
    eq(lib.ls_tree(img, f"profiles/{PROFILE}/apps"), {}, "no save folder")
    return f"{len(pkg)} package folders"


# ---- crash ----

def ref_state(img, name):
    """The card after e2fsck -p and the handheld's recovery: apps, runtimes and origins."""
    prefix = rdump(img, lib.path(name))
    run_ref(prefix, ["list"])
    run_ref(prefix, ["store", "updates"], check_rc=False)
    tree = {k: v for k, v in host_tree(prefix).items()
            if ((k.startswith(APPS + "/") and not k.startswith(f"{APPS}/.install-")) or
                (k.startswith(RUNTIMES + "/") and not k.startswith(f"{RUNTIMES}/.install-")))}
    left = [k for k in host_tree(prefix) if k.startswith(f"{APPS}/.") or k.startswith(f"{RUNTIMES}/.")]
    return tree, origins_bytes(prefix), left, os.path.exists(os.path.join(prefix, "device/store/pending.json"))


def crash_run(base, request, name, limit=2000, stale_origin=False):
    """Cuts the request before each of its writes. With stale_origin an
    uninstall may leave its origin behind once the app is gone, as the
    handheld's own Store::uninstall does when cut between the two."""
    lib.fsck(base)
    old = ref_state(base, name + "-old")
    full = lib.path(name + "-full.img")
    shutil.copy(base, full)
    lib.gc(request[0], request[1], dev=full)
    new = ref_state(full, name + "-new")
    check(old[:2] != new[:2], "the request changes something")
    counts = {"old": 0, "new": 0}
    img = lib.path(name + "-cut.img")
    for n in range(limit):
        shutil.copy(base, img)
        env = dict(os.environ, GIZLET_CARD_TEST_CRASH_AFTER=str(n))
        p = subprocess.run([lib.BIN, "--device", img, request[0], json.dumps(request[1])],
                           capture_output=True, env=env)
        if p.returncode == 0:
            return n, counts
        eq(p.returncode, 99, f"cut {n}: {p.stdout!r} {p.stderr!r}")
        rc, out = lib.fsck_preen(img)
        check(rc in (0, 1), f"cut {n}: e2fsck -p exited {rc}:\n{out}")
        lib.fsck(img)
        state = ref_state(img, name + "-cut")
        if state[:2] == old[:2]:
            counts["old"] += 1
        elif state[:2] == new[:2]:
            counts["new"] += 1
        elif stale_origin and state[0] == new[0] and state[1] == old[1]:
            counts["stale"] = counts.get("stale", 0) + 1
        else:
            got, want = state[0], new[0] if any(k in state[0] for k in new[0] if k not in old[0]) else old[0]
            raise Failure(f"cut {n}: neither the old nor the new state:\n{tree_diff(got, want)}\n"
                          f"origins {state[1]!r}\nold {old[1]!r}\nnew {new[1]!r}")
        check(not state[2] and not state[3], f"cut {n}: recovery left {state[2]} pending={state[3]}")
    raise Failure("the request never finished")


@skippable
def test_crash_install():
    """An update cut before every write: e2fsck -p, then the handheld's
    recovery, leave exactly the old version or the new one."""
    need_ref()
    base = base_image("cr.img", size=32 * MiB)
    files = [dict(name="bin/run", data=b"#!/bin/sh\n1\n"), dict(name="a/b.txt", data=b"b" * 9000),
             dict(name="c", data=b"c" * 20000, mode=0o100755)]
    v1 = package("io.test.crash", "1.0.0", files=files)
    p1 = write_pkg("crash-1.gzl", v1)
    lib.gc("install", {"app": "io.test.crash", "src": p1, "size": len(v1), "sha256": sha(v1),
                       "origin": ORIGIN}, dev=base)
    files2 = [dict(name="bin/run", data=b"#!/bin/sh\n2\n"), dict(name="a/b.txt", data=b"B" * 7000),
              dict(name="d/e/f", data=b"f" * 5000)]
    v2 = package("io.test.crash", "2.0.0", files=files2)
    p2 = write_pkg("crash-2.gzl", v2)
    n, counts = crash_run(base, ("install", {"app": "io.test.crash", "src": p2, "size": len(v2),
                                             "sha256": sha(v2), "origin": dict(ORIGIN, channel="dev"),
                                             "favorite": True}), "cr")
    return f"{n} writes, cut before each: old {counts['old']}, new {counts['new']}"


@test
def test_schema3_runtimes():
    img = base_image("s3.img", size=48 * MiB)

    def rt_pkg(rid, version="1.0.0", files=None, entry=None, **more):
        fs = list(files if files is not None else [dict(name="runtime.sqfs", data=b"hsqs" + b"r" * 4096)])
        return package(rid, version, files=fs, schema=3, kind="runtime", rootfs="runtime.sqfs",
                       mount_names=["runtime.sqfs"], entry=entry, **more)

    # Rejection cases checked independently of GIZLET_REF.
    bad_rt_no_rootfs = package("io.test.badrt", "1.0.0", files=[dict(name="data", data=b"x")],
                               schema=3, kind="runtime", entry=None)
    p = write_pkg("bad-no-rootfs.gzl", bad_rt_no_rootfs)
    lib.gc("install", {"app": "io.test.badrt", "src": p, "size": len(bad_rt_no_rootfs),
                       "sha256": sha(bad_rt_no_rootfs)}, dev=img, ok="invalid")

    bad_rt_missing_file = package("io.test.badrt", "1.0.0", files=[dict(name="data", data=b"x")],
                                  schema=3, kind="runtime", rootfs="missing.sqfs", entry=None)
    p = write_pkg("bad-missing-rootfs.gzl", bad_rt_missing_file)
    lib.gc("install", {"app": "io.test.badrt", "src": p, "size": len(bad_rt_missing_file),
                       "sha256": sha(bad_rt_missing_file)}, dev=img, ok="invalid")

    bad_rt_payload = rt_pkg("io.test.badrt", files=[dict(name="runtime.sqfs", data=b"hsqs"),
                                                    dict(name="p.sqfs", data=b"hsqs")],
                            payload="p.sqfs")
    p = write_pkg("bad-rt-payload.gzl", bad_rt_payload)
    lib.gc("install", {"app": "io.test.badrt", "src": p, "size": len(bad_rt_payload),
                       "sha256": sha(bad_rt_payload)}, dev=img, ok="invalid")

    # Install base runtime with GitHub origin (entry omitted).
    rt_base = rt_pkg("io.test.rt_base", "1.0.0")
    p_base = write_pkg("rt-base.gzl", rt_base)
    r = lib.gc("install", {"app": "io.test.rt_base", "src": p_base, "size": len(rt_base),
                           "sha256": sha(rt_base),
                           "origin": {"repo": "github.com/gizlet/rt-base", "repository_id": 101,
                                      "channel": "stable"}}, dev=img)
    eq((r["id"], r["version"], r["starred"]), ("io.test.rt_base", "1.0.0", False))

    # Install runner runtime referencing rt_base, using gizlet.io hosted origin (nullable repository_id).
    rt_runner = rt_pkg("io.test.runner", "2.0.0", entry="usr/bin/runner",
                       runtimes=["github.com/gizlet/rt-base"])
    p_runner = write_pkg("rt-runner.gzl", rt_runner)
    r = lib.gc("install", {"app": "io.test.runner", "src": p_runner, "size": len(rt_runner),
                           "sha256": sha(rt_runner),
                           "origin": {"repo": "gizlet.io/gizlet/runner", "repository_id": None,
                                      "channel": "dev"}}, dev=img)
    eq((r["id"], r["version"], r["starred"]), ("io.test.runner", "2.0.0", False))

    # Install extra runtime without origin.
    rt_extra = rt_pkg("io.test.rt_extra", "0.5.0")
    p_extra = write_pkg("rt-extra.gzl", rt_extra)
    lib.gc("install", {"app": "io.test.rt_extra", "src": p_extra, "size": len(rt_extra),
                       "sha256": sha(rt_extra)}, dev=img)

    # Verify runtime origin.json mode (0644) and absence from device/store/origins.json.
    rt_tree = lib.ls_tree(img, RUNTIMES)
    eq(rt_tree["io.test.rt_base/origin.json"][:3], (0o100644, 0, 0), "runtime origin.json mode 0644")
    eq(json.loads(lib.cat(img, f"/{RUNTIMES}/io.test.runner/origin.json"))["repo"], "gizlet.io/gizlet/runner")
    eq(lib.gc("info", dev=img)["origins"], {}, "origins.json stays reserved for apps/services")

    # Install runner app WITHOUT entry (runner + payload), and second app WITH entry + runtimes.
    game1 = package("io.test.game1", "1.0.0",
                    files=[dict(name="game.sqfs", data=b"hsqs" + b"g" * 1024)],
                    schema=3, kind="app", entry=None, runner="gizlet.io/gizlet/runner",
                    payload="game.sqfs", args=["--play"], platform="portmaster")
    p_game1 = write_pkg("game1.gzl", game1)
    r = lib.gc("install", {"app": "io.test.game1", "src": p_game1, "size": len(game1),
                           "sha256": sha(game1), "origin": ORIGIN}, dev=img)
    eq((r["id"], r["version"]), ("io.test.game1", "1.0.0"))

    game2_mf = json.loads(manifest("io.test.game2", "1.0.0", schema=3, kind="app", entry=None,
                                   runner="io.test.runner", runtimes=["io.test.rt_extra"]))
    game2_mf["entry"] = None
    game2_data = package("io.test.game2", "1.0.0", files=[dict(name="payload.sqfs", data=b"hsqs")],
                         mf=json.dumps(dict(game2_mf, payload="payload.sqfs")).encode())
    p_game2 = write_pkg("game2.gzl", game2_data)
    lib.gc("install", {"app": "io.test.game2", "src": p_game2, "size": len(game2_data),
                       "sha256": sha(game2_data)}, dev=img)

    # Check info: dependents & origins.
    info = lib.gc("info", dev=img)
    pkgs = {p["id"]: p for p in info["packages"]}
    eq(pkgs["io.test.rt_base"]["dependents"], ["io.test.game1", "io.test.game2"], "transitive runtime dependents")
    eq(pkgs["io.test.runner"]["dependents"], ["io.test.game1", "io.test.game2"], "runner dependents")
    eq(pkgs["io.test.rt_extra"]["dependents"], ["io.test.game2"], "extra runtime dependents")
    eq(pkgs["io.test.rt_base"]["origin"]["repo"], "github.com/gizlet/rt-base")
    check("origin" not in pkgs["io.test.rt_extra"], "local runtime has no origin")

    # Cross-kind conflicts.
    app_same_id = package("io.test.runner", "1.0.0")
    p_same = write_pkg("same-id-app.gzl", app_same_id)
    lib.gc("install", {"app": "io.test.runner", "src": p_same, "size": len(app_same_id),
                       "sha256": sha(app_same_id)}, dev=img, ok="invalid")
    rt_same_id = rt_pkg("io.test.game1", "1.0.0")
    p_rt_same = write_pkg("same-id-rt.gzl", rt_same_id)
    lib.gc("install", {"app": "io.test.game1", "src": p_rt_same, "size": len(rt_same_id),
                       "sha256": sha(rt_same_id)}, dev=img, ok="invalid")

    # Referenced runtime cannot be uninstalled directly; kind mismatch also fails.
    lib.gc("uninstall", {"app": "io.test.rt_base"}, dev=img, ok="invalid")
    lib.gc("uninstall", {"app": "io.test.rt_base", "kind": "runtime"}, dev=img, ok="invalid")
    lib.gc("uninstall", {"app": "io.test.runner", "kind": "runtime"}, dev=img, ok="invalid")
    lib.gc("uninstall", {"app": "io.test.rt_base", "kind": "app"}, dev=img, ok="invalid")
    lib.gc("uninstall", {"app": "io.test.game1", "kind": "runtime"}, dev=img, ok="invalid")

    # Removing game2 leaves all runtimes intact (no automatic GC).
    u2 = lib.gc("uninstall", {"app": "io.test.game2"}, dev=img)
    eq(u2, {"removed": True}, "uninstall game2 leaves runtimes")
    rts = {p["id"]: p for p in lib.gc("info", dev=img)["packages"] if p["kind"] == "runtime"}
    eq(sorted(rts), ["io.test.rt_base", "io.test.rt_extra", "io.test.runner"],
       "runtimes kept after game2 uninstall")
    eq(rts["io.test.rt_extra"]["dependents"], [], "rt_extra now unreferenced")
    eq(rts["io.test.rt_base"]["dependents"], ["io.test.game1"], "rt_base still required by game1")
    lib.gc("uninstall", {"app": "io.test.rt_base", "kind": "runtime"}, dev=img, ok="invalid")
    lib.fsck(img)

    # Removing the last app (game1) leaves all runtimes intact until removed explicitly.
    u1 = lib.gc("uninstall", {"app": "io.test.game1"}, dev=img)
    eq(u1, {"removed": True}, "uninstall game1 leaves runtimes")
    rts = {p["id"]: p for p in lib.gc("info", dev=img)["packages"] if p["kind"] == "runtime"}
    eq(sorted(rts), ["io.test.rt_base", "io.test.rt_extra", "io.test.runner"],
       "runtimes kept after game1 uninstall")
    eq({k: v["dependents"] for k, v in rts.items()},
       {"io.test.rt_base": [], "io.test.rt_extra": [], "io.test.runner": []},
       "all runtimes unreferenced")
    eq(json.loads(lib.cat(img, f"/{RUNTIMES}/io.test.rt_base/origin.json"))["repo"],
       "github.com/gizlet/rt-base", "rt_base origin preserved")
    eq(lib.gc("uninstall", {"app": "io.test.runner", "kind": "runtime"}, dev=img), {"removed": True})
    eq(lib.gc("uninstall", {"app": "io.test.rt_base", "kind": "runtime"}, dev=img), {"removed": True})
    eq(lib.gc("uninstall", {"app": "io.test.rt_extra"}, dev=img), {"removed": True})
    eq(lib.gc("uninstall", {"app": "io.test.rt_extra", "kind": "runtime"}, dev=img), {"removed": False})
    eq([p for p in lib.gc("info", dev=img)["packages"] if p["kind"] == "runtime"], [],
       "all runtimes removed explicitly")
    lib.fsck(img)

    # Unreferenced runtime can be installed & directly uninstalled by kind="runtime",
    # and interrupted runtime install recovers on next op.
    lib.gc("install", {"app": "io.test.rt_base", "src": p_base, "size": len(rt_base),
                       "sha256": sha(rt_base),
                       "origin": {"repo": "github.com/gizlet/rt-base", "repository_id": 101,
                                  "channel": "stable"}}, dev=img)
    put_file(img, "/device/store/pending.json",
             json.dumps({"id": "io.test.rt_base", "origin": {"repo": "github.com/gizlet/rt-new",
                         "repository_id": 999, "version": "1.0.0", "tag": "v1.0.0",
                         "sha256": "11" * 32, "channel": "dev"},
                         "before": "0.000000000", "runtime": True}).encode(), 0o600)
    lib.debugfs(img, [f"cd /{RUNTIMES}", "mkdir .install-stale", "mkdir .remove-stale"], write=True)
    lib.gc("install", {"app": "io.test.rt_extra", "src": p_extra, "size": len(rt_extra),
                       "sha256": sha(rt_extra)}, dev=img)
    eq(json.loads(lib.cat(img, f"/{RUNTIMES}/io.test.rt_base/origin.json"))["repo"],
       "github.com/gizlet/rt-new", "pending.json runtime recovery wrote origin.json")
    eq(lib.gc("uninstall", {"app": "io.test.rt_base", "kind": "runtime"}, dev=img), {"removed": True})
    eq(lib.gc("uninstall", {"app": "io.test.rt_extra"}, dev=img), {"removed": True})
    lib.fsck(img)


@skippable
def test_runtime_equivalence():
    img = base_image("rteq.img")
    pair = Pair("rteq", img)
    rt_origin = {"repo": "github.com/gizlet/rt-pair", "repository_id": 505, "channel": "stable"}
    rt_v1 = package("io.test.rtpair", "1.0.0",
                    files=[dict(name="runtime.sqfs", data=b"hsqs" + b"a" * 4096)],
                    schema=3, kind="runtime", rootfs="runtime.sqfs",
                    mount_names=["runtime.sqfs"], entry=None)
    p_rt1 = write_pkg("rtpair-1.gzl", rt_v1)
    pair.install(p_rt1, "io.test.rtpair", "1.0.0", rt_origin, kind="runtime")
    pair.compare()

    # Invalid runtime without rootfs rejected by both.
    rt_bad = package("io.test.rtbad", "1.0.0", files=[dict(name="x", data=b"x")],
                     schema=3, kind="runtime", entry=None)
    pair.install(write_pkg("rtbad.gzl", rt_bad), "io.test.rtbad", "1.0.0",
                 expect="invalid", kind="runtime")
    pair.compare()

    # Update runtime, then replace with local (drops origin.json).
    rt_v2 = package("io.test.rtpair", "1.1.0",
                    files=[dict(name="runtime.sqfs", data=b"hsqs" + b"b" * 4096)],
                    schema=3, kind="runtime", rootfs="runtime.sqfs",
                    mount_names=["runtime.sqfs"], entry=None)
    pair.install(write_pkg("rtpair-2.gzl", rt_v2), "io.test.rtpair", "1.1.0",
                 dict(rt_origin, channel="dev"), kind="runtime")
    pair.compare()

    # Install Schema 3 app depending on runtime, verify referenced runtime uninstall is refused by both,
    # then uninstall app. gizlet/os v0.7.2 still auto-GCs unreferenced runtimes on app uninstall, while
    # gizlet-card leaves them intact until explicitly uninstalled.
    app_pkg = package("io.test.rtconsumer", "1.0.0",
                      files=[dict(name="bin/run", data=b"#!/bin/sh\necho ok\n", mode=0o100755),
                             dict(name="game.sqfs", data=b"hsqs" + b"p" * 2048)],
                      schema=3, kind="app", entry="bin/run",
                      runner="github.com/gizlet/rt-pair", payload="game.sqfs",
                      args=["--fullscreen"], platform="portmaster")
    pair.install(write_pkg("rtconsumer.gzl", app_pkg), "io.test.rtconsumer", "1.0.0", ORIGIN)
    pair.compare()
    pair.uninstall("io.test.rtpair", kind="runtime", expect="invalid")
    rt_before = lib.ls_tree(img, RUNTIMES)
    check("io.test.rtpair" in rt_before, "runtime present before consumer uninstall")
    pair.uninstall("io.test.rtconsumer")
    eq(lib.ls_tree(img, RUNTIMES), rt_before, "uninstalling consumer leaves runtime intact")
    pair.compare(skip={f"{RUNTIMES}/{rel}" for rel in rt_before})
    eq(lib.gc("uninstall", {"app": "io.test.rtpair", "kind": "runtime"}, dev=img), {"removed": True})
    pair.compare()
    return "runtime equivalence verified"


@skippable
def test_crash_runtime_install():
    need_ref()
    base = base_image("crrt.img", size=32 * MiB)
    rt1 = package("io.test.crrt", "1.0.0",
                  files=[dict(name="runtime.sqfs", data=b"hsqs" + b"1" * 9000)],
                  schema=3, kind="runtime", rootfs="runtime.sqfs", entry=None)
    p1 = write_pkg("crrt-1.gzl", rt1)
    rt_origin = {"repo": "github.com/gizlet/crrt", "repository_id": 606, "channel": "stable"}
    lib.gc("install", {"app": "io.test.crrt", "src": p1, "size": len(rt1), "sha256": sha(rt1),
                       "origin": rt_origin}, dev=base)
    rt2 = package("io.test.crrt", "2.0.0",
                  files=[dict(name="runtime.sqfs", data=b"hsqs" + b"2" * 7000)],
                  schema=3, kind="runtime", rootfs="runtime.sqfs", entry=None)
    p2 = write_pkg("crrt-2.gzl", rt2)
    n, counts = crash_run(base, ("install", {"app": "io.test.crrt", "src": p2, "size": len(rt2),
                                             "sha256": sha(rt2), "origin": dict(rt_origin, channel="dev")}),
                          "crrt")
    return f"{n} writes, cut before each: old {counts['old']}, new {counts['new']}"


@skippable
def test_crash_uninstall():
    need_ref()
    base = base_image("cu.img", size=32 * MiB)
    files = [dict(name="bin/run", data=b"#!/bin/sh\n1\n"), dict(name="a/b/c.txt", data=b"b" * 9000)]
    v1 = package("io.test.gone", "1.0.0", files=files)
    p1 = write_pkg("gone.gzl", v1)
    lib.gc("install", {"app": "io.test.gone", "src": p1, "size": len(v1), "sha256": sha(v1),
                       "origin": ORIGIN}, dev=base)
    n, counts = crash_run(base, ("uninstall", {"app": "io.test.gone"}), "cu", stale_origin=True)
    return (f"{n} writes, cut before each: old {counts['old']}, new {counts['new']}, "
            f"app gone with its origin left {counts.get('stale', 0)}")


# ---- Schema 4 split asset packages (.gzl + .gzla) ----

def asset_pack(app, name, mount="", files=None, meta=None, sums=None,
               extra_entries=(), eocd=None):
    """A .gzla companion asset archive with asset.json and CHECKSUMS."""
    fs = list(files if files is not None else [
        dict(name="data.bin", data=b"asset-data-" + name.encode() * 100, mode=0o100644),
    ])
    if meta is None:
        m = {"schema": 1, "id": app, "name": name}
        if mount:
            m["mount"] = mount
        meta_bytes = json.dumps(m).encode()
    else:
        meta_bytes = meta if isinstance(meta, bytes) else json.dumps(meta).encode()
    if meta_bytes is not None:
        fs.append(dict(name="asset.json", data=meta_bytes))
    if sums is None:
        sums = "".join(
            f"{sha(f.get('data', b''))}  "
            f"{f['name'] if isinstance(f['name'], str) else f['name'].decode(errors='replace')}\n"
            for f in fs if is_file(f)
        )
    if sums is not False:
        fs.append(dict(name="CHECKSUMS", data=sums if isinstance(sums, bytes) else sums.encode()))
    return zip_bytes(fs + list(extra_entries), eocd)


def split_code_pkg(app, version, assets_meta, files=None, entry="bin/run", **mfargs):
    """A Schema 4 code .gzl referencing assets_meta."""
    fs = list(files if files is not None else [
        dict(name="bin/", mode=0o040755),
        dict(name="bin/run", data=b"#!/bin/sh\necho " + version.encode() + b"\n", mode=0o100755),
    ])
    return package(app, version, files=fs, schema=4, kind="app", entry=entry,
                   assets=assets_meta, **mfargs)


def stat_inode(img, path):
    """Returns (inode_number, links_count, raw_stat_text) from debugfs stat."""
    out = lib.debugfs(img, [f'stat "{path}"'])
    m_ino = re.search(r"Inode:\s*(\d+)", out)
    m_links = re.search(r"Links:\s*(\d+)", out)
    check(m_ino and m_links, f"stat failed for {path}:\n{out}")
    return int(m_ino.group(1)), int(m_links.group(1)), out


def zip_member(data, name):
    import io
    import zipfile
    return zipfile.ZipFile(io.BytesIO(data)).read(name)


@test
def test_schema4_split_install_and_reuse():
    """Fresh Schema 4 install (.gzl + .gzla), zero-block hard-link reuse update,
    runner entry inside .gzla, inbox .gzla source, local reuse, and downgrade."""
    img = base_image("s4.img", size=64 * MiB)
    app = "io.test.sky"
    big_blob = bytes((i * 37 + 13) & 0xFF for i in range(400000))
    common_files = [
        dict(name="music/", mode=0o040755),
        dict(name="game.pak", data=big_blob, mode=0o100644),
        dict(name="music/theme.ogg", data=b"OggS" + b"m" * 20000, mode=0o100600),
        dict(name="tools/helper.sh", data=b"#!/bin/sh\necho hi\n", mode=0o100755),
        dict(name="unicode/你好.txt", data="素材".encode(), method=0),
    ]
    common_gzla = asset_pack(app, "common", "assets", files=common_files)
    p_common = write_pkg("sky-assets-common.gzla", common_gzla)

    root_files_v1 = [dict(name="shared.dat", data=b"root-v1" * 500)]
    root_gzla_v1 = asset_pack(app, "root-pack", "", files=root_files_v1)
    p_root_v1 = write_pkg("sky-assets-root-v1.gzla", root_gzla_v1)

    hd_files_v1 = [dict(name="textures/hero_4k.dds", data=b"DDS " + b"h" * 8000)]
    hd_gzla_v1 = asset_pack(app, "hd", "assets/hd", files=hd_files_v1)
    p_hd_v1 = write_pkg("sky-assets-hd-v1.gzla", hd_gzla_v1)

    mf_assets_v1 = [
        {"name": "common", "mount": "assets", "size": len(common_gzla), "sha256": sha(common_gzla)},
        {"name": "hd", "mount": "assets/hd", "size": len(hd_gzla_v1), "sha256": sha(hd_gzla_v1)},
        {"name": "root-pack", "size": len(root_gzla_v1), "sha256": sha(root_gzla_v1)},
    ]
    code_v1 = split_code_pkg(app, "1.0.0", mf_assets_v1, platform="native")
    p_code_v1 = write_pkg("sky-1.0.0.gzl", code_v1)

    origin_v1 = {"repo": "gizlet.io/alice/sky", "repository_id": 1001, "channel": "stable"}
    req_v1 = {
        "app": app, "src": p_code_v1, "size": len(code_v1), "sha256": sha(code_v1),
        "origin": origin_v1, "favorite": True,
        "assets": [
            {"name": "common", "mount": "assets", "size": len(common_gzla),
             "sha256": sha(common_gzla).upper(), "src": p_common},
            {"name": "hd", "mount": "assets/hd", "size": len(hd_gzla_v1),
             "sha256": sha(hd_gzla_v1), "src": p_hd_v1},
            {"name": "root-pack", "size": len(root_gzla_v1),
             "sha256": sha(root_gzla_v1), "src": p_root_v1},
        ],
    }
    r1 = lib.gc("install", req_v1, dev=img)
    eq((r1["id"], r1["version"], r1["replaced"], r1["starred"]), (app, "1.0.0", None, True))
    lib.fsck(img)

    # Verify installed layout: mounted files present (including nested assets + assets/hd and root ""),
    # no asset.json/CHECKSUMS in mount dirs, .gizlet/assets/<name>.CHECKSUMS archived with mode 0644.
    tree = lib.ls_tree(img, f"{APPS}/{app}")
    check("assets/game.pak" in tree, "mounted game.pak")
    check("assets/music/theme.ogg" in tree, "mounted music/theme.ogg")
    check("assets/tools/helper.sh" in tree, "mounted executable")
    check("assets/unicode/你好.txt" in tree, "mounted unicode")
    check("assets/hd/textures/hero_4k.dds" in tree, "nested mount assets/hd")
    check("shared.dat" in tree, "root-mounted file")
    check("assets/asset.json" not in tree and "assets/CHECKSUMS" not in tree,
          "no asset.json or CHECKSUMS in mount dir")
    check("assets/hd/asset.json" not in tree and "assets/hd/CHECKSUMS" not in tree,
          "no asset.json or CHECKSUMS in nested mount dir")
    check("asset.json" not in tree, "no asset.json in app root")
    eq(oct(tree["assets/tools/helper.sh"][0]), oct(0o100755), "asset exec mode")
    eq(oct(tree["assets/music/theme.ogg"][0]), oct(0o100644), "asset non-exec mode")
    eq(oct(tree[".gizlet/assets/common.CHECKSUMS"][0]), oct(0o100644), "archived CHECKSUMS mode")
    eq(oct(tree[".gizlet/assets/hd.CHECKSUMS"][0]), oct(0o100644), "nested hd CHECKSUMS mode")
    eq(oct(tree[".gizlet/assets/root-pack.CHECKSUMS"][0]), oct(0o100644), "root CHECKSUMS mode")
    eq(lib.cat(img, f"/{APPS}/{app}/.gizlet/assets/common.CHECKSUMS"),
       zip_member(common_gzla, "CHECKSUMS"), "common.CHECKSUMS verbatim")
    eq(lib.cat(img, f"/{APPS}/{app}/CHECKSUMS"),
       zip_member(code_v1, "CHECKSUMS"), "root CHECKSUMS is code package's")
    eq(lib.cat(img, f"/{APPS}/{app}/assets/game.pak"), big_blob, "game.pak bytes")
    eq(lib.cat(img, f"/{APPS}/{app}/assets/hd/textures/hero_4k.dds"), b"DDS " + b"h" * 8000, "hd bytes")

    # Verify origins.json & info output.
    origins = json.loads(lib.cat(img, "/device/store/origins.json"))
    eq(origins[app]["assets"], [
        {"name": "common", "mount": "assets", "size": len(common_gzla), "sha256": sha(common_gzla)},
        {"name": "hd", "mount": "assets/hd", "size": len(hd_gzla_v1), "sha256": sha(hd_gzla_v1)},
        {"name": "root-pack", "mount": "", "size": len(root_gzla_v1), "sha256": sha(root_gzla_v1)},
    ], "origins.json assets")
    info1 = lib.gc("info", dev=img)
    pinfo = [p for p in info1["packages"] if p["id"] == app][0]
    eq(pinfo["manifest"]["schema"], 4, "info schema 4")
    eq(pinfo["installed_assets"], ["common", "hd", "root-pack"], "info installed_assets")
    eq(pinfo["bytes"], r1["bytes"], "info bytes matches install result")
    eq(info1["origins"][app]["assets"], origins[app]["assets"], "info origins assets")

    # Record inode numbers and link counts of common + nested hd asset files before reuse update.
    inodes_before = {}
    for rel in ("assets/game.pak", "assets/music/theme.ogg", "assets/tools/helper.sh",
                "assets/unicode/你好.txt", "assets/hd/textures/hero_4k.dds"):
        ino_num, links, _ = stat_inode(img, f"/{APPS}/{app}/{rel}")
        eq(links, 1, f"{rel} links before")
        inodes_before[rel] = ino_num

    # Update to v1.1.0 in serve mode: reuse `common` & nested `hd` (no src/inbox!), replace `root-pack`.
    root_files_v2 = [dict(name="shared_v2.dat", data=b"root-v2" * 600)]
    root_gzla_v2 = asset_pack(app, "root-pack", "", files=root_files_v2)
    p_root_v2 = write_pkg("sky-assets-root-v2.gzla", root_gzla_v2)
    mf_assets_v2 = [
        {"name": "common", "mount": "assets", "size": len(common_gzla), "sha256": sha(common_gzla)},
        {"name": "hd", "mount": "assets/hd", "size": len(hd_gzla_v1), "sha256": sha(hd_gzla_v1)},
        {"name": "root-pack", "mount": "", "size": len(root_gzla_v2), "sha256": sha(root_gzla_v2)},
    ]
    code_v2 = split_code_pkg(app, "1.1.0", mf_assets_v2, platform="native")
    p_code_v2 = write_pkg("sky-1.1.0.gzl", code_v2)

    s = lib.Serve(img)
    r2, progress = s.request("install", app=app, src=p_code_v2, size=len(code_v2),
                             sha256=sha(code_v2), origin=dict(origin_v1, channel="dev"),
                             assets=[
                                 {"name": "common", "mount": "assets", "size": len(common_gzla),
                                  "sha256": sha(common_gzla), "reuse": True},
                                 {"name": "hd", "mount": "assets/hd", "size": len(hd_gzla_v1),
                                  "sha256": sha(hd_gzla_v1), "reuse": True},
                                 {"name": "root-pack", "mount": "", "size": len(root_gzla_v2),
                                  "sha256": sha(root_gzla_v2), "src": p_root_v2},
                             ])
    eq(s.finish(), 0, "serve exit")
    eq((r2["id"], r2["version"], r2["replaced"]), (app, "1.1.0", "1.0.0"))
    check(progress and all(p["done"] <= p["total"] for p in progress), "progress done <= total")
    check(all(b["done"] >= a["done"] for a, b in zip(progress, progress[1:])), "progress monotonic")
    lib.fsck(img)

    # Every reused asset file MUST have the EXACT same inode number and Links == 1!
    for rel, old_ino in inodes_before.items():
        new_ino, links, _ = stat_inode(img, f"/{APPS}/{app}/{rel}")
        eq(new_ino, old_ino, f"{rel} reused exact inode (zero block rewrite)")
        eq(links, 1, f"{rel} links == 1 after .old removed")
    eq(lib.cat(img, f"/{APPS}/{app}/assets/game.pak"), big_blob, "reused content intact")
    tree2 = lib.ls_tree(img, f"{APPS}/{app}")
    check("shared_v2.dat" in tree2 and "shared.dat" not in tree2, "root-pack replaced")
    origins2 = json.loads(lib.cat(img, "/device/store/origins.json"))
    eq(origins2[app]["version"], "1.1.0")
    eq(origins2[app]["assets"][2]["sha256"], sha(root_gzla_v2))

    # Update to v1.2.0: install .gzla from device/inbox/ AND test runner entry inside mounted .gzla.
    script_gzla = asset_pack(app, "scripts", "scripts", files=[
        dict(name="main.lua", data=b"print('hello from gzla')\n", mode=0o100644),
    ])
    inbox_gzla_name = f"{app}-assets-scripts.gzla"
    lib.debugfs(img, ["mkdir /device/inbox"], write=True)
    put_file(img, f"/device/inbox/{inbox_gzla_name}", script_gzla, 0o600)
    mf_assets_v3 = [
        {"name": "common", "mount": "assets", "size": len(common_gzla), "sha256": sha(common_gzla)},
        {"name": "scripts", "mount": "scripts", "size": len(script_gzla), "sha256": sha(script_gzla)},
    ]
    code_v3 = split_code_pkg(app, "1.2.0", mf_assets_v3, files=[dict(name="readme.txt", data=b"hi")],
                             entry="scripts/main.lua", runner="io.test.lua_runner")
    p_code_v3 = write_pkg("sky-1.2.0.gzl", code_v3)
    r3 = lib.gc("install", {
        "app": app, "src": p_code_v3, "size": len(code_v3), "sha256": sha(code_v3),
        "origin": origin_v1,
        "assets": [
            {"name": "common", "mount": "assets", "size": len(common_gzla),
             "sha256": sha(common_gzla), "reuse": True},
            {"name": "scripts", "mount": "scripts", "size": len(script_gzla),
             "sha256": sha(script_gzla), "inbox": inbox_gzla_name},
        ],
    }, dev=img)
    eq((r3["version"], r3["replaced"]), ("1.2.0", "1.1.0"))
    lib.fsck(img)
    # Runner entry unpacked from .gzla got executable mode 0755; inbox .gzla stays in inbox.
    eq(oct(lib.ls_tree(img, f"{APPS}/{app}")["scripts/main.lua"][0]), oct(0o100755), "runner entry exec")
    eq(lib.cat(img, f"/device/inbox/{inbox_gzla_name}"), script_gzla, "inbox .gzla stays")
    # Reused common STILL has the original inode from v1.0.0!
    eq(stat_inode(img, f"/{APPS}/{app}/assets/game.pak")[:2], (inodes_before["assets/game.pak"], 1))

    # Local install (origin: null) -> reuse: true update still works via manifest.json.
    code_v4 = split_code_pkg(app, "1.3.0", [mf_assets_v3[0]], platform="native")
    p_code_v4 = write_pkg("sky-1.3.0.gzl", code_v4)
    lib.gc("install", {
        "app": app, "src": p_code_v4, "size": len(code_v4), "sha256": sha(code_v4),
        "origin": None,
        "assets": [{"name": "common", "mount": "assets", "size": len(common_gzla),
                    "sha256": sha(common_gzla), "reuse": True}],
    }, dev=img)
    check(app not in json.loads(lib.cat(img, "/device/store/origins.json")), "local drops origin")
    eq(stat_inode(img, f"/{APPS}/{app}/assets/game.pak")[:2], (inodes_before["assets/game.pak"], 1))

    # Replace Schema 4 with Schema 3 single-package: origins.json omits "assets".
    single_v5 = package(app, "2.0.0", schema=3, kind="app")
    p_single_v5 = write_pkg("sky-2.0.0.gzl", single_v5)
    lib.gc("install", {"app": app, "src": p_single_v5, "size": len(single_v5),
                       "sha256": sha(single_v5), "origin": origin_v1}, dev=img)
    origins5 = json.loads(lib.cat(img, "/device/store/origins.json"))
    check("assets" not in origins5[app], "single-package origin omits assets")

    # Re-install Schema 4 and uninstall cleanly.
    lib.gc("install", req_v1, dev=img)
    eq(lib.gc("uninstall", {"app": app}, dev=img), {"removed": True})
    eq(lib.ls_tree(img, APPS), {}, "apps clean after uninstall")
    lib.fsck(img)

    # Zero-block-rewrite space proof: on a tight 12 MiB card with a 5 MiB asset,
    # a non-reuse update fails with no_space, while reuse: true succeeds with zero new data blocks!
    tight = base_image("s4tight.img", size=12 * MiB)
    import random
    rnd = random.Random(42)
    five_mb = bytes(rnd.getrandbits(8) for _ in range(5 * MiB))
    big_gzla = asset_pack(app, "common", "assets", files=[dict(name="huge.pak", data=five_mb, method=0)])
    p_big_gzla = write_pkg("tight-common.gzla", big_gzla)
    t_mf = [{"name": "common", "mount": "assets", "size": len(big_gzla), "sha256": sha(big_gzla)}]
    t_v1 = split_code_pkg(app, "1.0.0", t_mf)
    t_v2 = split_code_pkg(app, "1.1.0", t_mf)
    pt1, pt2 = write_pkg("tight-1.gzl", t_v1), write_pkg("tight-2.gzl", t_v2)
    lib.gc("install", {"app": app, "src": pt1, "size": len(t_v1), "sha256": sha(t_v1),
                       "origin": origin_v1,
                       "assets": [{"name": "common", "mount": "assets", "size": len(big_gzla),
                                   "sha256": sha(big_gzla), "src": p_big_gzla}]}, dev=tight)
    big_ino, _, _ = stat_inode(tight, f"/{APPS}/{app}/assets/huge.pak")
    # Non-reuse update needs another 5 MiB -> no_space.
    lib.gc("install", {"app": app, "src": pt2, "size": len(t_v2), "sha256": sha(t_v2),
                       "origin": origin_v1,
                       "assets": [{"name": "common", "mount": "assets", "size": len(big_gzla),
                                   "sha256": sha(big_gzla), "src": p_big_gzla}]}, dev=tight, ok="no_space")
    # Reuse update needs 0 data blocks for huge.pak -> succeeds!
    r_tight = lib.gc("install", {"app": app, "src": pt2, "size": len(t_v2), "sha256": sha(t_v2),
                                 "origin": origin_v1,
                                 "assets": [{"name": "common", "mount": "assets", "size": len(big_gzla),
                                             "sha256": sha(big_gzla), "reuse": True}]}, dev=tight)
    eq(r_tight["version"], "1.1.0")
    eq(stat_inode(tight, f"/{APPS}/{app}/assets/huge.pak")[:2], (big_ino, 1), "5 MiB file hard-linked")
    lib.fsck(tight)


@test
def test_schema4_reuse_invalid_and_fallback():
    """Tampering a single on-card asset file causes reuse: true to return reuse_invalid
    without touching the card; providing a fallback src/inbox recovers cleanly."""
    img = base_image("s4ri.img", size=48 * MiB)
    app = "io.test.tamper"
    gzla = asset_pack(app, "common", "assets", files=[
        dict(name="level1.dat", data=b"L1" * 4096),
        dict(name="sub/tex.png", data=b"PNG" * 2048),
    ])
    p_gzla = write_pkg("tamper-common.gzla", gzla)
    mf_assets = [{"name": "common", "mount": "assets", "size": len(gzla), "sha256": sha(gzla)}]
    v1 = split_code_pkg(app, "1.0.0", mf_assets)
    p_v1 = write_pkg("tamper-1.0.0.gzl", v1)
    v2 = split_code_pkg(app, "1.1.0", mf_assets)
    p_v2 = write_pkg("tamper-1.1.0.gzl", v2)

    # Reuse on an app that is not installed yet -> reuse_invalid, zero writes.
    before = lib.sha256_file(img)
    lib.gc("install", {
        "app": app, "src": p_v2, "size": len(v2), "sha256": sha(v2), "origin": ORIGIN,
        "assets": [{"name": "common", "mount": "assets", "size": len(gzla),
                    "sha256": sha(gzla), "reuse": True}],
    }, dev=img, ok="reuse_invalid")
    eq(lib.sha256_file(img), before, "not-installed reuse_invalid wrote nothing")

    # Install v1 cleanly.
    lib.gc("install", {
        "app": app, "src": p_v1, "size": len(v1), "sha256": sha(v1), "origin": ORIGIN,
        "assets": [{"name": "common", "mount": "assets", "size": len(gzla),
                    "sha256": sha(gzla), "src": p_gzla}],
    }, dev=img)
    lib.fsck(img)

    # 1. Tamper a single byte in assets/sub/tex.png -> reuse_invalid, card untouched.
    tampered = bytearray(b"PNG" * 2048)
    tampered[100] ^= 0x01
    lib.debugfs(img, [f"rm /{APPS}/{app}/assets/sub/tex.png"], write=True)
    put_file(img, f"/{APPS}/{app}/assets/sub/tex.png", bytes(tampered), 0o644)
    before = lib.sha256_file(img)
    lib.gc("install", {
        "app": app, "src": p_v2, "size": len(v2), "sha256": sha(v2), "origin": ORIGIN,
        "assets": [{"name": "common", "mount": "assets", "size": len(gzla),
                    "sha256": sha(gzla), "reuse": True}],
    }, dev=img, ok="reuse_invalid")
    eq(lib.sha256_file(img), before, "tampered asset reuse_invalid wrote nothing")

    # 2. Providing fallback src with reuse: true repairs from src and succeeds!
    r = lib.gc("install", {
        "app": app, "src": p_v2, "size": len(v2), "sha256": sha(v2), "origin": ORIGIN,
        "assets": [{"name": "common", "mount": "assets", "size": len(gzla),
                    "sha256": sha(gzla), "reuse": True, "src": p_gzla}],
    }, dev=img)
    eq((r["version"], r["replaced"]), ("1.1.0", "1.0.0"))
    eq(lib.cat(img, f"/{APPS}/{app}/assets/sub/tex.png"), b"PNG" * 2048, "fallback repaired file")
    lib.fsck(img)

    # 3. Mismatched origins.json asset sha256 -> reuse_invalid.
    orig = json.loads(lib.cat(img, "/device/store/origins.json"))
    orig_saved = json.dumps(orig, indent=2).encode()
    orig[app]["assets"][0]["sha256"] = "0" * 64
    lib.debugfs(img, ["rm /device/store/origins.json"], write=True)
    put_file(img, "/device/store/origins.json", json.dumps(orig, indent=2).encode(), 0o600)
    before = lib.sha256_file(img)
    lib.gc("install", {
        "app": app, "src": p_v2, "size": len(v2), "sha256": sha(v2), "origin": ORIGIN,
        "assets": [{"name": "common", "mount": "assets", "size": len(gzla),
                    "sha256": sha(gzla), "reuse": True}],
    }, dev=img, ok="reuse_invalid")
    eq(lib.sha256_file(img), before, "origin mismatch reuse_invalid wrote nothing")
    lib.debugfs(img, ["rm /device/store/origins.json"], write=True)
    put_file(img, "/device/store/origins.json", orig_saved, 0o600)

    # 4. Deleted asset file -> reuse_invalid.
    lib.debugfs(img, [f"rm /{APPS}/{app}/assets/level1.dat"], write=True)
    before = lib.sha256_file(img)
    lib.gc("install", {
        "app": app, "src": p_v2, "size": len(v2), "sha256": sha(v2), "origin": ORIGIN,
        "assets": [{"name": "common", "mount": "assets", "size": len(gzla),
                    "sha256": sha(gzla), "reuse": True}],
    }, dev=img, ok="reuse_invalid")
    eq(lib.sha256_file(img), before, "missing asset file reuse_invalid wrote nothing")

    # 5. Symlink replacing asset file -> reuse_invalid.
    lib.debugfs(img, [f"symlink /{APPS}/{app}/assets/level1.dat /device/info.json"], write=True)
    lib.gc("install", {
        "app": app, "src": p_v2, "size": len(v2), "sha256": sha(v2), "origin": ORIGIN,
        "assets": [{"name": "common", "mount": "assets", "size": len(gzla),
                    "sha256": sha(gzla), "reuse": True}],
    }, dev=img, ok="reuse_invalid")

    # 6. Missing .gizlet/assets/common.CHECKSUMS -> reuse_invalid.
    lib.debugfs(img, [f"rm /{APPS}/{app}/.gizlet/assets/common.CHECKSUMS"], write=True)
    lib.gc("install", {
        "app": app, "src": p_v2, "size": len(v2), "sha256": sha(v2), "origin": ORIGIN,
        "assets": [{"name": "common", "mount": "assets", "size": len(gzla),
                    "sha256": sha(gzla), "reuse": True}],
    }, dev=img, ok="reuse_invalid")
    lib.fsck(img)


@test
def test_schema4_rejections():
    """Path collisions, sha256 mismatches, forbidden asset.json fields, .gizlet/
    injection, runtime/service/limit violations: all atomically rejected."""
    img = base_image("s4rj.img", size=48 * MiB)
    app = "io.test.rej"

    # Install a healthy baseline v1 app so we prove every rejection leaves it intact.
    base_gzla = asset_pack(app, "common", "assets", files=[dict(name="ok.bin", data=b"good")])
    p_base_gzla = write_pkg("rej-base.gzla", base_gzla)
    base_mf_assets = [{"name": "common", "mount": "assets", "size": len(base_gzla), "sha256": sha(base_gzla)}]
    base_code = split_code_pkg(app, "1.0.0", base_mf_assets)
    p_base_code = write_pkg("rej-base.gzl", base_code)
    lib.gc("install", {
        "app": app, "src": p_base_code, "size": len(base_code), "sha256": sha(base_code),
        "origin": ORIGIN,
        "assets": [{"name": "common", "mount": "assets", "size": len(base_gzla),
                    "sha256": sha(base_gzla), "src": p_base_gzla}],
    }, dev=img)
    before = lib.sha256_file(img)

    def reject(label, code_bytes, asset_specs, expect="invalid"):
        pc = write_pkg("rj-code.gzl", code_bytes)
        req_assets = []
        for idx, sp in enumerate(asset_specs):
            ra = dict(sp)
            if "bytes" in ra:
                raw = ra.pop("bytes")
                pa = write_pkg(f"rj-a{idx}.gzla", raw)
                ra.setdefault("src", pa)
                ra.setdefault("size", len(raw))
                ra.setdefault("sha256", sha(raw))
            req_assets.append(ra)
        args = {"app": app, "src": pc, "size": len(code_bytes), "sha256": sha(code_bytes)}
        if asset_specs is not None:
            args["assets"] = req_assets
        lib.gc("install", args, dev=img, ok=expect)
        eq(lib.sha256_file(img), before, f"{label}: card modified on rejection")

    # 1. Exact and case-insensitive path collision between code .gzl and .gzla.
    col_gzla = asset_pack(app, "common", "assets", files=[dict(name="dup.bin", data=b"a")])
    col_mf = [{"name": "common", "mount": "assets", "size": len(col_gzla), "sha256": sha(col_gzla)}]
    col_code = split_code_pkg(app, "2.0.0", col_mf, files=[
        dict(name="bin/run", data=b"r", mode=0o100755),
        dict(name="assets/dup.bin", data=b"b"),
    ])
    reject("exact code-asset collision", col_code, [{"name": "common", "mount": "assets", "bytes": col_gzla}])

    col_case_code = split_code_pkg(app, "2.0.0", col_mf, files=[
        dict(name="bin/run", data=b"r", mode=0o100755),
        dict(name="Assets/DUP.bin", data=b"b"),
    ])
    reject("case code-asset collision", col_case_code, [{"name": "common", "mount": "assets", "bytes": col_gzla}])

    # File vs directory collision between code and asset.
    col_dir_code = split_code_pkg(app, "2.0.0", col_mf, files=[
        dict(name="bin/run", data=b"r", mode=0o100755),
        dict(name="assets", data=b"i am a file"),
    ])
    reject("file-vs-mount-dir collision", col_dir_code, [{"name": "common", "mount": "assets", "bytes": col_gzla}])

    # Collision between two .gzla packs.
    g1 = asset_pack(app, "p1", "assets", files=[dict(name="same.pak", data=b"1")])
    g2 = asset_pack(app, "p2", "assets", files=[dict(name="SAME.pak", data=b"2")])
    c12 = split_code_pkg(app, "2.0.0", [
        {"name": "p1", "mount": "assets", "size": len(g1), "sha256": sha(g1)},
        {"name": "p2", "mount": "assets", "size": len(g2), "sha256": sha(g2)},
    ])
    reject("asset-asset collision", c12, [
        {"name": "p1", "mount": "assets", "bytes": g1},
        {"name": "p2", "mount": "assets", "bytes": g2},
    ])

    # 2. sha256 & size mismatches (host file vs request, and request vs manifest).
    reject("gzla host sha256 mismatch", base_code, [
        {"name": "common", "mount": "assets", "src": p_base_gzla,
         "size": len(base_gzla), "sha256": "0" * 64},
    ], expect="checksum")
    other_gzla = asset_pack(app, "common", "assets", files=[dict(name="other.bin", data=b"diff")])
    reject("request vs manifest sha256 mismatch", base_code, [
        {"name": "common", "mount": "assets", "bytes": other_gzla},
    ], expect="checksum")

    # Order / name / mount mismatch between request and manifest.
    g_a = asset_pack(app, "a", "a", files=[dict(name="x", data=b"1")])
    g_b = asset_pack(app, "b", "b", files=[dict(name="y", data=b"2")])
    c_ab = split_code_pkg(app, "2.0.0", [
        {"name": "a", "mount": "a", "size": len(g_a), "sha256": sha(g_a)},
        {"name": "b", "mount": "b", "size": len(g_b), "sha256": sha(g_b)},
    ])
    reject("wrong asset order", c_ab, [
        {"name": "b", "mount": "b", "bytes": g_b},
        {"name": "a", "mount": "a", "bytes": g_a},
    ])
    reject("wrong mount", base_code, [
        {"name": "common", "mount": "other", "src": p_base_gzla,
         "size": len(base_gzla), "sha256": sha(base_gzla)},
    ])

    # 3. Forbidden fields in asset.json (version, target, tier), bad schema/id/name/mount.
    for bad_key in ("version", "target", "tier"):
        bad_meta = {"schema": 1, "id": app, "name": "common", "mount": "assets", bad_key: "x"}
        bg = asset_pack(app, "common", "assets", meta=bad_meta)
        bc = split_code_pkg(app, "2.0.0", [{"name": "common", "mount": "assets", "size": len(bg), "sha256": sha(bg)}])
        reject(f"asset.json with {bad_key}", bc, [{"name": "common", "mount": "assets", "bytes": bg}])

    for label, bm in (
        ("asset.json wrong schema", {"schema": 2, "id": app, "name": "common", "mount": "assets"}),
        ("asset.json wrong id", {"schema": 1, "id": "io.test.other", "name": "common", "mount": "assets"}),
        ("asset.json wrong name", {"schema": 1, "id": app, "name": "other", "mount": "assets"}),
        ("asset.json wrong mount", {"schema": 1, "id": app, "name": "common", "mount": "other"}),
    ):
        bg = asset_pack(app, "common", "assets", meta=bm)
        bc = split_code_pkg(app, "2.0.0", [{"name": "common", "mount": "assets", "size": len(bg), "sha256": sha(bg)}])
        reject(label, bc, [{"name": "common", "mount": "assets", "bytes": bg}])

    # 4. Forbidden entries in .gzla (manifest.json, .gizlet/, setuid, symlink, Unicode Path) and .gizlet/ in code .gzl.
    for label, bad_files in (
        ("manifest.json at root of gzla", [dict(name="manifest.json", data=b"{}")]),
        ("manifest.json nested in gzla", [dict(name="sub/Manifest.JSON", data=b"{}")]),
        (".gizlet/ in gzla", [dict(name=".gizlet/evil", data=b"x")]),
        ("symlink in gzla", [dict(name="ln", data=b"x", mode=0o120777)]),
        ("setuid in gzla", [dict(name="su", data=b"x", mode=0o104755)]),
        ("Unicode Path in gzla", [dict(name="up", data=b"x", extra=struct.pack("<HH", 0x7075, 1) + b"\x01")]),
    ):
        bg = asset_pack(app, "common", "assets", files=bad_files)
        bc = split_code_pkg(app, "2.0.0", [{"name": "common", "mount": "assets", "size": len(bg), "sha256": sha(bg)}])
        reject(label, bc, [{"name": "common", "mount": "assets", "bytes": bg}])

    giz_code = split_code_pkg(app, "2.0.0", base_mf_assets, files=[
        dict(name="bin/run", data=b"r", mode=0o100755),
        dict(name=".gizlet/x", data=b"x"),
    ])
    reject(".gizlet/ in schema 4 code .gzl", giz_code, [
        {"name": "common", "mount": "assets", "src": p_base_gzla,
         "size": len(base_gzla), "sha256": sha(base_gzla)},
    ])

    # 5. Schema/kind rules: runtime w/ schema 4, schema 3 w/ assets, schema 4 w/ empty assets, service w/ schema 4.
    rt_s4 = package(app, "2.0.0", files=[dict(name="r.sqfs", data=b"hsqs")],
                    schema=4, kind="runtime", rootfs="r.sqfs", entry=None, assets=base_mf_assets)
    reject("runtime with schema 4", rt_s4, [
        {"name": "common", "mount": "assets", "src": p_base_gzla, "size": len(base_gzla), "sha256": sha(base_gzla)},
    ])
    s3_with_assets = package(app, "2.0.0", schema=3, kind="app", assets=base_mf_assets)
    reject("schema 3 with manifest assets", s3_with_assets, [])
    s4_empty = package(app, "2.0.0", schema=4, kind="app", assets=[])
    reject("schema 4 with empty assets", s4_empty, [])
    s4_svc = package(app, "2.0.0", schema=4, kind="service", assets=base_mf_assets)
    reject("schema 4 service unsupported", s4_svc, [
        {"name": "common", "mount": "assets", "src": p_base_gzla, "size": len(base_gzla), "sha256": sha(base_gzla)},
    ], expect="unsupported")
    s3_plain = package(app, "2.0.0", schema=3, kind="app")
    reject("request assets on schema 3", s3_plain, [
        {"name": "common", "mount": "assets", "src": p_base_gzla, "size": len(base_gzla), "sha256": sha(base_gzla)},
    ])

    # 6. Native binary entry (no runner) and payload MUST be in code .gzl, never in .gzla.
    entry_in_gzla = asset_pack(app, "common", "bin", files=[dict(name="run", data=b"#!/bin/sh\n", mode=0o100755)])
    c_no_entry = split_code_pkg(app, "2.0.0", [
        {"name": "common", "mount": "bin", "size": len(entry_in_gzla), "sha256": sha(entry_in_gzla)},
    ], files=[dict(name="readme.txt", data=b"hi")], entry="bin/run")
    reject("native entry inside .gzla", c_no_entry, [{"name": "common", "mount": "bin", "bytes": entry_in_gzla}])

    pay_in_gzla = asset_pack(app, "common", "", files=[dict(name="game.sqfs", data=b"hsqs")])
    c_pay_in_gzla = split_code_pkg(app, "2.0.0", [
        {"name": "common", "size": len(pay_in_gzla), "sha256": sha(pay_in_gzla)},
    ], files=[dict(name="readme.txt", data=b"hi")], entry=None, runner="io.test.rt", payload="game.sqfs")
    reject("payload inside .gzla", c_pay_in_gzla, [{"name": "common", "bytes": pay_in_gzla}])

    # 7. Combined limits: > 20,000 entries and > 4 GiB unpacked.
    big_gzla = asset_pack(app, "common", "assets", files=[
        dict(name=f"f{i}", data=b"", method=0) for i in range(19997)
    ])
    c_many = split_code_pkg(app, "2.0.0", [
        {"name": "common", "mount": "assets", "size": len(big_gzla), "sha256": sha(big_gzla)},
    ], files=[dict(name="bin/run", data=b"r", mode=0o100755), dict(name="e1", data=b""), dict(name="e2", data=b"")])
    reject("combined entries > 20000", c_many, [{"name": "common", "mount": "assets", "bytes": big_gzla}])

    huge_gzla = asset_pack(app, "common", "assets", files=[
        dict(name="h1", data=b"", size=0x80000001, method=0),
        dict(name="h2", data=b"", size=0x80000001, method=0),
    ])
    c_huge = split_code_pkg(app, "2.0.0", [
        {"name": "common", "mount": "assets", "size": len(huge_gzla), "sha256": sha(huge_gzla)},
    ])
    reject("combined unpacked > 4 GiB", c_huge, [{"name": "common", "mount": "assets", "bytes": huge_gzla}])

    # 8. Malformed request assets[] arguments.
    good_a = {"name": "common", "mount": "assets", "size": len(base_gzla),
              "sha256": sha(base_gzla), "src": p_base_gzla}
    for bad_a in (
        dict(good_a, name="BadName"),
        dict(good_a, name=".dot"),
        dict(good_a, name="a" * 33),
        dict(good_a, mount="/abs"),
        dict(good_a, mount="assets/"),
        dict(good_a, mount="a/../b"),
        dict(good_a, mount=".gizlet"),
        dict(good_a, mount=".gizlet/sub"),
        dict(good_a, inbox="bad.gzl", src=None),
        dict(good_a, inbox="ok.gzla"),  # both src and inbox
        {"name": "common", "mount": "assets", "size": len(base_gzla), "sha256": sha(base_gzla)},  # no src/inbox/reuse
    ):
        a = {k: v for k, v in bad_a.items() if v is not None}
        lib.gc("install", {"app": app, "src": p_base_code, "size": len(base_code),
                           "sha256": sha(base_code), "assets": [a]}, dev=img, ok="invalid")
    # Duplicate asset name & > 8 assets.
    lib.gc("install", {"app": app, "src": p_base_code, "size": len(base_code),
                       "sha256": sha(base_code), "assets": [good_a, good_a]}, dev=img, ok="invalid")
    lib.gc("install", {"app": app, "src": p_base_code, "size": len(base_code),
                       "sha256": sha(base_code),
                       "assets": [dict(good_a, name=f"a{i}") for i in range(9)]}, dev=img, ok="invalid")
    eq(lib.sha256_file(img), before, "card completely unchanged after all rejections")
    lib.fsck(img)


@test
def test_crash_schema4_and_reuse():
    """Crash-anywhere test for Schema 4 fresh install AND hard-link reuse update:
    e2fsck -p repairs every cut without asking, e2fsck -fn is clean, and recovery
    leaves exactly the old or new state with intact inodes and Links == 1."""
    app = "io.test.cr4"
    probe_pkg = package("io.test.probe", "1.0.0", files=[dict(name="bin/run", data=b"#!/bin/sh\n")])
    p_probe = write_pkg("cr4-probe.gzl", probe_pkg)

    gzla = asset_pack(app, "common", "assets", files=[
        dict(name="pak.bin", data=b"P" * 16384),
        dict(name="sub/data.txt", data=b"D" * 5000),
    ])
    p_gzla = write_pkg("cr4-common.gzla", gzla)
    mf_assets = [{"name": "common", "mount": "assets", "size": len(gzla), "sha256": sha(gzla)}]
    v1 = split_code_pkg(app, "1.0.0", mf_assets, files=[
        dict(name="bin/run", data=b"#!/bin/sh\necho 1\n", mode=0o100755),
        dict(name="ver.txt", data=b"v1"),
    ])
    p_v1 = write_pkg("cr4-1.0.0.gzl", v1)
    v2 = split_code_pkg(app, "2.0.0", mf_assets, files=[
        dict(name="bin/run", data=b"#!/bin/sh\necho 2\n", mode=0o100755),
        dict(name="ver.txt", data=b"v2"),
    ])
    p_v2 = write_pkg("cr4-2.0.0.gzl", v2)

    def recover_and_snapshot(img):
        # Run a tiny probe install to invoke card-tool's own Library::recover + Store::recover.
        lib.gc("install", {"app": "io.test.probe", "src": p_probe, "size": len(probe_pkg),
                           "sha256": sha(probe_pkg)}, dev=img)
        lib.fsck(img)
        info = lib.gc("info", dev=img)
        pkgs = {p["id"]: p for p in info["packages"]}
        ver = pkgs[app]["manifest"]["version"] if app in pkgs else None
        orig = info["origins"].get(app)
        # Single debugfs call to check no leftover hidden dirs/pending.json, file contents, and Links == 1.
        d1, d2, d3 = lib.path("cr4-d1"), lib.path("cr4-d2"), lib.path("cr4-d3")
        cmds = [f'ls -p "/{APPS}"', 'ls -p "/device/store"']
        if ver is not None:
            for dp in (d1, d2, d3):
                if os.path.exists(dp):
                    os.remove(dp)
            cmds += [
                f'stat "/{APPS}/{app}/assets/pak.bin"',
                f'stat "/{APPS}/{app}/assets/sub/data.txt"',
                f'dump "/{APPS}/{app}/assets/pak.bin" {d1}',
                f'dump "/{APPS}/{app}/assets/sub/data.txt" {d2}',
                f'dump "/{APPS}/{app}/ver.txt" {d3}',
            ]
        out = lib.debugfs(img, cmds)
        for line in out.splitlines():
            m = re.match(r"^/(\d+)/(\d+)/(\d+)/(\d+)/(.*)/(\d*)/$", line)
            if not m or m.group(1) == "0":
                continue
            name = m.group(5)
            check(name != "pending.json", "recovery left pending.json")
            if name not in (".", ".."):
                check(not name.startswith("."), f"recovery left hidden entry: {name}")
        if ver is not None:
            links = [int(x) for x in re.findall(r"Links:\s*(\d+)", out)]
            eq(links, [1, 1], f"reused files have Links == 1 after recovery: {links}")
            eq(open(d1, "rb").read(), b"P" * 16384, "pak.bin intact")
            eq(open(d2, "rb").read(), b"D" * 5000, "data.txt intact")
            eq(open(d3, "rb").read(), b"v1" if ver == "1.0.0" else b"v2")
        return ver, orig

    def run_cuts(base_img, req_args, allowed_states, tag):
        step = int(os.environ.get("GC_TEST_CRASH_STEP", "1"))
        cut_img = lib.path(f"{tag}-cut.img")
        seen = {}
        n = 0
        while n < 2000:
            shutil.copyfile(base_img, cut_img)
            env = dict(os.environ, GIZLET_CARD_TEST_CRASH_AFTER=str(n))
            p = subprocess.run([lib.BIN, "--device", cut_img, "install", json.dumps(req_args)],
                               capture_output=True, env=env)
            if p.returncode == 0:
                return n, seen
            eq(p.returncode, 99, f"{tag} cut {n}: {p.stdout!r} {p.stderr!r}")
            rc, out = lib.fsck_preen(cut_img)
            check(rc in (0, 1), f"{tag} cut {n}: e2fsck -p exited {rc}:\n{out}")
            lib.fsck(cut_img)
            state = recover_and_snapshot(cut_img)
            matched = None
            for name, want in allowed_states.items():
                if state == want:
                    matched = name
                    break
            check(matched is not None, f"{tag} cut {n}: unexpected state {state!r}, want one of {allowed_states!r}")
            seen[matched] = seen.get(matched, 0) + 1
            n += step
        raise Failure(f"{tag}: never finished")

    # Part A: Fresh Schema 4 install cut before every write.
    base0 = base_image("cr4-fresh.img", size=32 * MiB)
    req_fresh = {
        "app": app, "src": p_v1, "size": len(v1), "sha256": sha(v1), "origin": ORIGIN,
        "assets": [{"name": "common", "mount": "assets", "size": len(gzla),
                    "sha256": sha(gzla), "src": p_gzla}],
    }
    full1 = lib.path("cr4-full1.img")
    shutil.copyfile(base0, full1)
    lib.gc("install", req_fresh, dev=full1)
    state_v1 = recover_and_snapshot(lib.path("cr4-s1.img") if shutil.copyfile(full1, lib.path("cr4-s1.img")) else full1)
    n1, seen1 = run_cuts(base0, req_fresh, {"absent": (None, None), "v1": state_v1}, "cr4-fresh")
    check(seen1.get("absent", 0) > 0 and seen1.get("v1", 0) > 0, f"fresh cuts: {seen1}")

    # Part B: Hard-link reuse update (v1 -> v2) cut before EVERY SINGLE write.
    req_reuse = {
        "app": app, "src": p_v2, "size": len(v2), "sha256": sha(v2),
        "origin": dict(ORIGIN, channel="dev"),
        "assets": [{"name": "common", "mount": "assets", "size": len(gzla),
                    "sha256": sha(gzla), "reuse": True}],
    }
    full2 = lib.path("cr4-full2.img")
    shutil.copyfile(full1, full2)
    lib.gc("install", req_reuse, dev=full2)
    state_v2 = recover_and_snapshot(lib.path("cr4-s2.img") if shutil.copyfile(full2, lib.path("cr4-s2.img")) else full2)
    n2, seen2 = run_cuts(full1, req_reuse, {"v1": state_v1, "v2": state_v2}, "cr4-reuse")
    check(seen2.get("v1", 0) > 0 and seen2.get("v2", 0) > 0, f"reuse cuts: {seen2}")
    return f"fresh {n1} writes {seen1}; reuse {n2} writes {seen2}"


# ---- Schema 5 asset slots, optional DLCs, asset_add and asset_remove ----

def schema5_code_pkg(app, version, assets_meta, files=None, entry="port.sh", **mfargs):
    """A Schema 5 code .gzl declaring asset slots."""
    fs = list(files if files is not None else [
        dict(name="port.sh", data=b"#!/bin/sh\necho " + version.encode() + b"\n", mode=0o100755),
    ])
    return package(app, version, files=fs, schema=5, kind="app", entry=entry,
                   assets=assets_meta, **mfargs)


@test
def test_schema5_install_and_info():
    """Schema 5 install: unhosted download=false dir & file slots, runner entry absent
    from .gzl, optional DLC omitted on install, info installed_assets, and reuse update."""
    img = base_image("s5.img", size=64 * MiB)

    # 1. pm-gta-sa style: download=false root dir + optional hosted DLC omitted at install.
    app = "io.gizlet.pm-gta-sa"
    zh_gzla = asset_pack(app, "zh-patch", "patches/zh", files=[
        dict(name="fonts/zh.ttf", data=b"TTF" + b"z" * 8000, mode=0o100644),
        dict(name="apply.sh", data=b"#!/bin/sh\necho zh\n", mode=0o100755),
    ])
    p_zh = write_pkg("gtasa-zh.gzla", zh_gzla)
    gtasa_slots = [
        {
            "name": "gamedata",
            "title": "GTA: San Andreas Data",
            "titles": {"zh-CN": "圣安地列斯游戏数据"},
            "kind": "dir",
            "mount": "",
            "download": False,
            "required": True,
            "detect": [{
                "dirs": ["gtasa", "gtasa_zh"],
                "files": ["libGTASA.so", "CINFO.BIN", "assets/Fonts/GTALICENSE-REGULAR.TTF"],
            }],
        },
        {
            "name": "zh-patch",
            "title": "Simplified Chinese UI Pack",
            "titles": {"zh-CN": "简体中文界面扩展包"},
            "kind": "dir",
            "mount": "patches/zh",
            "download": True,
            "required": False,
            "size": len(zh_gzla),
            "sha256": sha(zh_gzla),
        },
    ]
    gtasa_v1 = schema5_code_pkg(app, "0.1.0", gtasa_slots, runner="github.com/gizlet/runtime-pm",
                                platform="portmaster")
    p_gtasa_v1 = write_pkg("gtasa-0.1.0.gzl", gtasa_v1)
    origin_gtasa = {"repo": "github.com/gizlet/pm-gta-sa", "repository_id": 2001, "channel": "stable"}
    r = lib.gc("install", {
        "app": app, "src": p_gtasa_v1, "size": len(gtasa_v1), "sha256": sha(gtasa_v1),
        "origin": origin_gtasa,
    }, dev=img)
    eq((r["id"], r["version"], r["replaced"]), (app, "0.1.0", None))
    lib.fsck(img)

    info = lib.gc("info", dev=img)
    pinfo = [p for p in info["packages"] if p["id"] == app][0]
    eq(pinfo["manifest"]["schema"], 5)
    eq(pinfo["manifest"]["assets"], gtasa_slots)
    eq(pinfo["installed_assets"], [], "no hosted DLC installed yet")
    eq(pinfo["bytes"], r["bytes"])
    check("assets" not in info["origins"][app], "origins omits assets when none installed")

    # 2. ROM empty-shell style: kind="file", download=false, runner + entry ABSENT from .gzl!
    rom_app = "io.gizlet.s.castlevania-aria-of-sorrow"
    rom_slots = [{
        "name": "rom",
        "title": "GBA ROM",
        "titles": {"zh-CN": "GBA 游戏 ROM"},
        "kind": "file",
        "mount": "rom/castlevania-aria-of-sorrow.gba",
        "download": False,
        "required": True,
        "detect": [{
            "extensions": [".gba"],
            "checks": [
                {"offset": 160, "equals": "CASTLEVANIA2"},
                {"offset": 172, "equals": ["A2CE", "A2CJ", "A2CP"]},
            ],
        }],
    }]
    rom_pkg = schema5_code_pkg(rom_app, "1.0.0", rom_slots,
                               files=[dict(name="icon.png", data=b"\x89PNG\r\n\x1a\n")],
                               entry="rom/castlevania-aria-of-sorrow.gba",
                               runner="github.com/gizlet/runtime-rag",
                               args=["--core", "mgba"], platform="gba")
    p_rom = write_pkg("castlevania-1.0.0.gzl", rom_pkg)
    r_rom = lib.gc("install", {
        "app": rom_app, "src": p_rom, "size": len(rom_pkg), "sha256": sha(rom_pkg),
        "origin": {"repo": "gizlet.io/gizlet/castlevania-aria-of-sorrow", "channel": "stable"},
    }, dev=img)
    eq((r_rom["id"], r_rom["version"]), (rom_app, "1.0.0"))
    lib.fsck(img)
    info = lib.gc("info", dev=img)
    rom_info = [p for p in info["packages"] if p["id"] == rom_app][0]
    eq(rom_info["installed_assets"], [])
    check("rom/castlevania-aria-of-sorrow.gba" not in lib.ls_tree(img, f"{APPS}/{rom_app}"))

    # 3. download=false non-empty dir slot with runner entry strictly under mount/.
    dir_app = "io.gizlet.s.dir-shell"
    dir_slots = [{
        "name": "gamedata", "kind": "dir", "mount": "data", "download": False, "required": True,
    }]
    dir_pkg = schema5_code_pkg(dir_app, "1.0.0", dir_slots,
                               files=[dict(name="readme.txt", data=b"shell")],
                               entry="data/boot.sh", runner="github.com/gizlet/runtime-pm")
    p_dir = write_pkg("dir-shell-1.0.0.gzl", dir_pkg)
    lib.gc("install", {"app": dir_app, "src": p_dir, "size": len(dir_pkg), "sha256": sha(dir_pkg)},
           dev=img)
    lib.fsck(img)

    # 4. Mixed required hosted + optional hosted + unhosted, passed out of order,
    #    followed by reuse update keeping optional DLC, then update dropping optional DLC.
    mix_app = "io.gizlet.sky5"
    base_gzla = asset_pack(mix_app, "common", "assets", files=[
        dict(name="world.pak", data=b"W" * 32000),
    ])
    p_base = write_pkg("sky5-common.gzla", base_gzla)
    dlc_gzla = asset_pack(mix_app, "hd", "assets/hd", files=[
        dict(name="tex4k.dds", data=b"H" * 16000),
    ])
    p_dlc = write_pkg("sky5-hd.gzla", dlc_gzla)
    mix_slots = [
        {"name": "local-mods", "kind": "dir", "mount": "mods", "download": False, "required": False},
        {"name": "common", "kind": "dir", "mount": "assets", "download": True, "required": True,
         "size": len(base_gzla), "sha256": sha(base_gzla)},
        {"name": "hd", "kind": "dir", "mount": "assets/hd", "download": True, "required": False,
         "size": len(dlc_gzla), "sha256": sha(dlc_gzla)},
    ]
    mix_v1 = schema5_code_pkg(mix_app, "1.0.0", mix_slots)
    p_mix_v1 = write_pkg("sky5-1.0.0.gzl", mix_v1)
    mix_origin = {"repo": "gizlet.io/alice/sky5", "repository_id": 2002, "channel": "stable"}
    # Pass [hd, common] in reverse order of manifest.json!
    lib.gc("install", {
        "app": mix_app, "src": p_mix_v1, "size": len(mix_v1), "sha256": sha(mix_v1),
        "origin": mix_origin,
        "assets": [
            {"name": "hd", "mount": "assets/hd", "size": len(dlc_gzla),
             "sha256": sha(dlc_gzla), "src": p_dlc},
            {"name": "common", "mount": "assets", "size": len(base_gzla),
             "sha256": sha(base_gzla), "src": p_base},
        ],
    }, dev=img)
    lib.fsck(img)
    info = lib.gc("info", dev=img)
    mix_info = [p for p in info["packages"] if p["id"] == mix_app][0]
    eq(mix_info["installed_assets"], ["common", "hd"])
    # origins.json stores assets in manifest.json declaration order: [common, hd].
    eq([a["name"] for a in info["origins"][mix_app]["assets"]], ["common", "hd"])
    ino_common, _, _ = stat_inode(img, f"/{APPS}/{mix_app}/assets/world.pak")
    ino_hd, _, _ = stat_inode(img, f"/{APPS}/{mix_app}/assets/hd/tex4k.dds")

    # Update v1.1.0 reusing BOTH common and optional hd via hard-links.
    mix_v2 = schema5_code_pkg(mix_app, "1.1.0", mix_slots)
    p_mix_v2 = write_pkg("sky5-1.1.0.gzl", mix_v2)
    lib.gc("install", {
        "app": mix_app, "src": p_mix_v2, "size": len(mix_v2), "sha256": sha(mix_v2),
        "origin": mix_origin,
        "assets": [
            {"name": "common", "mount": "assets", "size": len(base_gzla),
             "sha256": sha(base_gzla), "reuse": True},
            {"name": "hd", "mount": "assets/hd", "size": len(dlc_gzla),
             "sha256": sha(dlc_gzla), "reuse": True},
        ],
    }, dev=img)
    lib.fsck(img)
    eq(stat_inode(img, f"/{APPS}/{mix_app}/assets/world.pak")[:2], (ino_common, 1))
    eq(stat_inode(img, f"/{APPS}/{mix_app}/assets/hd/tex4k.dds")[:2], (ino_hd, 1))

    # Update v1.2.0 omitting optional hd (keeping only required common via reuse).
    mix_v3 = schema5_code_pkg(mix_app, "1.2.0", mix_slots)
    p_mix_v3 = write_pkg("sky5-1.2.0.gzl", mix_v3)
    lib.gc("install", {
        "app": mix_app, "src": p_mix_v3, "size": len(mix_v3), "sha256": sha(mix_v3),
        "origin": mix_origin,
        "assets": [
            {"name": "common", "mount": "assets", "size": len(base_gzla),
             "sha256": sha(base_gzla), "reuse": True},
        ],
    }, dev=img)
    lib.fsck(img)
    info = lib.gc("info", dev=img)
    mix_info = [p for p in info["packages"] if p["id"] == mix_app][0]
    eq(mix_info["installed_assets"], ["common"])
    eq([a["name"] for a in info["origins"][mix_app]["assets"]], ["common"])
    check("assets/hd/tex4k.dds" not in lib.ls_tree(img, f"{APPS}/{mix_app}"))


@test
def test_schema5_asset_add_and_remove():
    """asset_add and asset_remove: serve + one-shot, app/id & src/path/inbox forms,
    replace/repair in place, empty parent dir cleanup, required refusal, origins sync,
    local app, service package, and safety rejections."""
    img = base_image("s5ops.img", size=64 * MiB)
    app = "io.gizlet.pm-gta-sa"

    base_gzla = asset_pack(app, "base", "base", files=[
        dict(name="core.bin", data=b"CORE" * 2048),
    ])
    p_base = write_pkg("s5ops-base.gzla", base_gzla)

    zh_gzla = asset_pack(app, "zh-patch", "patches/zh", files=[
        dict(name="sub/ui.dat", data=b"ZH-UI" * 4096, mode=0o100644),
        dict(name="sub/apply.sh", data=b"#!/bin/sh\necho ok\n", mode=0o100755),
        dict(name="unicode/中文.txt", data="简体中文".encode(), mode=0o100644),
    ])
    p_zh = write_pkg("s5ops-zh.gzla", zh_gzla)

    root_dlc = asset_pack(app, "hd-pack", "", files=[
        dict(name="hd/tex.dds", data=b"DDS" * 3000),
        dict(name="hd_flag.txt", data=b"enabled\n"),
    ])
    p_root_dlc = write_pkg("s5ops-hd.gzla", root_dlc)

    slots = [
        {"name": "gamedata", "kind": "dir", "mount": "gamedata", "download": False, "required": True},
        {"name": "base", "kind": "dir", "mount": "base", "download": True, "required": True,
         "size": len(base_gzla), "sha256": sha(base_gzla)},
        {"name": "zh-patch", "kind": "dir", "mount": "patches/zh", "download": True, "required": False,
         "size": len(zh_gzla), "sha256": sha(zh_gzla)},
        {"name": "hd-pack", "kind": "dir", "mount": "", "download": True, "required": False,
         "size": len(root_dlc), "sha256": sha(root_dlc)},
        {"name": "opt-local", "kind": "dir", "mount": "optlocal", "download": False, "required": False},
    ]
    code = schema5_code_pkg(app, "0.1.0", slots, runner="github.com/gizlet/runtime-pm")
    p_code = write_pkg("s5ops-code.gzl", code)
    origin = {"repo": "github.com/gizlet/pm-gta-sa", "repository_id": 3001, "channel": "stable"}

    lib.gc("install", {
        "app": app, "src": p_code, "size": len(code), "sha256": sha(code),
        "origin": origin,
        "assets": [{"name": "base", "mount": "base", "size": len(base_gzla),
                    "sha256": sha(base_gzla), "src": p_base}],
    }, dev=img)
    lib.fsck(img)
    info0 = lib.gc("info", dev=img)
    p0 = [p for p in info0["packages"] if p["id"] == app][0]
    eq(p0["installed_assets"], ["base"])
    bytes0 = p0["bytes"]

    # 1. asset_add via serve with "app" + "src", verifying progress events and exact bytes.
    s = lib.Serve(img)
    r_add, progress = s.request("asset_add", app=app, asset={
        "name": "zh-patch", "mount": "patches/zh", "size": len(zh_gzla),
        "sha256": sha(zh_gzla).upper(), "src": p_zh,
    })
    eq(s.finish(), 0, "serve exit")
    lib.fsck(img)
    eq((r_add["id"], r_add["name"], r_add["mount"], r_add["files"], r_add["replaced"]),
       (app, "zh-patch", "patches/zh", 4, False))
    check(progress and all(p["done"] <= p["total"] for p in progress), "progress done <= total")
    check(all(b["done"] >= a["done"] for a, b in zip(progress, progress[1:])), "progress monotonic")

    tree = lib.ls_tree(img, f"{APPS}/{app}")
    check("patches/zh/sub/ui.dat" in tree and "patches/zh/sub/apply.sh" in tree)
    check("patches/zh/unicode/中文.txt" in tree)
    check("patches/zh/asset.json" not in tree and "patches/zh/CHECKSUMS" not in tree)
    eq(oct(tree["patches/zh/sub/apply.sh"][0]), oct(0o100755))
    eq(oct(tree["patches/zh/sub/ui.dat"][0]), oct(0o100644))
    eq(oct(tree[".gizlet/assets/zh-patch.CHECKSUMS"][0]), oct(0o100644))
    eq(lib.cat(img, f"/{APPS}/{app}/.gizlet/assets/zh-patch.CHECKSUMS"),
       zip_member(zh_gzla, "CHECKSUMS"))

    info1 = lib.gc("info", dev=img)
    p1 = [p for p in info1["packages"] if p["id"] == app][0]
    eq(p1["installed_assets"], ["base", "zh-patch"])
    eq(p1["bytes"], bytes0 + r_add["bytes"], "info bytes delta matches asset_add bytes")
    eq([a["name"] for a in info1["origins"][app]["assets"]], ["base", "zh-patch"])

    # 2. asset_add using Section 07 literal JSON form ("id" + "path" inside "asset") for root-mounted hd-pack.
    r_hd = lib.gc("asset_add", {
        "id": app,
        "asset": {
            "name": "hd-pack", "mount": "", "size": len(root_dlc),
            "sha256": sha(root_dlc), "path": p_root_dlc,
        },
    }, dev=img)
    eq((r_hd["id"], r_hd["name"], r_hd["mount"], r_hd["files"], r_hd["replaced"]),
       (app, "hd-pack", "", 3, False))
    lib.fsck(img)
    info2 = lib.gc("info", dev=img)
    p2 = [p for p in info2["packages"] if p["id"] == app][0]
    eq(p2["installed_assets"], ["base", "hd-pack", "zh-patch"])
    eq([a["name"] for a in info2["origins"][app]["assets"]], ["base", "zh-patch", "hd-pack"],
       "origins assets ordered by manifest.json")

    # 3. Replace / repair zh-patch in place: intact file keeps inode, tampered file gets repaired!
    ino_intact, _, _ = stat_inode(img, f"/{APPS}/{app}/patches/zh/sub/apply.sh")
    lib.debugfs(img, [f"rm /{APPS}/{app}/patches/zh/sub/ui.dat"], write=True)
    put_file(img, f"/{APPS}/{app}/patches/zh/sub/ui.dat", b"CORRUPT", 0o644)
    r_rep = lib.gc("asset_add", {
        "app": app,
        "asset": {"name": "zh-patch", "mount": "patches/zh", "size": len(zh_gzla),
                  "sha256": sha(zh_gzla), "src": p_zh},
    }, dev=img)
    eq(r_rep["replaced"], True)
    lib.fsck(img)
    eq(stat_inode(img, f"/{APPS}/{app}/patches/zh/sub/apply.sh")[:2], (ino_intact, 1),
       "unchanged file reused in place")
    eq(lib.cat(img, f"/{APPS}/{app}/patches/zh/sub/ui.dat"), b"ZH-UI" * 4096,
       "tampered file repaired")

    # 4. Refuse asset_remove on required=true slots (both hosted and unhosted) -> asset_required.
    before = lib.sha256_file(img)
    lib.gc("asset_remove", {"app": app, "name": "base"}, dev=img, ok="asset_required")
    lib.gc("asset_remove", {"app": app, "name": "gamedata"}, dev=img, ok="asset_required")
    lib.gc("asset_remove", {"app": app, "name": "opt-local"}, dev=img, ok="invalid")
    eq(lib.sha256_file(img), before, "refused asset_remove wrote nothing")

    # 5. asset_remove on zh-patch (using Section 07 "id" form): prunes empty patches/zh and patches/,
    #    keeps .gizlet, <pkg_dir>, base, hd-pack, and code files intact.
    bytes_before_rm = lib.gc("info", dev=img)["packages"][0]["bytes"]
    r_rm = lib.gc("asset_remove", {"id": app, "name": "zh-patch"}, dev=img)
    eq((r_rm["id"], r_rm["name"], r_rm["removed"], r_rm["files"], r_rm["bytes"]),
       (app, "zh-patch", True, 4, r_add["bytes"]))
    lib.fsck(img)
    tree_after = lib.ls_tree(img, f"{APPS}/{app}")
    check("patches" not in tree_after and "patches/zh" not in tree_after,
          "empty parent directories pruned up to pkg_dir")
    check(".gizlet/assets/zh-patch.CHECKSUMS" not in tree_after)
    check(".gizlet" in tree_after and ".gizlet/assets" in tree_after, ".gizlet preserved")
    check("port.sh" in tree_after and "base/core.bin" in tree_after and "hd/tex.dds" in tree_after)
    info3 = lib.gc("info", dev=img)
    p3 = [p for p in info3["packages"] if p["id"] == app][0]
    eq(p3["installed_assets"], ["base", "hd-pack"])
    eq(p3["bytes"], bytes_before_rm - r_rm["bytes"])
    eq([a["name"] for a in info3["origins"][app]["assets"]], ["base", "hd-pack"])

    # Removing zh-patch again is a no-op returning removed: false and writing nothing.
    before = lib.sha256_file(img)
    eq(lib.gc("asset_remove", {"app": app, "name": "zh-patch"}, dev=img),
       {"id": app, "name": "zh-patch", "removed": False, "files": 0, "bytes": 0})
    eq(lib.sha256_file(img), before, "idempotent asset_remove wrote nothing")

    # 6. asset_add from device/inbox/ (.gzla stays in inbox).
    inbox_name = f"{app}-assets-zh-patch.gzla"
    lib.debugfs(img, ["mkdir /device/inbox"], write=True)
    put_file(img, f"/device/inbox/{inbox_name}", zh_gzla, 0o600)
    r_inb = lib.gc("asset_add", {
        "app": app,
        "asset": {"name": "zh-patch", "mount": "patches/zh", "size": len(zh_gzla),
                  "sha256": sha(zh_gzla), "inbox": inbox_name},
    }, dev=img)
    eq(r_inb["replaced"], False)
    eq(lib.cat(img, f"/device/inbox/{inbox_name}"), zh_gzla, "inbox gzla stays")
    lib.fsck(img)

    # 7. asset_remove on root-mounted hd-pack (mount=""): prunes hd/, keeps pkg_dir & code files.
    r_rm_hd = lib.gc("asset_remove", {"app": app, "name": "hd-pack"}, dev=img)
    eq((r_rm_hd["removed"], r_rm_hd["files"]), (True, 3))
    tree_hd = lib.ls_tree(img, f"{APPS}/{app}")
    check("hd" not in tree_hd and "hd_flag.txt" not in tree_hd)
    check("manifest.json" in tree_hd and "CHECKSUMS" in tree_hd and "port.sh" in tree_hd)
    check("patches/zh/sub/ui.dat" in tree_hd and "base/core.bin" in tree_hd)
    lib.fsck(img)

    # 8. Also works cleanly on a service package under device/packages/services/<id>/.
    svc = "io.gizlet.svc-opt"
    svc_dlc = asset_pack(svc, "models", "models", files=[dict(name="m.bin", data=b"M" * 4096)])
    p_svc_dlc = write_pkg("svc-models.gzla", svc_dlc)
    svc_mf = {
        "schema": 5, "kind": "service", "id": svc, "name": "Opt Service", "version": "1.0.0",
        "tier": "lite", "target": "aarch64-unknown-linux-gnu", "entry": "bin/svc",
        "assets": [{"name": "models", "kind": "dir", "mount": "models",
                    "download": True, "required": False,
                    "size": len(svc_dlc), "sha256": sha(svc_dlc)}],
    }
    svc_mf_b = json.dumps(svc_mf).encode()
    svc_sums = f"{sha(svc_mf_b)}  manifest.json\n{sha(b'svc')}  bin/svc\n".encode()
    lib.debugfs(img, [
        "mkdir /device/packages/services",
        f"mkdir /device/packages/services/{svc}",
        f"mkdir /device/packages/services/{svc}/bin",
    ], write=True)
    put_file(img, f"/device/packages/services/{svc}/manifest.json", svc_mf_b, 0o644)
    put_file(img, f"/device/packages/services/{svc}/bin/svc", b"svc", 0o755)
    put_file(img, f"/device/packages/services/{svc}/CHECKSUMS", svc_sums, 0o644)
    r_svc_add = lib.gc("asset_add", {
        "app": svc,
        "asset": {"name": "models", "mount": "models", "size": len(svc_dlc),
                  "sha256": sha(svc_dlc), "src": p_svc_dlc},
    }, dev=img)
    eq((r_svc_add["id"], r_svc_add["name"], r_svc_add["replaced"]), (svc, "models", False))
    svc_info = [p for p in lib.gc("info", dev=img)["packages"] if p["id"] == svc][0]
    eq(svc_info["installed_assets"], ["models"])
    eq(lib.gc("asset_remove", {"app": svc, "name": "models"}, dev=img)["removed"], True)
    svc_info2 = [p for p in lib.gc("info", dev=img)["packages"] if p["id"] == svc][0]
    eq(svc_info2["installed_assets"], [])
    lib.fsck(img)

    # 9. Rejections leave card byte-identical.
    before = lib.sha256_file(img)
    lib.gc("asset_add", {"app": "io.gizlet.missing", "asset": {
        "name": "zh-patch", "mount": "patches/zh", "size": len(zh_gzla),
        "sha256": sha(zh_gzla), "src": p_zh}}, dev=img, ok="not_found")
    lib.gc("asset_remove", {"app": "io.gizlet.missing", "name": "zh-patch"}, dev=img, ok="not_found")
    lib.gc("asset_add", {"app": app, "asset": {
        "name": "nosuch", "mount": "", "size": len(zh_gzla),
        "sha256": sha(zh_gzla), "src": p_zh}}, dev=img, ok="not_found")
    lib.gc("asset_remove", {"app": app, "name": "nosuch"}, dev=img, ok="not_found")
    # download=false slot rejected in asset_add.
    lib.gc("asset_add", {"app": app, "asset": {
        "name": "gamedata", "mount": "", "size": len(zh_gzla),
        "sha256": sha(zh_gzla), "src": p_zh}}, dev=img, ok="invalid")
    # Wrong mount vs manifest.
    lib.gc("asset_add", {"app": app, "asset": {
        "name": "zh-patch", "mount": "wrong/dir", "size": len(zh_gzla),
        "sha256": sha(zh_gzla), "src": p_zh}}, dev=img, ok="invalid")
    # Wrong size/sha256 vs installed manifest -> checksum (mismatched version blocked!).
    other_zh = asset_pack(app, "zh-patch", "patches/zh", files=[dict(name="x", data=b"v2")])
    p_other_zh = write_pkg("s5ops-zh-v2.gzla", other_zh)
    lib.gc("asset_add", {"app": app, "asset": {
        "name": "zh-patch", "mount": "patches/zh", "size": len(other_zh),
        "sha256": sha(other_zh), "src": p_other_zh}}, dev=img, ok="checksum")
    # Both src and path specified -> invalid.
    lib.gc("asset_add", {"app": app, "asset": {
        "name": "zh-patch", "mount": "patches/zh", "size": len(zh_gzla),
        "sha256": sha(zh_gzla), "src": p_zh, "path": p_zh}}, dev=img, ok="invalid")
    eq(lib.sha256_file(img), before, "all asset_add/remove rejections left card untouched")

    # 10. Tampered .CHECKSUMS trying to point at code file port.sh is refused by asset_remove!
    bad_sums = f"{sha(b'x')}  asset.json\n{sha(b'y')}  port.sh\n".encode()
    lib.gc("asset_add", {"app": app, "asset": {
        "name": "hd-pack", "mount": "", "size": len(root_dlc),
        "sha256": sha(root_dlc), "src": p_root_dlc}}, dev=img)
    lib.debugfs(img, [f"rm /{APPS}/{app}/.gizlet/assets/hd-pack.CHECKSUMS"], write=True)
    put_file(img, f"/{APPS}/{app}/.gizlet/assets/hd-pack.CHECKSUMS", bad_sums, 0o644)
    lib.gc("asset_remove", {"app": app, "name": "hd-pack"}, dev=img, ok="invalid")
    check("port.sh" in lib.ls_tree(img, f"{APPS}/{app}"), "port.sh protected from tampered CHECKSUMS")

    # 11. Local sideloaded app (origin: None) with mount="" gamedata: asset_add/remove leaves origins.json untouched.
    loc_app = "io.gizlet.s5-local"
    loc_dlc = asset_pack(loc_app, "dlc", "dlc", files=[dict(name="d.bin", data=b"D" * 1024)])
    p_loc_dlc = write_pkg("s5ops-loc-dlc.gzla", loc_dlc)
    loc_code = schema5_code_pkg(loc_app, "1.0.0", [
        {"name": "gamedata", "kind": "dir", "mount": "", "download": False, "required": True},
        {"name": "dlc", "kind": "dir", "mount": "dlc", "download": True, "required": False,
         "size": len(loc_dlc), "sha256": sha(loc_dlc)},
    ])
    p_loc_code = write_pkg("s5ops-loc.gzl", loc_code)
    lib.gc("install", {"app": loc_app, "src": p_loc_code, "size": len(loc_code),
                       "sha256": sha(loc_code), "origin": None}, dev=img)
    origins_before = lib.cat(img, "/device/store/origins.json")
    lib.gc("asset_add", {"app": loc_app, "asset": {
        "name": "dlc", "mount": "dlc", "size": len(loc_dlc), "sha256": sha(loc_dlc), "src": p_loc_dlc
    }}, dev=img)
    eq(lib.cat(img, "/device/store/origins.json"), origins_before, "local asset_add leaves origins unchanged")
    lib.gc("asset_remove", {"app": loc_app, "name": "dlc"}, dev=img)
    eq(lib.cat(img, "/device/store/origins.json"), origins_before, "local asset_remove leaves origins unchanged")

    # 12. Collision on asset_add (against code file and against download=false mount) leaves card clean.
    col_app = "io.gizlet.s5-col"
    col_dlc = asset_pack(col_app, "bad1", "", files=[dict(name="port.sh", data=b"hijack")])
    p_col_dlc = write_pkg("s5ops-col1.gzla", col_dlc)
    col_dlc2 = asset_pack(col_app, "bad2", "", files=[dict(name="gamedata/x.bin", data=b"x")])
    p_col_dlc2 = write_pkg("s5ops-col2.gzla", col_dlc2)
    col_code = schema5_code_pkg(col_app, "1.0.0", [
        {"name": "gamedata", "kind": "dir", "mount": "gamedata", "download": False, "required": True},
        {"name": "bad1", "kind": "dir", "mount": "", "download": True, "required": False,
         "size": len(col_dlc), "sha256": sha(col_dlc)},
        {"name": "bad2", "kind": "dir", "mount": "", "download": True, "required": False,
         "size": len(col_dlc2), "sha256": sha(col_dlc2)},
    ])
    p_col_code = write_pkg("s5ops-col.gzl", col_code)
    lib.gc("install", {"app": col_app, "src": p_col_code, "size": len(col_code),
                       "sha256": sha(col_code)}, dev=img)
    before_col = lib.sha256_file(img)
    lib.gc("asset_add", {"app": col_app, "asset": {
        "name": "bad1", "mount": "", "size": len(col_dlc), "sha256": sha(col_dlc), "src": p_col_dlc
    }}, dev=img, ok="invalid")
    lib.gc("asset_add", {"app": col_app, "asset": {
        "name": "bad2", "mount": "", "size": len(col_dlc2), "sha256": sha(col_dlc2), "src": p_col_dlc2
    }}, dev=img, ok="invalid")
    eq(lib.sha256_file(img), before_col, "colliding asset_add wrote nothing")
    lib.fsck(img)


@test
def test_schema5_rejections():
    """Schema 5 manifest, slot overlap, unhosted collision, missing required hosted,
    and runner/native entry rejections: all leave the card byte-identical."""
    img = base_image("s5rj.img", size=32 * MiB)
    app = "io.test.s5rej"
    before = lib.sha256_file(img)

    gzla = asset_pack(app, "common", "assets", files=[dict(name="a.bin", data=b"a")])
    p_gzla = write_pkg("s5rj-common.gzla", gzla)
    common_slot = {"name": "common", "kind": "dir", "mount": "assets",
                   "download": True, "required": True, "size": len(gzla), "sha256": sha(gzla)}
    common_req = {"name": "common", "mount": "assets", "size": len(gzla),
                  "sha256": sha(gzla), "src": p_gzla}

    def rej(label, pkg_bytes, assets=None, expect="invalid"):
        pc = write_pkg("s5rj.gzl", pkg_bytes)
        args = {"app": app, "src": pc, "size": len(pkg_bytes), "sha256": sha(pkg_bytes)}
        if assets is not None:
            args["assets"] = assets
        lib.gc("install", args, dev=img, ok=expect)
        eq(lib.sha256_file(img), before, f"{label}: modified card")

    # Runtime cannot be schema 5.
    rej("runtime schema 5", package(app, "1.0.0", files=[dict(name="r.sqfs", data=b"hsqs")],
                                    schema=5, kind="runtime", rootfs="r.sqfs", entry=None,
                                    assets=[{"name": "d", "download": False}]))
    # Empty assets & > 8 assets.
    rej("schema 5 empty assets", schema5_code_pkg(app, "1.0.0", []))
    rej("schema 5 >8 assets", schema5_code_pkg(app, "1.0.0", [
        {"name": f"s{i}", "mount": f"m{i}", "download": False} for i in range(9)
    ]))
    # kind="file" requires non-empty mount and download=false; invalid kind rejected.
    rej("file empty mount", schema5_code_pkg(app, "1.0.0", [
        {"name": "rom", "kind": "file", "mount": "", "download": False}
    ]))
    rej("file with download=true", schema5_code_pkg(app, "1.0.0", [
        {"name": "rom", "kind": "file", "mount": "rom/game.gba",
         "download": True, "required": False, "size": len(gzla), "sha256": sha(gzla)}
    ]))
    rej("file with default download=true", schema5_code_pkg(app, "1.0.0", [
        {"name": "rom", "kind": "file", "mount": "rom/game.gba",
         "required": False, "size": len(gzla), "sha256": sha(gzla)}
    ]))
    rej("invalid kind", schema5_code_pkg(app, "1.0.0", [
        {"name": "rom", "kind": "symlink", "mount": "a", "download": False}
    ]))
    # download=false forbids size/sha256; download=true requires valid size/sha256.
    rej("download=false with size", schema5_code_pkg(app, "1.0.0", [
        {"name": "d", "download": False, "size": 100}
    ]))
    rej("download=false with sha256", schema5_code_pkg(app, "1.0.0", [
        {"name": "d", "download": False, "sha256": "a" * 64}
    ]))
    rej("download=true missing size", schema5_code_pkg(app, "1.0.0", [
        {"name": "d", "download": True, "required": False, "sha256": "a" * 64}
    ]))
    rej("download=true size=0", schema5_code_pkg(app, "1.0.0", [
        {"name": "d", "download": True, "required": False, "size": 0, "sha256": "a" * 64}
    ]))
    # Asset name with "..".
    rej("asset name with ..", schema5_code_pkg(app, "1.0.0", [
        {"name": "a..b", "download": False}
    ]))
    # detect > 4 rules or non-object rule.
    rej("detect > 4 rules", schema5_code_pkg(app, "1.0.0", [
        {"name": "d", "download": False, "detect": [{} for _ in range(5)]}
    ]))
    rej("detect non-object", schema5_code_pkg(app, "1.0.0", [
        {"name": "d", "download": False, "detect": ["bad"]}
    ]))
    # Overlapping locally mountable slots.
    rej("overlap two download=false", schema5_code_pkg(app, "1.0.0", [
        {"name": "d1", "mount": "data", "download": False},
        {"name": "d2", "mount": "data/sub", "download": False},
    ]))
    rej("overlap root + sub local", schema5_code_pkg(app, "1.0.0", [
        {"name": "d1", "mount": "", "download": False},
        {"name": "d2", "mount": "rom/a.gba", "kind": "file", "download": False},
    ]))
    rej("overlap download=false and hosted with detect", schema5_code_pkg(app, "1.0.0", [
        {"name": "d1", "mount": "assets", "download": False},
        dict(common_slot, mount="assets/sub", detect=[{"files": ["a.bin"]}]),
    ]))
    # Missing required hosted asset in install request.
    rej("missing required hosted", schema5_code_pkg(app, "1.0.0", [common_slot]), assets=[])
    # Supplying .gzla for download=false slot.
    rej("supplying gzla for download=false", schema5_code_pkg(app, "1.0.0", [
        {"name": "common", "mount": "assets", "download": False},
    ]), assets=[common_req])
    # Native app (no runner) cannot omit entry even if matching download=false slot.
    rej("native entry absent", schema5_code_pkg(app, "1.0.0", [
        {"name": "rom", "kind": "file", "mount": "rom/game.gba", "download": False},
    ], files=[dict(name="readme.txt", data=b"x")], entry="rom/game.gba"))
    # Runner app entry pointing at dir mount itself (not under mount/) or omitted optional hosted DLC.
    rej("runner entry equals dir mount", schema5_code_pkg(app, "1.0.0", [
        {"name": "d", "kind": "dir", "mount": "data", "download": False},
    ], files=[dict(name="readme.txt", data=b"x")], entry="data", runner="io.test.rt"))
    rej("runner entry in omitted optional hosted DLC", schema5_code_pkg(app, "1.0.0", [
        dict(common_slot, required=False),
    ], files=[dict(name="readme.txt", data=b"x")], entry="assets/a.bin", runner="io.test.rt"))
    # Code .gzl colliding with download=false file or dir mount.
    rej("code file collides with local file mount", schema5_code_pkg(app, "1.0.0", [
        {"name": "rom", "kind": "file", "mount": "rom/game.gba", "download": False},
    ], files=[dict(name="port.sh", data=b"x", mode=0o100755),
              dict(name="rom/game.gba", data=b"collision")]))
    rej("code file collides with local dir mount", schema5_code_pkg(app, "1.0.0", [
        {"name": "d", "kind": "dir", "mount": "data", "download": False},
    ], files=[dict(name="port.sh", data=b"x", mode=0o100755),
              dict(name="data/inside.bin", data=b"collision")]))
    # .gizlet/ in Schema 5 code .gzl.
    rej(".gizlet in schema 5 code", schema5_code_pkg(app, "1.0.0", [
        {"name": "d", "download": False},
    ], files=[dict(name="port.sh", data=b"x", mode=0o100755),
              dict(name=".gizlet/x", data=b"x")]))
    lib.fsck(img)


@test
def test_crash_schema5_asset_ops():
    """Crash-anywhere test for asset_add (fresh & replace) and asset_remove:
    cut before EVERY SINGLE write, e2fsck -p repairs without asking, e2fsck -fn is
    clean, base app is always intact, and retrying completes cleanly."""
    app = "io.test.cr5"
    base_gzla = asset_pack(app, "base", "base", files=[dict(name="keep.bin", data=b"K" * 4096)])
    p_base = write_pkg("cr5-base.gzla", base_gzla)
    dlc_gzla = asset_pack(app, "zh-patch", "patches/zh", files=[
        dict(name="sub/f1.dat", data=b"1" * 8192),
        dict(name="sub/f2.dat", data=b"2" * 6000),
    ])
    p_dlc = write_pkg("cr5-zh.gzla", dlc_gzla)
    slots = [
        {"name": "gamedata", "kind": "dir", "mount": "", "download": False, "required": True},
        {"name": "base", "kind": "dir", "mount": "base", "download": True, "required": True,
         "size": len(base_gzla), "sha256": sha(base_gzla)},
        {"name": "zh-patch", "kind": "dir", "mount": "patches/zh", "download": True, "required": False,
         "size": len(dlc_gzla), "sha256": sha(dlc_gzla)},
    ]
    code = schema5_code_pkg(app, "1.0.0", slots, runner="github.com/gizlet/runtime-pm")
    p_code = write_pkg("cr5-code.gzl", code)

    img0 = base_image("cr5-base.img", size=32 * MiB)
    lib.gc("install", {
        "app": app, "src": p_code, "size": len(code), "sha256": sha(code),
        "origin": ORIGIN,
        "assets": [{"name": "base", "mount": "base", "size": len(base_gzla),
                    "sha256": sha(base_gzla), "src": p_base}],
    }, dev=img0)
    lib.fsck(img0)

    req_add = {
        "app": app,
        "asset": {"name": "zh-patch", "mount": "patches/zh", "size": len(dlc_gzla),
                  "sha256": sha(dlc_gzla), "src": p_dlc},
    }
    req_rm = {"app": app, "name": "zh-patch"}

    def verify_base_intact(img):
        eq(lib.cat(img, f"/{APPS}/{app}/base/keep.bin"), b"K" * 4096, "base asset intact")
        eq(lib.cat(img, f"/{APPS}/{app}/port.sh"), b"#!/bin/sh\necho 1.0.0\n", "code intact")

    def verify_added_complete(img):
        lib.fsck(img)
        verify_base_intact(img)
        eq(lib.cat(img, f"/{APPS}/{app}/patches/zh/sub/f1.dat"), b"1" * 8192)
        eq(lib.cat(img, f"/{APPS}/{app}/patches/zh/sub/f2.dat"), b"2" * 6000)
        info = lib.gc("info", dev=img)
        p = [x for x in info["packages"] if x["id"] == app][0]
        eq(p["installed_assets"], ["base", "zh-patch"])
        eq([a["name"] for a in info["origins"][app]["assets"]], ["base", "zh-patch"])

    def verify_removed_complete(img):
        lib.fsck(img)
        verify_base_intact(img)
        tree = lib.ls_tree(img, f"{APPS}/{app}")
        check("patches" not in tree and ".gizlet/assets/zh-patch.CHECKSUMS" not in tree)
        check(".gizlet/assets/.adding-zh-patch.CHECKSUMS" not in tree)
        info = lib.gc("info", dev=img)
        p = [x for x in info["packages"] if x["id"] == app][0]
        eq(p["installed_assets"], ["base"])
        eq([a["name"] for a in info["origins"][app]["assets"]], ["base"])

    def crash_loop(src_img, op, req_args, tag, check_retry_add=False, check_retry_rm=False):
        step = int(os.environ.get("GC_TEST_CRASH_STEP", "1"))
        cut_img = lib.path(f"{tag}-cut.img")
        retry_img = lib.path(f"{tag}-retry.img")
        n = 0
        while n < 1000:
            shutil.copyfile(src_img, cut_img)
            env = dict(os.environ, GIZLET_CARD_TEST_CRASH_AFTER=str(n))
            p = subprocess.run([lib.BIN, "--device", cut_img, op, json.dumps(req_args)],
                               capture_output=True, env=env)
            if p.returncode == 0:
                return n
            eq(p.returncode, 99, f"{tag} cut {n}: {p.stdout!r} {p.stderr!r}")
            rc, out = lib.fsck_preen(cut_img)
            check(rc in (0, 1), f"{tag} cut {n}: e2fsck -p exited {rc}:\n{out}")
            lib.fsck(cut_img)
            verify_base_intact(cut_img)
            if check_retry_add:
                shutil.copyfile(cut_img, retry_img)
                lib.gc("asset_add", req_add, dev=retry_img)
                verify_added_complete(retry_img)
            if check_retry_rm:
                shutil.copyfile(cut_img, retry_img)
                lib.gc("asset_remove", req_rm, dev=retry_img)
                verify_removed_complete(retry_img)
            n += step
        raise Failure(f"{tag}: never finished")

    # 1. Crash-anywhere on fresh asset_add: verify both retrying asset_add AND rolling back via asset_remove.
    n_add = crash_loop(img0, "asset_add", req_add, "cr5-add",
                       check_retry_add=True, check_retry_rm=True)

    # Prepare fully-added image for replace & remove crash tests.
    img1 = lib.path("cr5-added.img")
    shutil.copyfile(img0, img1)
    lib.gc("asset_add", req_add, dev=img1)
    verify_added_complete(img1)

    # 2. Crash-anywhere on replacing/repairing an existing asset (with 1 tampered file).
    img1_tampered = lib.path("cr5-tampered.img")
    shutil.copyfile(img1, img1_tampered)
    lib.debugfs(img1_tampered, [f"rm /{APPS}/{app}/patches/zh/sub/f1.dat"], write=True)
    put_file(img1_tampered, f"/{APPS}/{app}/patches/zh/sub/f1.dat", b"BAD", 0o644)
    n_rep = crash_loop(img1_tampered, "asset_add", req_add, "cr5-rep",
                       check_retry_add=True, check_retry_rm=True)

    # 3. Crash-anywhere on asset_remove: verify retrying asset_remove always finishes cleanly.
    n_rm = crash_loop(img1, "asset_remove", req_rm, "cr5-rm",
                      check_retry_add=False, check_retry_rm=True)
    return f"add {n_add} writes; replace {n_rep} writes; remove {n_rm} writes"


@test
def test_install_four_partition_preserves_p4():
    """install, update, and uninstall on a 4-partition storage-v2 card (p3
    GIZLETVAR + p4 0x07 exFAT) never overwrite a single byte of p4."""
    fs_img = lib.path("inst4-fs.img")
    lib.mkfs(fs_img, 128 * MiB, label="GIZLETVAR")
    with open(lib.path("boot-profile"), "w") as f:
        f.write(PROFILE + "\n")
    lib.debugfs(fs_img, ["mkdir /device/packages", f"mkdir /{APPS}", "mkdir /device/store",
                         f"write {lib.path('boot-profile')} /device/boot-profile"], write=True)
    disk = lib.path("inst4-disk.img")
    lib.make_disk(disk, fs_img, 1 * lib.GiB)
    gr = lib.gc("grow", {"target_bytes": 256 * MiB, "create_exfat_p4": True}, dev=disk)
    eq((gr["grown"], gr["p4_created"]), (True, True))
    p4_off = gr["p4_start"] * 512
    p4_len = gr["p4_sectors"] * 512
    # Snapshot full p4 SHA-256 before any ext4 operations.
    h = hashlib.sha256()
    with open(disk, "rb") as f:
        f.seek(p4_off)
        rem = p4_len
        while rem > 0:
            chunk = f.read(min(rem, 4 * MiB))
            h.update(chunk)
            rem -= len(chunk)
    p4_before = h.hexdigest()

    off = lib.P3_START * 512
    app = "io.gizlet.fourpart"
    p1 = package(app, "1.0.0")
    p2 = package(app, "2.0.0")
    f1 = write_pkg(f"{app}-1.0.0.gzl", p1)
    f2 = write_pkg(f"{app}-2.0.0.gzl", p2)
    origin = {"repo": "github.com/gizlet/fourpart", "repository_id": 42, "channel": "stable"}
    r1 = lib.gc("install", {"app": app, "src": f1, "size": len(p1), "sha256": sha(p1),
                            "origin": origin, "favorite": True}, dev=disk, offset=off)
    eq((r1["id"], r1["version"], r1["replaced"], r1["starred"]), (app, "1.0.0", None, True))
    r2 = lib.gc("install", {"app": app, "src": f2, "size": len(p2), "sha256": sha(p2),
                            "origin": origin}, dev=disk, offset=off)
    eq((r2["id"], r2["version"], r2["replaced"]), (app, "2.0.0", "1.0.0"))
    info = lib.gc("info", dev=disk, offset=off)
    eq([p["id"] for p in info["packages"]], [app])
    r3 = lib.gc("uninstall", {"app": app}, dev=disk, offset=off)
    eq(r3["removed"], True)
    lib.fsck(disk, off)

    # Confirm p4 is 100% byte-for-byte identical.
    h2 = hashlib.sha256()
    with open(disk, "rb") as f:
        f.seek(p4_off)
        rem = p4_len
        while rem > 0:
            chunk = f.read(min(rem, 4 * MiB))
            h2.update(chunk)
            rem -= len(chunk)
    eq(h2.hexdigest(), p4_before, "p4 completely preserved across install/update/uninstall")
    os.remove(disk)
    os.remove(fs_img)


if __name__ == "__main__":
    os.makedirs(lib.WORK, exist_ok=True)
    sys.exit(lib.main())
