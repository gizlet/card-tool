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
`GIZLETBOOT` (`0x0e`), partition 2 the SquashFS system (`0x83`), partition 3
the ext4 data/system-state filesystem (`0x83`, labeled `GIZLETDATA` on
3-partition cards or `GIZLETVAR` on `storage-v2` 4-partition cards; UUID
`cef58f4f-a7a3-40ac-9cb3-bd8d89aab65f`, 4 KiB blocks, `meta_bg` without
`resize_inode`, `metadata_csum`, journal). On 3-partition cards MBR entry 4
is all zeros; on `storage-v2` 4-partition cards MBR entry 4 is the exFAT
user data partition `GIZLETDATA` (type `0x07`, starting at or after the end
of partition 3 and fitting within the disk).
Partition 3 starts where MBR entry 3 says (LBA 688128 in today's images).
`gizlet-card` writes only these places in it: `device/inbox/` (`stage`),
`profiles/<id>/home/` (`put`, `rm`), for `install` and `uninstall`
`device/packages/apps/`, `device/packages/runtimes/`, `device/store/origins.json`
and `pending.json`, and the stars files (`profiles/<id>/launcher/inbox-stars`,
`device/inbox-stars`), and for `asset_add` and `asset_remove` an already
installed package under `device/packages/{apps,services}/<id>/` and
`device/store/origins.json`; the rest it reads or leaves alone (and writes
to partition 3 are windowed to partition 3 so partition 4 is never modified;
only `grow --create-exfat-p4` writes partition 4).

## Command line

```
gizlet-card [--device PATH | --fd N | --handle N] [--offset BYTES] [--any-uuid] COMMAND [JSON]
gizlet-card [--device PATH | --fd N | --handle N] [--any-uuid] grow [--target-bytes BYTES] [--create-exfat-p4] [JSON]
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
- `--target-bytes BYTES` (`grow` only): cap partition 3 growth to at most
  `BYTES` (aligned down to 1 MiB; at least 1 MiB). May be passed before or
  after `grow`, or as `"target_bytes"` in `grow`'s JSON argument.
- `--create-exfat-p4` (`grow` only, requires `--target-bytes`): create MBR
  partition 4 (`0x07`) after partition 3 filling the rest of the disk and
  format it as exFAT labeled `GIZLETDATA` with an empty `apps/` and
  `shared/launcher/README.md`. May also be passed as `"create_exfat_p4": true` in `grow`'s
  JSON argument.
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
  object gets a response with `"id":null`. The operation's arguments are
  the request's other members, so no operation requires an argument named
  `id` (`install`, `uninstall`, `asset_add` and `asset_remove` take the
  package ID as `app`; `asset_add` and `asset_remove` also accept a string
  `id` when `app` is omitted, e.g. in one-shot mode).
- Progress events come only in `serve`, from `stage`, `install`, `asset_add`,
  `get` and `put`, at most four a second plus one at the end; `done` never
  exceeds `total`.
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
`free` in bytes; `verify` adds `offset` in bytes.

| Code | Meaning |
| --- | --- |
| `forbidden` | a path outside the home folders, a symbolic link in a path, the home folder itself for `rm`, a read-only card, or a journal to replay on a read-only card |
| `not_found` | the path, host file or device does not exist |
| `exists` | `get`'s destination exists, or a name is taken |
| `no_space` | not enough free space; nothing was written |
| `interrupted` | the card's last desktop write was cut short (writes refused), or the operation was stopped by a signal |
| `fs_errors` | the filesystem has errors (writes refused), or the check after writing failed |
| `unsupported` | an unknown operation or ext4 feature, an external journal, `grow` in `serve`, `--fd` on Windows, `--handle` elsewhere, a service for `install` or `uninstall`, a directory block too full to rename in one write |
| `checksum` | a host file's size or SHA-256 differs from the request, changed while it was copied, or read back wrong from the card; a package file that does not inflate to its size or match `CHECKSUMS`; a Schema 4/5 asset's `size` or `sha256` differs from `manifest.json` |
| `reuse_invalid` | `install`: a companion asset requested with `"reuse": true` (and no fallback `src`/`inbox`) cannot be reused from the card (app not installed, `manifest.json`/`origins.json` asset mismatch, missing/corrupt `.gizlet/assets/<name>.CHECKSUMS` or file, or link count at `EXT2_LINK_MAX`); nothing was written |
| `asset_required` | `asset_remove`: the named asset slot is marked `required: true` in `manifest.json` and cannot be removed; nothing was written |
| `target` | `install`: the package is built for a target the card's handheld does not run, or is a dynamically linked musl program |
| `tier` | `install`: a `full`-tier package for a `lite` card |
| `origin` | not given since 0.3.1, which replaces an app whatever it came from; 0.3.0 and earlier gave it for an installed app from another repository, or from a file |
| `invalid` | malformed arguments, not a Gizlet data filesystem, a filesystem larger than its partition, a `--handle` that is not an open file or disk; a package the handheld refuses (its zip or manifest), or one that holds another app |
| `verify` | `grow`: a block written to the card read back differently after syncing (`offset` is the byte offset on the disk), indicating a failing or fake-capacity card |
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
start) and the disk, and that libext2fs supports every feature flag. When
an MBR is present at sector 0 and `--offset` matches partition 3, `open`
validates all partition entries (rejecting malformed type-0 entries,
out-of-bounds partitions, and overlaps with `invalid`) and accepts both
3-partition cards (entry 4 all zeros) and 4-partition `storage-v2` cards
(entry 4 type `0x07`, starting at or after the end of partition 3). When the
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
 "packages":[{"kind":"app","id":"io.gizlet.hello","manifest":{...},"installed_assets":["common"],"bytes":N},
             {"kind":"runtime","id":"io.gizlet.rt","manifest":{...},"bytes":N,"origin":{...},"dependents":["io.gizlet.hello"]}],
 "origins":{...},
 "info":{...} | null,
 "plan":{...} | null,
 "results":{...} | null,
 "inbox":[{"name":"plan.json","bytes":N},
          {"name":"io.gizlet.hello-0.1.0-aarch64-unknown-linux-gnu-lite.gzl","bytes":N,
           "unpacked_bytes":N,"unpacked_entries":N}],
 "profiles":[{"id":"0123456789abcdef","name":"Xiao Ming"}],
 "boot_profile":"0123456789abcdef" | null}
```

- `packages`: every `device/packages/apps/<id>/`,
  `device/packages/services/<id>/`, and `device/packages/runtimes/<id>/`
  directory whose `manifest.json` parses as a JSON object, in name order,
  apps then services then runtimes; `manifest` is that file as is (including
  Schema 5 `assets[]` slot declarations);
  `bytes` the size of every file in the folder (what uninstalling frees).
  An app or service whose `manifest.json` declares `assets` (Schema 4 or 5)
  or that holds `.gizlet/assets/<name>.CHECKSUMS` files also carries
  `installed_assets`, the sorted names of hosted `.gzla` asset slots
  currently installed on the card (empty `[]` when none are installed yet).
  A runtime package also carries `dependents` (sorted IDs of installed apps
  and services that reference it directly or transitively) and, when
  `origin.json` exists inside its folder, `origin`.
- `origins`: `device/store/origins.json` (apps and services), or `{}`.
- `info`, `plan`, `results`: `device/info.json`,
  `device/inbox/plan.json`, `device/inbox/results.json`, or `null` when
  missing or not JSON.
- `inbox`: every entry of `device/inbox/` (directories with the total size
  of their files). A regular file named `*.gzl` or `*.gzla` (a handheld
  package or companion asset pack, both zips)
  also has `unpacked_bytes`, the sum of its entries' uncompressed sizes, and
  `unpacked_entries`, how many entries (files and directories) it has, both
  from its central directory (zip64 included), so the desktop can tell what
  installing it takes without the package. They are left out when the file
  is not a single-disk zip whose end record (and comment) closes the file.
- `profiles`: directories of `profiles/` that hold a `profile.ini`, with the
  value of its `name = ...` line (`""` without one).
- `boot_profile`: the profile the handheld mounts at its next start, which
  `install`'s `favorite` stars on: the one `device/boot-profile` names
  (read whole and trimmed; 16 lowercase hex digits, with a
  `profiles/<id>/profile.ini`), else the oldest by `profile.ini`'s
  `created` (ties by ID); `null` with no profile.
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
   `results.json`; `plan.schema` (when given) is `1`, `2` or `3`; every
   `install` in the plan names one of `files` with the same `size` and
   `sha256`, and for `schema >= 2` may also carry `assets` (up to 8 entries
   of `{"name","mount"?,"size","sha256","file"?,"reuse"?}`), where every
   entry with `!reuse` (and any entry that also supplies `file`) names a
   `*.gzla` in `files` with matching `size` and `sha256`; for `schema: 3`,
   changes may also use `op: "asset_add"` (carrying `name`, optional
   `mount`, `size`, `sha256`, and a `*.gzla` `file` in `files`, either flat
   or inside an `asset` object) and `op: "asset_remove"` (carrying `name`);
   every `system` names one of `dirs`. Directories may hold only regular
   files and directories.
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

### `install`

```json
{"app": "io.gizlet.hello",
 "src": "/host/io.gizlet.hello-1.0.0-aarch64-unknown-linux-gnu-lite.gzl",
 "size": N, "sha256": "<64 hex digits>",
 "assets": [
   {"name": "common", "mount": "assets", "size": N, "sha256": "<64 hex digits>",
    "src": "/host/io.gizlet.hello-assets-common.gzla", "reuse": true}
 ],
 "origin": {"repo": "github.com/gizlet/hello", "repository_id": N, "channel": "stable"},
 "favorite": true}
```

Installs or updates an app (including Schema 4 split-asset apps and Schema 5
asset-slot apps with companion `.gzla` packs) or runtime (`kind = "runtime"`
in Schema 3) on
the card, as the handheld's own installer does it: gizlet/os
`gizlet inbox apply`, which runs `Store::install_local` and
`Library::install_as` (`launcher/src/inbox.rs`, `store.rs`, `apps.rs`).
It writes the same files through the same intermediate names, so if the
write is cut short, the handheld's own recovery finishes it at the next
start: the package is then exactly the old version or the new one, with
the matching origin.

- `app`: the package's ID. (Not `id`: in `serve` the request's `id` is its
  number.)
