#!/bin/sh
# Runs the gizlet-card tests (tests/test_card.py, tests/test_install.py) on
# macOS or Linux.
#
#   scripts/test.sh [BINARY] [-- TEST-NAME-FILTER...]
#
# BINARY defaults to build/native/gizlet-card (built with make if missing).
# Environment:
#   E2FS_SBIN         directory with mke2fs, e2fsck, debugfs, dumpe2fs and
#                     resize2fs (default: Homebrew's e2fsprogs, else PATH)
#   GC_WORK           scratch directory (default: build/test-work), emptied
#   GC_IMAGE          the released Gizlet OS R36 card image, decompressed;
#                     GC_IMAGE=download fetches the latest stable release
#   GC_TEST_LARGE_MB  size of the large-file test (default 4200)
#   GC_TEST_MOUNT=1   also replay a journal the Linux kernel left (sudo)
#   GIZLET_REF        the gizlet/os v0.7.2 launcher's gizlet-cli: install and
#                     uninstall are compared with it (else those tests skip)
#   GC_STORE=1        also install two packages downloaded from the Store
set -eu

root=$(cd "$(dirname "$0")/.." && pwd)
cd "$root"

bin=build/native/gizlet-card
if [ $# -gt 0 ] && [ "$1" != "--" ]; then
    bin=$1
    shift
fi
[ "${1:-}" = "--" ] && shift
if [ "$bin" = build/native/gizlet-card ] && [ ! -x "$bin" ]; then
    make -j4
fi
case $bin in /*) ;; *) bin=$root/$bin ;; esac

if [ -z "${E2FS_SBIN:-}" ]; then
    for d in /opt/homebrew/opt/e2fsprogs/sbin /usr/local/opt/e2fsprogs/sbin; do
        if [ -x "$d/e2fsck" ]; then E2FS_SBIN=$d; break; fi
    done
fi
E2FS_SBIN=${E2FS_SBIN:-}
for t in mke2fs e2fsck debugfs dumpe2fs resize2fs; do
    if [ -n "$E2FS_SBIN" ]; then
        [ -x "$E2FS_SBIN/$t" ] || { echo "missing $E2FS_SBIN/$t" >&2; exit 1; }
    else
        command -v $t > /dev/null || PATH=$PATH:/sbin:/usr/sbin
        command -v $t > /dev/null || { echo "missing $t (install e2fsprogs)" >&2; exit 1; }
    fi
done
"${E2FS_SBIN:+$E2FS_SBIN/}e2fsck" -V 2>&1 | head -1

work=${GC_WORK:-$root/build/test-work}
mkdir -p "$work"
find "$work" -mindepth 1 -maxdepth 1 -exec rm -rf {} +

image=${GC_IMAGE:-}
if [ "$image" = download ]; then
    # The latest stable release's R36 card image, checked against its manifest.
    dl=$root/build/image-download
    mkdir -p "$dl"
    curl -fsSL https://gizlet.io/api/v1/os/releases/latest -o "$dl/latest.json"
    manifest_url=$(python3 -I -c 'import json,sys; print(json.load(open(sys.argv[1]))["manifest_url"])' "$dl/latest.json")
    curl -fsSL "$manifest_url" -o "$dl/manifest.json"
    eval "$(python3 -I -c '
import json, shlex, sys
m = json.load(open(sys.argv[1]))
b = m["boards"]
i = (b.get("rockchip", {}).get("rk3326")
     or b.get("gameconsole", {}).get("r36")
     or next(iter(next(iter(b.values())).values())))["image"]
print("tag=%s path=%s sha=%s" % (shlex.quote(m["tag"]), shlex.quote(i["path"]), shlex.quote(i["sha256"])))
' "$dl/manifest.json")"
    gz=$dl/$tag.img.gz
    if [ ! -f "$gz" ]; then
        curl -fsSL "https://gizlet.io/assets/releases/$tag/$path" -o "$gz.tmp"
        mv "$gz.tmp" "$gz"
    fi
    actual=$( (sha256sum "$gz" 2>/dev/null || shasum -a 256 "$gz") | cut -d' ' -f1)
    [ "$actual" = "$sha" ] || { echo "SHA-256 mismatch for $gz" >&2; exit 1; }
    image=$dl/$tag.img
    [ -f "$image" ] || gunzip -c "$gz" > "$image"
    echo "Gizlet OS image $tag"
fi
[ -z "$image" ] || [ -f "$image" ] || { echo "no image at $image" >&2; exit 1; }

status=0
GC_BIN=$bin E2FS_SBIN=$E2FS_SBIN GC_WORK=$work GC_IMAGE=$image \
    python3 "$root/tests/test_card.py" "$@" || status=$?
GC_BIN=$bin E2FS_SBIN=$E2FS_SBIN GC_WORK=$work/install \
    python3 "$root/tests/test_install.py" "$@" || status=$?
exit $status
