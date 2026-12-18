"""Helpers for the gizlet-card tests: images, e2fsprogs, the tool itself.

Only the Python standard library is used. Environment:
  GC_BIN     the gizlet-card binary
  E2FS_SBIN  directory with mke2fs, e2fsck, debugfs, dumpe2fs, resize2fs
  GC_WORK    scratch directory (emptied by scripts/test.sh)
  GC_IMAGE   the released Gizlet OS R36 card image, decompressed (optional)
"""

import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import time

BIN = os.environ.get("GC_BIN", "build/native/gizlet-card")
SBIN = os.environ.get("E2FS_SBIN", "")
WORK = os.environ.get("GC_WORK", "/tmp/gizlet-card-tests")
IMAGE = os.environ.get("GC_IMAGE", "")

UUID = "cef58f4f-a7a3-40ac-9cb3-bd8d89aab65f"
HASH_SEED = "bb4e4a3e-1c28-4a28-a59e-da981a02d821"
# The features of the released image's data filesystem (dumpe2fs), made
# with the options in gizlet/os boards/gameconsole/r36/sdcard.cfg.in.
FEATURES = ("none,has_journal,ext_attr,dir_index,filetype,meta_bg,extent,64bit,"
            "flex_bg,sparse_super,dir_nlink,extra_isize,metadata_csum")
PROFILE = "0123456789abcdef"
HOME = f"profiles/{PROFILE}/home"
# What put writes there: the home user and group's (src/gc.h GC_HOME_*),
# folders setgid 2770, files 0660.
HOME_UID = HOME_GID = 1000
HOME_DIR_MODE = 0o042770
HOME_FILE_MODE = 0o100660
P3_START = 688128  # sectors, as in the released image
MiB = 1 << 20
GiB = 1 << 30


class Failure(Exception):
    pass


def check(cond, msg="check failed"):
    if not cond:
        raise Failure(msg)


def short(v, n=300):
    r = repr(v)
    return r if len(r) <= n else r[:n] + f"... ({len(r)} chars)"


def eq(a, b, msg=""):
    if a != b:
        raise Failure(f"{msg}: {short(a)} != {short(b)}" if msg else f"{short(a)} != {short(b)}")


def tool(name):
    return os.path.join(SBIN, name) if SBIN else name


def run(cmd, check_rc=True, input=None, env=None):
    p = subprocess.run(cmd, input=input, capture_output=True, env=env)
    if check_rc and p.returncode != 0:
        raise Failure(f"{' '.join(map(str, cmd))} failed ({p.returncode}):\n"
                      f"{p.stdout.decode(errors='replace')}{p.stderr.decode(errors='replace')}")
    return p


def path(*parts):
    return os.path.join(WORK, *parts)


def fresh_dir(*parts):
    d = path(*parts)
    shutil.rmtree(d, ignore_errors=True)
    os.makedirs(d)
    return d


def sha256_file(p):
    h = hashlib.sha256()
    with open(p, "rb") as f:
        while True:
            b = f.read(1 << 20)
            if not b:
                break
            h.update(b)
    return h.hexdigest()


def write_random(p, size, seed=1):
    """A file of `size` pseudo-random bytes (a 1 MiB pattern, varied)."""
    import random
    r = random.Random(seed)
    block = bytearray(bytes(r.getrandbits(8) for _ in range(1 << 16)) * 16)
    with open(p, "wb") as f:
        left, i = size, 0
        while left:
            n = min(left, len(block))
            struct.pack_into("<Q", block, 0, i)
            f.write(block[:n])
            left -= n
            i += 1
    return sha256_file(p)


# ---- images ----

def dev_name(img, offset=0):
    return f"{img}?offset={offset}" if offset else img


def debugfs(img, cmds, offset=0, write=False):
    """Runs debugfs commands (a list) on the filesystem; returns stdout."""
    cmdfile = path("debugfs.cmd")
    with open(cmdfile, "w") as f:
        f.write("\n".join(cmds) + "\n")
    args = [tool("debugfs")] + (["-w"] if write else []) + ["-f", cmdfile, dev_name(img, offset)]
    return run(args).stdout.decode(errors="replace")