- `src`: the package on the computer; or `inbox` instead: the name of a
  package already in `device/inbox/`, which stays there (the next `stage`
  drops it from the plan).
- `size`, `sha256`: the package's (hex in either case; the origin records
  it in lower case).
- `assets`: optional array (required for Schema 4, forbidden for Schemas
  1–3, optional for Schema 5; up to 8 entries). For Schema 4 it names all
  companion `.gzla` asset packs in the exact order declared in
  `manifest.json`. For Schema 5 it names only the hosted (`download: true`)
  `.gzla` slots to install: every required hosted slot (`download: true` and
  `required: true`) must be present, optional (`required: false`) hosted
  slots may be omitted (or passed with `reuse: true` on update to keep
  already-installed DLCs), and `download: false` slots must not be supplied:
  - `name`: `^[a-z0-9][a-z0-9._-]{0,31}$` (no `..`), unique across `assets`.
  - `mount`: optional normalized relative POSIX subpath inside the app
    folder (default `""`, at most 200 bytes, no control characters, no
    leading/trailing `/`, `..`, `\`, `:`, or `.gizlet`/`.gizlet/*`).
  - `size`, `sha256`: the `.gzla` file's byte length and 64-hex SHA-256.
  - `src`, `inbox`, `reuse`: at least one must be given; `src` (host `.gzla`
    path) and `inbox` (`*.gzla` filename in `device/inbox/`) are mutually
    exclusive. When `"reuse": true`, `gizlet-card` verifies the currently
    installed app's matching asset record (`manifest.json` and, when
    present, `origins.json`) and every file listed in its
    `.gizlet/assets/<name>.CHECKSUMS` (excluding `asset.json`) on disk via
    SHA-256, and hard-links the existing ext4 inodes into the new staging
    folder without rewriting any data blocks (`i_links_count` is incremented
    on disk before linking, then decremented back when `.old-<id>` is
    removed). If on-card verification fails (or `i_links_count` reaches
    `EXT2_LINK_MAX`), it falls back to `src`/`inbox` when supplied, or
    aborts before writing with error code `reuse_invalid`.
- `origin`: the Store repository it comes from (`repo` `github.com/<owner>/<repo>`
  or `gizlet.io/<owner>/<slug>`, optional `repository_id`, optional `tag` /
  `category`, `channel` `stable` or `dev`), or `null` (or left out) for a
  package from a file. For Schema 4/5 apps, `origins.json` and `pending.json`
  also persist `assets: [{"name","mount","size","sha256"}]` for the hosted
  assets actually installed, in `manifest.json` order (omitted when none are
  installed so single-package and unhosted-only `origins.json` entries stay
  unchanged).
- `favorite`: star an app on Home (left out: `false`; ignored for runtimes).

Result: `{"id":"io.gizlet.hello","version":"1.0.0","files":N,"bytes":N,"replaced":"0.9.0"|null,"starred":bool}`:
the files in the installed package (including mounted asset files and
`.gizlet/assets/<name>.CHECKSUMS`) and their bytes, the version it replaced
(`null` when none was installed, or the installed one did not load), and
whether it is starred. Progress covers hashing archives, verifying files
(including reused on-card files) and writing new files.

Every check runs before the first write; a refused install writes nothing.

1. The package's size and SHA-256 (`checksum`; `not_found` when it is
   missing).
2. The zip, as `apps.rs` `entries` reads it (`invalid`): no split archive or
   ZIP64; at most 20 000 entries and a 16 MiB central directory; no
   encrypted entry (flags `0x41`); names UTF-8 with flag `0x800`, else
   ASCII; no Unicode Path extra field (`0x7075`); no empty, `/`-leading,
   `.` or `..` part, `\`, `:` or NUL in a name; Unix modes (when
   version-made-by's high byte is 3) only of files and folders, never
   setuid or setgid; methods 0 or 8 for files; no two names the same under
   Rust's `to_lowercase`; no file that is also a folder (ASCII case
   ignored); at most 8 GiB unpacked (4 GiB combined for Schema 4); a
   `manifest.json` of at most 64 KiB and a `CHECKSUMS` of at most 4 MiB.
3. `manifest.json`, as `Manifest::parse` reads it (serde_json; schemas 1, 2,
   3, 4 and 5, kinds `app`, `service`, and `runtime`): its `id` is `app`
   (`invalid`); a service is `unsupported` (services still go through the
   inbox); `schema: 4` and `schema: 5` are allowed only for `app` and
   `service` (never `runtime`) and require 1 to 8 `assets` entries
   (`assets` is forbidden on schemas 1–3). Schema 4 requires exact 1-to-1
   matching of the request's `assets` in order, `name`, normalized `mount`,
   `size` and `sha256`. Schema 5 accepts per-slot `kind` (`"dir"` default
   or `"file"`, where `"file"` requires non-empty `mount` and
   `download: false`), `download`
   (`true` default; `size`/`sha256` required when `true` and forbidden when
   `false`), `required` (`true` default), `title`, `titles`, and `detect`
   (up to 4 rule objects), requires non-overlapping mounts among locally
   mountable slots (`download: false` or declaring `detect`), and matches
   request `assets` against declared `download: true` slots (requiring all
   `download: true && required: true` slots). Runtimes must declare `rootfs`
   and may omit `entry`; schema 3–5 apps with `runner` may omit `entry`;
   `payload` and `mount_names` components are validated; `runner` and
   `runtimes` dependencies are validated; its `target` must run on the card
   (`target`): the first of `device/info.json`'s `targets`,
   `aarch64-unknown-linux-gnu` without one, or a static musl build for the
   same CPU; tier `full` needs a `full` card (`tier`; `device/info.json`'s
   `tier`, `lite` without one).
4. Every file, inflated and hashed as unpacking would: each local header
   names its entry (`invalid`), each file inflates to exactly its size
   (`checksum`), and `CHECKSUMS` (`<hex>  <path>` lines, every file but
   itself listed once) matches them (`checksum`); `rootfs`, `payload`,
   `settings` (Schema 4/5) and native binary `entry` (no `runner`) exist as
   files in the code `.gzl` (`invalid`); for Schema 4/5 apps with `runner`
   and no `payload`, `entry` may live in the code `.gzl`, in any mounted
   `.gzla`, or (Schema 5) equal a `download: false && kind: "file"` slot's
   `mount` or lie under a `download: false && kind: "dir"` slot's `mount`;
   a musl entry file present in the package with a program interpreter is
   refused (`target`). For Schema 4/5, every `.gzla` is checked by the same
   zip and `CHECKSUMS` rules plus root `asset.json` (`schema: 1`, matching
   `id`, `name`, and `mount`; `version`, `target` and `tier` forbidden), no
   `manifest.json` anywhere, no `.gizlet/` entries (also forbidden in Schema
   4/5 code `.gzl`), combined entries ≤ 20 000, combined unpacked bytes ≤
   4 GiB, pairwise path disjointness (case-insensitive) across code `.gzl`
   and all mounted `.gzla` paths, and disjointness from non-empty
   `download: false` slot mounts. `asset.json` and `CHECKSUMS` from `.gzla`
   are not unpacked into `<mount>/`; each `.gzla`'s `CHECKSUMS` is stored at
   `.gizlet/assets/<name>.CHECKSUMS` (mode 0644).
5. Not installed as another kind in `device/packages/{apps,services,runtimes}/`
   (`invalid`).
6. Nothing about where the installed version came from: an app or runtime
   with the same ID from another `repo`, a new repository at a renamed one's
   path or a file is replaced, as the handheld's own installer (Gizlet OS
   0.6.4 and later) replaces it. Every profile keeps its saves, and
   `origin`, when given, replaces the recorded one.
7. Space for every file and folder written, with the old version still
   there (`no_space`); hard-linked reused asset files take zero new data
   blocks.
8. Room, in the directory blocks involved, for the renames below to be one
   block write each (`unsupported`; only a nearly full block refuses).

Then, with the valid flag cleared:

1. Recovery, as `Library::recover` does it for `device/packages/apps/` and
   `device/packages/runtimes/` (`.install-*` and `.remove-*` deleted;
   `.old-<id>` deleted beside `<id>`, else renamed back) and as `Store::recover`
   does it for `device/store/pending.json` (the origin it names recorded if
   that package's install stamp changed — into `origins.json` for apps and
   services or `runtimes/<id>/origin.json` for runtimes — then the file
   deleted). Services are left to the handheld.
2. `device/store/pending.json`: `{"id","origin","before","runtime"}`, the
   origin the package takes once installed, the install stamp of the version
   installed now (`"<secs>.<nanos>"`, its `manifest.json`'s mtime) or `null`,
   and whether the package is a runtime.
3. The package unpacked into `device/packages/{apps,runtimes}/.install-gizlet-card`,
   each file's SHA-256 checked again as it is written (`checksum`, and the
   folder deleted).
4. `<id>` renamed to `.old-<id>`, the staging folder renamed to `<id>`,
   `.old-<id>` deleted.
5. For apps, `device/store/origins.json`: `<id>`'s origin set (`repo`, the
   previous origin's `category` and unknown fields when the repository is the
   same, `repository_id`, `version`, `tag` `v<version>`, `sha256`, `channel`,
   and for Schema 4 `assets`),
   or removed for a package from a file; written only when it has or had one.
   For runtimes, `device/packages/runtimes/<id>/origin.json` written with
   mode 0644 (or removed for a local package). Then `pending.json` deleted.
6. With `favorite` (for apps), `<id>` added once to `inbox-stars` in
   `profiles/<p>/launcher/`, `<p>` being `boot_profile` (see `info`), or
   in `device/` when the card has no profile.

The package's folders are created 0755, files 0755 when the zip's mode
has an execute bit (the manifest's entry always when present) and 0644
otherwise, `device/packages/`, `device/packages/apps/` and
`device/packages/runtimes/`, when the card has none yet, 0711,
`device/store/` and `profiles/<p>/launcher/` 0700, `origins.json`,
`pending.json` and `inbox-stars` 0600, and runtime `origin.json` 0644, all
root's: what the installer of a Gizlet OS where apps no longer run as root
leaves (older ones leave package folders 0700, which a newer one changes
at boot). No user ID is allocated and no save folder made; the handheld
does both at its next boot. JSON is written as serde_json writes it
(`origins.json` and runtime `origin.json` pretty-printed, sorted keys;
`pending.json` compact), and the files above are replaced as the launcher's
`write_atomic` replaces them (`<stem>.<pid>.tmp`, then renamed over).
Times are the current time to the nanosecond; the new `manifest.json`'s
mtime, the install stamp, is moved forward by 1 ns if it would equal the
old one's.

### `uninstall`

`{"app":"io.gizlet.hello"}` (with optional `"kind":"app"|"runtime"`) →
`{"removed":true}`, or `{"removed":false}` when it is not installed (nothing
written). A service is `unsupported`; a runtime still referenced (directly or
transitively) by any installed app or service is `invalid`; a package whose
manifest does not load is `invalid` (the handheld's `gizlet uninstall` cannot
remove it either). After the recovery above, the package's folder is renamed to
`.remove-<id>-gizlet-card`, for apps `origins.json` is written without `<id>`
(created as `{}` when missing), and the folder is deleted. Uninstalling an app
does not remove runtimes under `device/packages/runtimes/` that become
unreferenced; remove unused runtimes explicitly with `uninstall`. The data each
profile keeps for the app (`profiles/*/apps/<id>/`) stays, as on the handheld.

### `asset_add`

```json
{"app": "io.gizlet.pm-gta-sa",
 "asset": {
   "name": "zh-patch",
   "mount": "patches/zh",
   "size": 12582912,
   "sha256": "<64 hex digits>",
   "src": "/tmp/zh-patch.gzla"
 }}
```

Installs or replaces a single hosted (`download: true`) `.gzla` asset pack
into an already installed Schema 4 or Schema 5 app or service under
`device/packages/{apps,services}/<id>/`, and syncs `device/store/origins.json`
when that package has a Store origin.

- `app`: the installed package's ID (when `app` is omitted, a string `id`
  is accepted as an alias for one-shot or non-numeric callers).
- `asset`: object describing the `.gzla` pack:
  - `name`, `mount` (optional, default `""`), `size`, `sha256`: must match
    the corresponding `download: true` slot in the installed `manifest.json`
    (`not_found` when the package or slot is missing, `invalid` for
    `download: false` or mount mismatch, `checksum` for `size`/`sha256`
    mismatch).
  - `src` (host path), `path` (alias for `src`), or `inbox` (`*.gzla` in
    `device/inbox/`): exactly one must be given.

Every check runs before the first write: `.gzla` size/SHA-256, zip and
`CHECKSUMS` integrity, root `asset.json` (Schema 1 matching `id`, `name`,
and `mount`), combined entry/size limits (20 000 entries, 4 GiB unpacked),
case-insensitive collision checks against code files, other installed
assets, and `download: false` slot mounts, plus free space and directory
block room. When replacing or resuming an interrupted `asset_add`, existing
files owned by that slot whose mode, size, and SHA-256 already match are
kept in place without rewriting blocks, stale files and now-empty parent
directories are removed, `.gizlet/assets/.adding-<name>.CHECKSUMS` is
written first and atomically published to `.gizlet/assets/<name>.CHECKSUMS`
in one block write (`dirblk_rename` or `dirblk_swap`), and `origins.json`
is updated in `manifest.json` order.

Result: `{"id":"io.gizlet.pm-gta-sa","name":"zh-patch","mount":"patches/zh","files":N,"bytes":N,"replaced":bool}`
(`files` and `bytes` count the mounted asset files plus
`.gizlet/assets/<name>.CHECKSUMS`). Emits progress events in `serve`.

### `asset_remove`

```json
{"app": "io.gizlet.pm-gta-sa", "name": "zh-patch"}
```

Removes an installed optional (`required: false`, `download: true`) hosted
asset pack from an installed app or service under
`device/packages/{apps,services}/<id>/`, keeping the base package, other
assets, and every profile's saves intact.

- `app`: the installed package's ID (or string `id` when `app` is omitted).
- `name`: asset slot name declared in the installed `manifest.json`.
  Returns `not_found` when the package or slot is missing, `asset_required`
  when the slot has `required: true`, and `invalid` for `download: false`.

When the slot is not installed on disk, writes nothing (unless cleaning a
stale `origins.json` asset record) and returns
`{"id":"...","name":"...","removed":false,"files":0,"bytes":0}`.
Otherwise, validates every path in `.gizlet/assets/<name>.CHECKSUMS`
against path-safety rules and verifies none overlaps code files or other
installed assets, drops the asset from `origins.json` first, unlinks every
regular file listed in `.CHECKSUMS` (releasing inodes before unlinking),
removes now-empty parent directories up to `<pkg_dir>` (never removing
`<pkg_dir>` or `.gizlet`), and removes `.gizlet/assets/<name>.CHECKSUMS`.

Result: `{"id":"io.gizlet.pm-gta-sa","name":"zh-patch","removed":true,"files":N,"bytes":N}`.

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
- new entries are owned by the home user and group, 1000:1000, folders
  2770 (setgid) and files 0660, as a Gizlet OS where apps no longer run as
  root keeps every profile's home folder (a handheld that still runs apps
  as root reads and writes them as before); modification times as on the
  computer.

Result:
`{"files":N,"bytes":N,"skipped":[{"path":"Music/link.mp3","reason":"link"|"special"|"too_long"|"system"}]}`,
`path` relative to the parent of `src`.

### `rm`

`{"path":"profiles/<id>/home/<sub>..."}` removes a file or a tree (a
symbolic link itself, never what it points to); never the home folder. →
`{}`.

### `close`

If this process cleared `EXT2_VALID_FS`: writes out everything, runs
`check`, sets `EXT2_VALID_FS` again if the check passed and no write operation
failed with a filesystem or I/O error, and closes. →
`{"check":{"ok":bool,"problems":[...]}}`. When the check fails or a write
operation failed with a filesystem or I/O error, the valid flag stays cleared,
so the handheld runs `e2fsck -p` before it mounts the filesystem.

### `grow`

One-shot only, on the whole disk (no `--offset`). Validates the MBR first
(rejecting malformed, out-of-bounds, or overlapping partition entries with
`invalid`).

Without options (legacy 3-partition layout): if partition 3 is the last
partition and more than 2048 sectors follow it, extends MBR entry 3 to the
end of the disk (aligned down to 1 MiB, at most 2^32 − 1 sectors) and grows
the filesystem to fill it the way gizlet/windows' `Ext4Grow` does: new
groups' descriptors, bitmaps and backup superblocks are written, no block
moves (meta_bg); the partition table first, the primary superblock last. A
filesystem not laid out like the image's (one 32768-block group,
meta_bg, 4 KiB blocks) keeps its size and the handheld grows it at its first
boot. After syncing, `grow` reads back the MBR and every metadata block it
wrote (in ascending offset order) and fails with `verify` (and `offset`) if
any block does not match. Result: `{"grown":bool,"sectors":N,"blocks":N}`
(partition 3's sectors and the filesystem's blocks afterwards).

Optional arguments (passed via CLI flags `--target-bytes BYTES` /
`--create-exfat-p4` or via `grow`'s JSON object
`{"target_bytes":N,"create_exfat_p4":true}`):

- `target_bytes`: cap partition 3's size to at most `N` bytes (at least
  1 MiB; partition end aligned down to 1 MiB, never shrinking an already
  larger partition 3), so desktop apps writing a `storage-v2` image can grow
  partition 3 to `target_p3_mib` instead of filling the whole disk.
- `create_exfat_p4` (boolean, requires `target_bytes`): after growing
  partition 3 (if needed) and verifying it, formats the remaining space from
  the 1 MiB-aligned end of partition 3 to the 1 MiB-aligned end of the disk
  (requiring at least 16 MiB, else failing before any write with `no_space`)
  as an exFAT filesystem labeled `GIZLETDATA` (unique random volume serial,
  standard 5836-byte compressed Up-case table, Main + Backup boot regions,
  an empty root `apps/`, and `shared/launcher/README.md`), syncs and verifies every
  written metadata region, then publishes MBR entry 4 (type `0x07`) and
  verifies sector 0. If a valid `0x07` partition 4 already exists, `grow`
  leaves both partitions untouched and reports `grown: false`,
  `p4_created: false`. Result adds `"p4_created":bool,"p4_start":N,"p4_sectors":N`.

The tests compare ext4 growth with `resize2fs` on the same partition and
verify exFAT partition 4 against the Microsoft exFAT specification plus
`fsck_exfat` (macOS) / `fsck.exfat` (Linux).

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
- A directory is renamed by rewriting the one block that holds its entry
  (a directory with two names, or none, is something `e2fsck -p` does not
  repair); an indexed (htree) directory is first made a plain one.
  `origins.json`, `pending.json` and `inbox-stars` are replaced by
  exchanging two entries' inodes in one block. `tests/test_install.py`
  stops `install` (an update) and `uninstall` before each of their writes,
  runs `e2fsck -p`, then the gizlet/os v0.7.2 launcher's own recovery
  (`gizlet list`, `gizlet store updates`), and checks that the app and its
  origin are exactly the old ones or the new ones. (An uninstall cut while
  `origins.json` is rewritten leaves the origin of the removed app, which
  nothing reads, as the handheld's own uninstall does.)
- Raw devices get only whole-sector transfers through an aligned buffer.
- `GIZLET_CARD_TEST_CRASH_AFTER=N` in the environment makes the process exit
  with status 99 instead of making its (N+1)th write (a test hook).
- `GIZLET_CARD_TEST_DROP_WRITES_FROM=N` in the environment (on image files
  only, never raw devices) silently drops writes reaching past byte `N`
  (a test hook for fake-capacity cards).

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
| `src/` | gizlet-card: `main.c` (command line, `serve`), `card.c` (MBR validation, open, check, valid flag, close), `disk.c` (devices, the io_manager), `fsx.c` (files and directories on ext4), `dirblk.c` (one directory block at a time), `op_*.c` (operations; `op_install.c` install and uninstall, `op_grow.c` partition 3 grow and partition 4 creation), `exfat.c` (pure-C exFAT formatter for partition 4), `zip.c` (packages, as the launcher reads them), `json.c` and `ustr.c` (JSON and strings as serde_json and Rust treat them), `journal.c` (replay, from debugfs) |
| `config/` | `config.h` for the vendored e2fsprogs files, and shims for MinGW |
| `third_party/e2fsprogs/` | the e2fsprogs 1.47.3 files gizlet-card uses, from `scripts/vendor-e2fsprogs.sh` |
| `third_party/cjson/`, `third_party/utf8proc/`, `third_party/miniz/` | cJSON 1.7.19 (JSON), utf8proc 2.12.0 (NFC, case folding), miniz 3.1.2 (only its inflate, `tinfl`) |
| `tests/` | the test suite and the Windows CI scripts |

`scripts/vendor-e2fsprogs.sh [TARBALL]` refreshes `third_party/e2fsprogs/`
from the release tarball on kernel.org, pinned by SHA-256, and regenerates
the files upstream's build generates.

## Testing

```
scripts/test.sh [BINARY] [-- NAME-FILTER...]
```

Runs `tests/test_card.py` and `tests/test_install.py` (Python 3 standard
library) on macOS or Linux.
It needs e2fsprogs' `mke2fs`, `e2fsck`, `debugfs`, `dumpe2fs` and
`resize2fs` (Homebrew's keg-only `e2fsprogs` is found automatically).
Synthetic filesystems are made with the image's options (`-b 4096 -i 65536
-O ^resize_inode,meta_bg`, the same features, UUID and hash seed). After
every writing test `e2fsck -fn` must report a clean filesystem; contents
are compared through `debugfs` listings and SHA-256.

| Variable | |
| --- | --- |
| `GC_IMAGE` | the released RK3326/R36 card image, decompressed; `download` fetches the latest stable one (`https://gizlet.io/api/v1/os/releases/latest` → manifest → `rockchip/rk3326` image, checked against the manifest's SHA-256) |
| `E2FS_SBIN` | directory of the e2fsprogs tools |
| `GC_WORK` | scratch directory (emptied; needs about 10 GB for the large-file test) |
| `GC_TEST_LARGE_MB` | size of the large file (default 4200, past 4 GiB) |
| `GC_TEST_MOUNT=1` | Linux with sudo: replay a journal the kernel left when a loop-mounted image was copied mid-use |
| `GC_TEST_CRASH_STEP` | cut the crash test's session before every Nth write only |
| `GIZLET_REF` | the reference for `install` and `uninstall`: `gizlet-cli` of the gizlet/os v0.7.2 launcher (`cargo build --bin gizlet-cli` in `launcher/`); without it those comparisons are skipped |
| `GC_STORE=1` | also install two packages downloaded from the Store (lights-on, rayui-gallery) |

`tests/test_install.py` makes each change twice from one card image: with
gizlet-card on the image, and with the reference's `gizlet inbox apply`
(under `umask 077`, `GIZLET_TARGET=aarch64-unknown-linux-gnu`) on a copy of
its files (`debugfs rdump`, with the manifests' nanosecond mtimes put
back), then requires the same tree: paths, contents, modes and, run as
root, owners (lock files, `*.tmp`, `device/info.json`, `device/cache/`, and
the inbox's own files aside). v0.5.1 makes every folder 0700, so the
reference's package folders are compared as 0755 and `device/packages/`,
`apps/` and `runtimes/` as 0711, the modes above. Cases: installs, updates
and uninstalls with and without an origin and with stars; the origin rules;
`origins.json` with unknown
fields, floats at serde_json's edges and an unparseable file; recovery of
a card cut mid-install (`.old-<id>`, `pending.json` in its sequence form,
stray staging folders); packages with every mode, folder and compression
variant; 65 packages both refuse, one per zip, `CHECKSUMS` and manifest
rule; Schema 3 runtimes, origins, cross-kind conflicts, and dependency-checked
runtime uninstall (uninstalling an app leaves unreferenced runtimes intact,
unlike the pinned v0.7.2 reference which still auto-GCs them, so the equivalence
test compares around the kept runtime and then uninstalls it explicitly);
the boot profile and the stars file rules; an indexed (htree) apps
folder; a package installed from `device/inbox/`; two Store packages. The
crash tests cut an app update, a runtime update, and an uninstall before each of their writes.

Covered: every operation one-shot and in `serve`, the protocol's edge
cases, the released image (grown to a larger disk, then open, check,
stage, put, get, rm, close; only `device/inbox/` and the home folder
change, partitions 1 and 2 stay byte-identical), journal replay
(debugfs-made transactions with a revoke, and a kernel-mounted image on
Linux) matched against e2fsck's replay,
interrupted writes (valid flag cleared, process killed mid-copy, a session
cut before each write), errors in the superblock and corrupt bitmaps, no
space, path escapes and symbolic links, large files, deep and wide trees,
names (NFC, Windows names, case collisions, numbering), `--fd`, read-only
devices, packages' unpacked sizes (zip64, comments, broken zips), `grow`
from 128 MiB to 2 and 32 GiB, and `install` and `uninstall` (above).

CI (`.github/workflows/ci.yml`): the Linux job builds, runs the suite with
the released image and `GC_TEST_MOUNT=1`, builds the reference (gizlet/os
v0.7.2's `gizlet-cli`, its cargo build cached) and runs
`tests/test_install.py` against it as root with `GC_STORE=1`, cross-builds the Windows binary,
checks its imports and makes a card image; the macOS job builds the
universal binary and runs the suite with it; the Windows job (windows-2025)
runs `tests/windows_smoke.py` (every operation, `install`, an update in
`serve` and `uninstall` included) with the `.exe` on that image as a file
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
