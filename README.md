# gizlet-card

`gizlet-card` reads and writes the ext4 data partition of a Gizlet OS card
(the handheld's TF card) without the operating system's help, so that the
Gizlet desktop apps for macOS and Windows can show and change what is on a
card offline: the apps and services installed, the changes waiting in
`device/inbox/` for the handheld's next boot, and the files in each
profile's home folder. It is one static C program built on e2fsprogs'
libext2fs and e2fsck's journal recovery code, with no e2fsck of its own: its
`check` operation is what the desktop runs where it would run `e2fsck -fn`,
and this repository's tests prove with the real e2fsck that every write
leaves a clean filesystem.

Release assets for tag `vX.Y.Z`:

| File | Platform |
| --- | --- |
| `gizlet-card-macos` | universal (arm64 + x86_64), macOS 14 or later, links only libSystem |
| `gizlet-card-windows-x64.exe` | x86-64, MinGW-w64, static; imports only System32 DLLs (`KERNEL32.dll` and the C runtime) |
| `SHA256SUMS` | SHA-256 of both |

The desktop apps pin a release by URL and SHA-256 and ship the binary inside
the app.

## The card

MBR with 512-byte sectors. Partition 1 is the FAT16 boot partition
`GIZLETBOOT`, partition 2 the SquashFS system, partition 3 the ext4 data
filesystem `GIZLETDATA` (UUID `cef58f4f-a7a3-40ac-9cb3-bd8d89aab65f`, 4 KiB
blocks, `meta_bg` without `resize_inode`, `metadata_csum`, journal).
Partition 3 starts where MBR entry 3 says (LBA 688128 in today's images).
`gizlet-card` writes only two places in it: `device/inbox/` (`stage`) and
`profiles/<id>/home/` (`put`, `rm`); the rest it reads or leaves alone.

## Command line

```
gizlet-card [--device PATH | --fd N | --handle N] [--offset BYTES] [--any-uuid] COMMAND [JSON]
gizlet-card --version
```

- `--device PATH`: an image file, `/dev/rdiskN`, `/dev/rdiskNsM` or
  `\\.\PhysicalDriveN`. It is opened read/write, or read-only when that is
  refused (a locked card, a read-only file).
- `--fd N` (macOS and Linux): an inherited descriptor, open read/write or
  read-only; the macOS app gets it from `authopen`.
- `--handle N` (Windows): an inherited handle, the decimal value of a
  `HANDLE` to a disk or an image file, open read/write or read-only (which
  the handle's granted access says). Gizlet.FlashHelper opens the card's
  disk, checks that it is the card the user confirmed and passes that very
  handle, so no path is opened again and a card swapped meanwhile is never
  opened (nor its journal replayed). A handle that answers
  `IOCTL_DISK_GET_DRIVE_GEOMETRY_EX` is a disk; anything else a file.
  gizlet-card closes its copy when it exits; the parent's stays open.
- `--offset BYTES`: where the ext4 filesystem starts in the device: partition
  3's start (`LBA × 512`) when given a whole disk, 0 for a partition or a
  filesystem image.
- `--any-uuid`: accept a filesystem with another UUID (tests).
- `COMMAND` is one operation below, or `serve`. JSON is the operation's
  arguments as one object.

One-shot mode runs the operation, prints its response as one JSON line on
stdout and exits with 0 when it is `ok` and 1 otherwise. Afterwards it closes
the filesystem as `close` does (when the operation wrote, that restores the
valid flag and runs `check`; a failed check turns the response into a
`fs_errors` error). Usage errors print to stderr and exit with 2.

### `serve`

Requests are read from stdin, one JSON object per line, and run one at a
time. Every response and progress event is one JSON line on stdout:

```json
{"id": 1, "op": "info"}
{"id":1,"ok":true,"result":{...}}
{"id":2,"ok":false,"error":{"code":"no_space","message":"...","needed":123,"free":45}}
{"id":3,"progress":{"done":123,"total":456,"name":"file.gzl"}}
```

- `id` is echoed as given (any JSON value); a request that is not a JSON
  object gets a response with `"id":null`.
- Progress events come only in `serve`, from `stage`, `get` and `put`, at
  most four a second plus one at the end; `done` never exceeds `total`.
- `serve` ends after a successful `close`, or at the end of input, which
  closes the filesystem the same way (a failure is reported on stderr and
  the exit status is 1).
- SIGINT, SIGTERM and SIGHUP (Ctrl+C, Ctrl+Break and console close on
  Windows) stop the running operation at its next block of data with
  `interrupted`; `serve` then closes the filesystem, restoring the valid
  flag, and exits 0.
- `grow` is not available in `serve` (`unsupported`).

### Errors

`error` is `{"code": ..., "message": ...}`; `no_space` adds `needed` and
`free` in bytes.

| Code | Meaning |
| --- | --- |
| `forbidden` | a path outside the home folders, a symbolic link in a path, the home folder itself for `rm`, a read-only card, or a journal to replay on a read-only card |
| `not_found` | the path, host file or device does not exist |
| `exists` | `get`'s destination exists, or a name is taken |
| `no_space` | not enough free space; nothing was written |
| `interrupted` | the card's last desktop write was cut short (writes refused), or the operation was stopped by a signal |
| `fs_errors` | the filesystem has errors (writes refused), or the check after writing failed |
| `unsupported` | an unknown operation or ext4 feature, an external journal, `grow` in `serve`, `--fd` on Windows, `--handle` elsewhere |
| `checksum` | a host file's size or SHA-256 differs from the request, changed while it was copied, or read back wrong from the card |
| `invalid` | malformed arguments, not a Gizlet data filesystem, a filesystem larger than its partition, a `--handle` that is not an open file or disk |
| `io` | a read or write failed |

### Paths

`ls`, `get`, `put` and `rm` take paths relative to the filesystem root,
`/`-separated, with no empty, `.` or `..` component, that are
`profiles/<id>/home` or below it (`<id>` not starting with `.`). They are
resolved one component at a time without following symbolic links: a link
anywhere before the last component is `forbidden`. Anything else is
`forbidden`.

## Operations

### `open`

Runs implicitly before any other operation; explicit `open` is idempotent.
It checks the ext4 magic, the UUID (unless `--any-uuid`), that the
filesystem fits its partition (from the MBR when `--offset` is a partition
start) and the disk, and that libext2fs supports every feature flag. When the
journal needs recovery (`needs_recovery`: the handheld lost power) it replays
the journal as e2fsck does (e2fsprogs' own recovery code), which needs a
writable card. A filesystem whose superblock checksum fails opens read-only.

```json
{"state":"clean","writable":true,"free_bytes":18200000000,"block_size":4096,"uuid":"cef58f4f-a7a3-40ac-9cb3-bd8d89aab65f"}
```

| `state` | | `writable` |
| --- | --- | --- |
| `clean` | | when the device is writable |
| `recovered` | the journal was replayed | when the device is writable |
| `interrupted` | no `EXT2_VALID_FS`: a desktop write was cut short | false |
| `errors` | `EXT2_ERROR_FS`, a bad checksum, a journal problem, or a failed `check` in this process | false |

For `interrupted` and `errors` the desktop shows "insert the card in the
handheld and start it once": the handheld's `gizlet-mount-data` runs
`e2fsck -p` before mounting such a filesystem.

`free_bytes` is what the handheld reports as available (`statvfs`
`f_bavail`): free blocks minus the reserved blocks minus the kernel's own
reserve (2% of the blocks, at most 4096).

### `info`

```json
{"free_bytes":N,
 "packages":[{"kind":"app","id":"io.gizlet.hello","manifest":{...}}],
 "origins":{...},
 "info":{...} | null,
 "plan":{...} | null,
 "results":{...} | null,
 "inbox":[{"name":"plan.json","bytes":N},
          {"name":"io.gizlet.hello-0.1.0-aarch64-unknown-linux-gnu-lite.gzl","bytes":N,
           "unpacked_bytes":N,"unpacked_entries":N}],
 "profiles":[{"id":"0123456789abcdef","name":"Xiao Ming"}]}
```

- `packages`: every `device/packages/apps/<id>/` and
  `device/packages/services/<id>/` directory whose `manifest.json` parses as
  a JSON object, in name order, apps first; `manifest` is that file as is.
- `origins`: `device/store/origins.json`, or `{}`.
- `info`, `plan`, `results`: `device/info.json`,
  `device/inbox/plan.json`, `device/inbox/results.json`, or `null` when
  missing or not JSON.
- `inbox`: every entry of `device/inbox/` (directories with the total size
  of their files). A regular file named `*.gzl` (a handheld package, a zip)
  also has `unpacked_bytes`, the sum of its entries' uncompressed sizes, and
  `unpacked_entries`, how many entries (files and directories) it has, both
  from its central directory (zip64 included), so the desktop can tell what
  installing it takes without the package. They are left out when the file
  is not a single-disk zip whose end record (and comment) closes the file.
- `profiles`: directories of `profiles/` that hold a `profile.ini`, with the
  value of its `name = ...` line (`""` without one).
- Package and profile directories whose names start with `.` (a handheld
  install or profile creation in progress) are left out.

### `stage`

```json
{"plan": {...} | null,
 "files": [{"name":"io.gizlet.live-0.9.1-aarch64-unknown-linux-gnu-lite.gzl","src":"/host/path","size":N,"sha256":"..."}],
 "dirs":  [{"name":"system-v0.5.1","src":"/host/dir"}]}
```

Puts packages and offline system updates into `device/inbox/` with the
plan that names them. An entry may leave out `src` (or give `null`) to keep
what the inbox already has under that name: a file
(`{"name","size","sha256"}`) must be there (`not_found`) with that size and
SHA-256 (`checksum`, also when it is not a regular file); a directory
(`{"name"}`) must be there (`not_found`) and hold only regular files and
directories (`invalid`), and is kept as it is. Kept entries count as named,
satisfy the plan's references like staged ones, and are read back in step 7.

1. Checks the arguments: names are one path component, not starting with
   `.`, at most 240 bytes, not `plan.json`, `plan.json.new` or
   `results.json`; every `install` in the plan names one of `files` with the
   same `size` and `sha256`, every `system` one of `dirs`. Directories may
   hold only regular files and directories.
2. Reads every host file and checks its size and SHA-256 (`checksum`),
   then checks the entries without `src` against the card as above. A
   rejected request writes nothing.
3. Keeps entries already on the card with the same size and SHA-256
   (directories: the same tree, file for file), and refuses with `no_space`
   and `{"needed","free"}` when the rest does not fit.
4. Clears the valid flag (below), creates `device/inbox/` if needed, and
   writes each new file as `.<name>.part`, then renames it to `<name>`
   (replacing an older entry of that name); directories the same way.
5. Writes `plan.json.new` and renames it over `plan.json`; `"plan": null`
   removes `plan.json`.
6. Deletes every inbox entry the request does not name, except
   `plan.json` and `results.json`.
7. Reads every file the request names back and checks its SHA-256; a kept
   directory's files are read back to check they are readable (there is
   nothing to compare them with).

Everything it creates is owned by root:root, files 0600, directories 0700.
Result: `{"written":N,"verified":true}`, `written` being the bytes copied
(kept entries count 0).
Progress covers hashing, copying and reading back.

### `check`

What the desktop runs instead of `e2fsck -fn`. It opens the filesystem a
second time, ignoring checksums, and reports:

- a bad superblock checksum, `EXT2_ERROR_FS`, a journal that needs recovery;
- group descriptors that libext2fs rejects (`ext2fs_check_desc`) or whose
  checksums fail;
- block and inode bitmaps that fail to load with checksum verification;
- free block and inode counts that differ between the bitmaps, the group
  descriptors and the superblock;
- `device/` and `profiles/` trees that cannot be read: directory blocks
  with bad checksums, inodes that fail to read, entries for deleted inodes.

Result: `{"ok":bool,"problems":["..."]}` (at most 50). A failed check makes
this process's state `errors`, so it writes nothing more.

### `ls`

`{"path":"profiles/<id>/home[/sub...]"}` →
`{"entries":[{"name":"...","type":"file"|"dir","bytes":N,"mtime":unix}]}`,
in byte order of the names. Symbolic links, special files, names that are
not UTF-8 and `.<name>.gizlet-part` files are omitted; `bytes` is 0 for
directories.

### `get`

`{"path":"...","dest":"/host/new/path","names":"windows"|"macos"}`

Copies a file or a directory tree out to `dest`, which must not exist. File
and directory modification times are kept. Symbolic links, special files and
names that are not UTF-8 are skipped and counted; part files are ignored.

- `names` defaults to `windows` on Windows and `macos` elsewhere.
- `windows` replaces `\ : * ? " < > |` and control characters with `_`, and
  also trailing dots and spaces (which Windows drops) and makes reserved
  device names usable (`CON.txt` becomes `CON_.txt`): `CON`, `PRN`, `AUX`,
  `NUL`, `CONIN$`, `CONOUT$`, and `COM` or `LPT` followed by a digit or a
  superscript ¹, ² or ³, in any case, as the part before the first dot with
  trailing spaces dropped (`con .txt` becomes `con _.txt`), the rule
  gizlet/windows' `WindowsNames` has.
- In both modes, two names in a folder that are the same to the computer
  (equal after the Windows replacement, Unicode case folding and NFC) are
  both copied: the later one in byte order gets ` (2)` before the
  extension (` (3)`, ...; directories at the end), never a name a later
  entry has.

Result: `{"files":N,"bytes":N,"skipped":N}`.

### `put`

`{"src":"/host/file-or-dir","path":"profiles/<id>/home[/sub...]"}`

Copies a host file or directory tree into that folder:

- names are normalised to NFC; `._*`, `.DS_Store`, `Thumbs.db` and
  `desktop.ini` (any case for the last two) are skipped as `system`,
  symbolic links (and Windows junctions) as `link`, special files and names
  that are not valid UTF-8 as `special`, names longer than 255 bytes after
  NFC as `too_long`;
- a name already taken in the target folder gets ` (2)` (` (3)`, ...; before
  the extension for files);
- it refuses with `no_space` when the files do not fit;
- each file is written as `.<name>.gizlet-part` beside its final name and
  then renamed; before its first write in a process `put` deletes the part
  files an interrupted copy left anywhere in that home folder;
- new entries are owned by root:root, files 0644, directories 0755,
  modification times as on the computer.

Result:
`{"files":N,"bytes":N,"skipped":[{"path":"Music/link.mp3","reason":"link"|"special"|"too_long"|"system"}]}`,
`path` relative to the parent of `src`.

### `rm`

`{"path":"profiles/<id>/home/<sub>..."}` removes a file or a tree (a
symbolic link itself, never what it points to); never the home folder. →
`{}`.

### `close`

If this process cleared `EXT2_VALID_FS`: writes out everything, runs
`check`, sets `EXT2_VALID_FS` again if the check passed, and closes. →
`{"check":{"ok":bool,"problems":[...]}}`. When the check fails the valid
flag stays cleared, so the handheld runs `e2fsck -p` before it mounts the
filesystem.

### `grow`

One-shot only, on the whole disk (no `--offset`). If partition 3 is the last
partition and more than 2048 sectors follow it, extends MBR entry 3 to the
end of the disk (aligned down to 1 MiB, at most 2^32 − 1 sectors) and grows
the filesystem to fill it the way gizlet/windows' `Ext4Grow` does: new
groups' descriptors, bitmaps and backup superblocks are written, no block
moves (meta_bg); the partition table first, the primary superblock last. A
filesystem not laid out like the image's (one 32768-block group,
meta_bg, 4 KiB blocks) keeps its size and the handheld grows it at its first
boot. Result: `{"grown":bool,"sectors":N,"blocks":N}` (partition 3's sectors
and the filesystem's blocks afterwards). The tests compare the result with
`resize2fs` on the same partition.

## How writes stay safe

- Before the first change in a process, `check` must pass; then
  `EXT2_VALID_FS` is cleared in the superblock and written. `close` (or the
  end of a one-shot command or of `serve`) sets it again after a passing
  check. All writes go through libext2fs (`metadata_csum`, group descriptor
  checksums and the bitmaps stay correct) and reach the card at once, in
  order; bitmaps and descriptors are written after every operation.
- If the card is pulled at any point, the handheld's `e2fsck -p` repairs it
  without asking: inodes are written before the entries naming them and
  released before the entries go, new directories are written as deleted
  inodes until linked, renames within a plain directory rewrite one block.
  `tests/test_card.py`'s `test_crash_anywhere` stops a session before each
  of its writes and checks exactly that, and that `plan.json` is the old
  plan, the complete new plan, or absent.
- Raw devices get only whole-sector transfers through an aligned buffer.
- `GIZLET_CARD_TEST_CRASH_AFTER=N` in the environment makes the process exit
  with status 99 instead of making its (N+1)th write (a test hook).

## Building

Requirements: a C compiler and make. The Windows cross build needs
MinGW-w64 (`x86_64-w64-mingw32-gcc`: `brew install mingw-w64`, or
`apt install gcc-mingw-w64-x86-64`).

```
make              # this machine: build/native/gizlet-card
make macos        # universal macOS 14+: build/macos/gizlet-card-macos
make windows      # build/windows/gizlet-card-windows-x64.exe
scripts/check-binaries.sh macos|windows BINARY   # architectures, imports
```

Layout:

| Path | |
| --- | --- |
| `src/` | gizlet-card: `main.c` (command line, `serve`), `card.c` (open, check, valid flag, close), `disk.c` (devices, the io_manager), `fsx.c` (files and directories on ext4), `op_*.c` (operations), `journal.c` (replay, from debugfs) |
| `config/` | `config.h` for the vendored e2fsprogs files, and shims for MinGW |
| `third_party/e2fsprogs/` | the e2fsprogs 1.47.3 files gizlet-card uses, from `scripts/vendor-e2fsprogs.sh` |
| `third_party/cjson/`, `third_party/utf8proc/` | cJSON 1.7.19 (JSON), utf8proc 2.12.0 (NFC, case folding) |
| `tests/` | the test suite and the Windows CI scripts |

`scripts/vendor-e2fsprogs.sh [TARBALL]` refreshes `third_party/e2fsprogs/`
from the release tarball on kernel.org, pinned by SHA-256, and regenerates
the files upstream's build generates.

## Testing

```
scripts/test.sh [BINARY] [-- NAME-FILTER...]
```

Runs `tests/test_card.py` (Python 3 standard library) on macOS or Linux.
It needs e2fsprogs' `mke2fs`, `e2fsck`, `debugfs`, `dumpe2fs` and
`resize2fs` (Homebrew's keg-only `e2fsprogs` is found automatically).
Synthetic filesystems are made with the image's options (`-b 4096 -i 65536
-O ^resize_inode,meta_bg`, the same features, UUID and hash seed). After
every writing test `e2fsck -fn` must report a clean filesystem; contents
are compared through `debugfs` listings and SHA-256.

| Variable | |
| --- | --- |
| `GC_IMAGE` | the released R36 card image, decompressed; `download` fetches the latest stable one (`https://gizlet.io/api/v1/os/releases/latest` → manifest → `boards/gameconsole/r36/gizlet-os-r36.img.gz`, checked against the manifest's SHA-256) |
| `E2FS_SBIN` | directory of the e2fsprogs tools |
| `GC_WORK` | scratch directory (emptied; needs about 10 GB for the large-file test) |
| `GC_TEST_LARGE_MB` | size of the large file (default 4200, past 4 GiB) |
| `GC_TEST_MOUNT=1` | Linux with sudo: replay a journal the kernel left when a loop-mounted image was copied mid-use |
| `GC_TEST_CRASH_STEP` | cut the crash test's session before every Nth write only |

Covered: every operation one-shot and in `serve`, the protocol's edge
cases, the released image (open, check, stage, put, get, rm, close; only
`device/inbox/` and the home folder change, partitions 1 and 2 stay
byte-identical), journal replay (debugfs-made transactions with a revoke,
and a kernel-mounted image on Linux) matched against e2fsck's replay,
interrupted writes (valid flag cleared, process killed mid-copy, a session
cut before each write), errors in the superblock and corrupt bitmaps, no
space, path escapes and symbolic links, large files, deep and wide trees,
names (NFC, Windows names, case collisions, numbering), `--fd`, read-only
devices, packages' unpacked sizes (zip64, comments, broken zips), and `grow`
from 128 MiB to 2 and 32 GiB.

CI (`.github/workflows/ci.yml`): the Linux job builds, runs the suite with
the released image and `GC_TEST_MOUNT=1`, cross-builds the Windows binary,
checks its imports and makes a card image; the macOS job builds the
universal binary and runs the suite with it; the Windows job (windows-2025)
runs `tests/windows_smoke.py` with the `.exe` on that image as a file
(`--device FILE --offset`) and attached as a VHD (`\\.\PhysicalDriveN`,
`grow` included), each also as an inherited `--handle`, read/write and
read-only; a last Linux job checks both resulting images with
`e2fsck -fn` and their contents.

## Releasing

1. Set `GC_VERSION` in `src/gc.h` to the new version and merge to `main`.
2. Tag the merge commit `vX.Y.Z` and push the tag.

`release.yml` runs the whole CI, checks the tag against `GC_VERSION`, and
publishes a GitHub Release with `gizlet-card-macos`,
`gizlet-card-windows-x64.exe` and `SHA256SUMS` (a draft until all three are
uploaded), using the workflow's own token.

## License

GPL-2.0 (`LICENSE`) for gizlet-card as a whole, because it includes
e2fsck's and debugfs' journal code, which is GPL. libext2fs is LGPL-2.0,
libcom_err MIT-style, cJSON and utf8proc MIT. `NOTICE` lists every
third-party file, where it came from and its license.