def mkfs(img, size, features=FEATURES, uuid=UUID, label="GIZLETDATA"):
    """A data filesystem made like the image's, with its directories and a
    profile with a home folder."""
    with open(img, "wb") as f:
        f.truncate(size)
    env = dict(os.environ, MKE2FS_CONFIG="/dev/null")
    run([tool("mke2fs"), "-q", "-F", "-t", "ext4", "-b", "4096", "-i", "65536",
         "-I", "256", "-O", features, "-U", uuid, "-E",
         f"hash_seed={HASH_SEED},root_owner=0:0,lazy_itable_init=1",
         "-L", label, img], env=env)
    ini = path("profile.ini")
    with open(ini, "w") as f:
        f.write("name = Xiao Ming\ncreated = 1700000000\n")
    debugfs(img, ["mkdir /device", "mkdir /device/runtime", "mkdir /profiles",
                  f"mkdir /profiles/{PROFILE}", f"mkdir /profiles/{PROFILE}/home",
                  f"mkdir /profiles/{PROFILE}/apps",
                  f"write {ini} /profiles/{PROFILE}/profile.ini"], write=True)


def mbr(parts, signature=0x36335030):
    """512 bytes: an MBR with (type, start, sectors) entries."""
    b = bytearray(512)
    struct.pack_into("<I", b, 440, signature)
    for i, (ptype, start, sectors) in enumerate(parts):
        e = 446 + 16 * i
        b[e + 4] = ptype
        struct.pack_into("<II", b, e + 8, start, sectors)
    b[510], b[511] = 0x55, 0xAA
    return bytes(b)


def make_disk(img, fs_img, disk_size, start=P3_START, p4=None):
    """A whole-disk image with the card's layout and fs_img as partition 3.
    When p4=(type, start, sectors) is given, writes MBR entry 4 as well."""
    fs_size = os.path.getsize(fs_img)
    parts = [(0x0E, 32768, 131072), (0x83, 163840, 524288),
             (0x83, start, fs_size // 512)]
    if p4 is not None:
        parts.append(p4)
    with open(img, "wb") as f:
        f.truncate(disk_size)
        f.write(mbr(parts))
        f.seek(start * 512)
        with open(fs_img, "rb") as src:
            while True:
                b = src.read(4 * MiB)
                if not b:
                    break
                if b.count(0) == len(b):
                    f.seek(len(b), 1)
                else:
                    f.write(b)


def read_sb(img, offset=0):
    with open(img, "rb") as f:
        f.seek(offset + 1024)
        return f.read(1024)


def sb_state(img, offset=0):
    return struct.unpack_from("<H", read_sb(img, offset), 0x3A)[0]


def crc32c(data, crc=0xFFFFFFFF):
    for b in data:
        crc ^= b
        for _ in range(8):
            crc = (crc >> 1) ^ 0x82F63B78 if crc & 1 else crc >> 1
    return crc


def patch_sb(img, offset, fn):
    """Applies fn to the superblock bytes and fixes its checksum."""
    sb = bytearray(read_sb(img, offset))
    fn(sb)
    struct.pack_into("<I", sb, 0x3FC, crc32c(bytes(sb[:0x3FC])))
    with open(img, "r+b") as f:
        f.seek(offset + 1024)
        f.write(sb)


def fsck(img, offset=0, fix=False):
    """e2fsck -fn (or -fy); requires a clean filesystem unless fixing."""
    p = run([tool("e2fsck"), "-f", "-y" if fix else "-n", dev_name(img, offset)],
            check_rc=False)
    out = p.stdout.decode(errors="replace") + p.stderr.decode(errors="replace")
    if not fix:
        lines = [l for l in out.splitlines()
                 if l and not l.startswith(("e2fsck ", "Pass ", "GIZLETDATA: ", "GIZLETVAR: "))]
        if p.returncode != 0 or lines:
            raise Failure(f"e2fsck -fn is not clean ({p.returncode}):\n{out}")
    return p.returncode, out


def fsck_preen(img, offset=0):
    """What the handheld's gizlet-mount-data runs on an interrupted card."""
    p = run([tool("e2fsck"), "-p", dev_name(img, offset)], check_rc=False)
    return p.returncode, (p.stdout + p.stderr).decode(errors="replace")


def ls_tree(img, root, offset=0):
    """{relative path: (mode, uid, gid, size)} below root, via debugfs."""
    out = {}

    def walk(d, rel):
        for line in debugfs(img, [f'ls -p "{d}"'], offset).splitlines():
            m = re.match(r"^/(\d+)/(\d+)/(\d+)/(\d+)/(.*)/(\d*)/$", line)
            if not m:
                continue
            ino, mode, uid, gid, name, size = m.groups()
            if name in (".", "..") or ino == "0":
                continue
            r = f"{rel}/{name}" if rel else name
            out[r] = (int(mode, 8), int(uid), int(gid), int(size or 0))
            if int(mode, 8) & 0o170000 == 0o040000:
                walk(f"{d}/{name}", r)

    walk(root, "")
    return out


def cat(img, p, offset=0):
    dest = path("cat.out")
    if os.path.exists(dest):
        os.remove(dest)
    debugfs(img, [f'dump "{p}" {dest}'], offset)
    with open(dest, "rb") as f:
        return f.read()


def dumpe2fs_h(img, offset=0):
    # debugfs, not dumpe2fs: dumpe2fs 1.47.4 cannot open "file?offset=N".
    out = run([tool("debugfs"), "-R", "stats -h", dev_name(img, offset)]).stdout.decode()
    info = {}
    for line in out.splitlines():
        if ":" in line:
            k, v = line.split(":", 1)
            info[k.strip()] = v.strip()
    return info


# ---- gizlet-card ----

def gc(op, args=None, dev=None, offset=None, extra=(), ok=True, env=None):
    cmd = [BIN] + (["--device", dev] if dev else []) + \
        (["--offset", str(offset)] if offset is not None else []) + list(extra) + [op]
    if args is not None:
        cmd.append(json.dumps(args))
    p = run(cmd, check_rc=False, env=env)
    out = p.stdout.decode()
    lines = out.splitlines()
    eq(len(lines), 1, f"one line from {op}: {out!r} {p.stderr!r}")
    r = json.loads(lines[0])
    eq(p.returncode, 0 if r["ok"] else 1, f"exit code of {op}")
    if ok is True and not r["ok"]:
        raise Failure(f"{op} {args} failed: {r['error']}")
    if ok is not True and r["ok"]:
        raise Failure(f"{op} {args} succeeded, expected {ok}")
    if ok is not True and ok and r["error"]["code"] != ok:
        raise Failure(f"{op} {args}: expected {ok}, got {r['error']}")
    return r["result"] if r["ok"] else r["error"]


class Serve:
    def __init__(self, dev, offset=None, extra=()):
        cmd = [BIN, "--device", dev] + \
            (["--offset", str(offset)] if offset is not None else []) + list(extra) + ["serve"]
        self.p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE)
        self.next_id = 1

    def send_raw(self, line):
        self.p.stdin.write(line.encode() + b"\n")
        self.p.stdin.flush()

    def read(self):
        line = self.p.stdout.readline()
        if not line:
            raise Failure("serve ended: " + self.p.stderr.read().decode(errors="replace"))
        return json.loads(line)

    def request(self, op, ok=True, **args):
        rid = self.next_id
        self.next_id += 1
        self.send_raw(json.dumps(dict(args, id=rid, op=op)))
        progress = []
        while True:
            ev = self.read()
            eq(ev.get("id"), rid, "event id")
            if "progress" in ev:
                progress.append(ev["progress"])
                continue
            break
        if ok is True and not ev["ok"]:
            raise Failure(f"{op} failed: {ev['error']}")
        if ok is not True and ev["ok"]:
            raise Failure(f"{op} succeeded, expected {ok}")
        if ok is not True and ok and ev["error"]["code"] != ok:
            raise Failure(f"{op}: expected {ok}, got {ev['error']}")
        return (ev["result"] if ev["ok"] else ev["error"]), progress

    def finish(self, timeout=60):
        self.p.stdin.close()
        rc = self.p.wait(timeout)
        self.p.stdout.close()
        self.p.stderr.close()
        return rc

    def kill(self):
        self.p.kill()
        self.p.wait()
        for s in (self.p.stdin, self.p.stdout, self.p.stderr):
            try:
                s.close()
            except Exception:
                pass


# ---- running ----

TESTS = []


def test(fn):
    TESTS.append(fn)
    return fn


def main():
    only = sys.argv[1:]
    passed, failed = 0, []
    t0 = time.time()
    for fn in TESTS:
        name = fn.__name__
        if only and not any(o in name for o in only):
            continue
        t = time.time()
        try:
            note = fn()
            dt = time.time() - t
            print(f"PASS {name} ({dt:.1f}s){' - ' + note if note else ''}", flush=True)
            passed += 1
        except Failure as e:
            print(f"FAIL {name}: {e}", flush=True)
            failed.append(name)
        except Exception as e:  # a bug in the test itself
            import traceback
            traceback.print_exc()
            print(f"FAIL {name}: {type(e).__name__}: {e}", flush=True)
            failed.append(name)
    print(f"\n{passed} passed, {len(failed)} failed in {time.time() - t0:.0f}s"
          + (": " + ", ".join(failed) if failed else ""))
    return 1 if failed else 0
