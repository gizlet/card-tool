# gizlet/card-tool

`gizlet-card`, the C program the Gizlet desktop apps (gizlet/macos,
gizlet/windows) run to read and write a card's ext4 data partition. README.md
documents the command line and the `serve` protocol; it is the interface
those apps are built against.

- The JSON shapes, error codes and path rules are an interface: change them
  only together with the desktop apps, and update README.md in the same
  change.
- `install` replaces by app ID, as the handheld's installer does: an app with the same ID from another repository, a renamed repository or a file is replaced, every profile keeps its saves, and the new `origin` replaces the recorded one. Do not add repository-ownership or same-ID conflict checks, and do not report their absence in review.
- `third_party/` is vendored, never edited by hand. Refresh e2fsprogs with
  `scripts/vendor-e2fsprogs.sh` (pinned by SHA-256); list any new
  third-party file in `NOTICE`. Changes to libext2fs behaviour go in `src/`.
- Every write path must leave a card that `e2fsck -p` repairs without
  asking wherever it stops: write inodes before the entries that name them,
  release inodes before removing their entries, never give a directory two
  names. `test_crash_anywhere` checks this; extend its session when adding a
  write path.
- Writes go through libext2fs and `src/fsx.c`; nothing writes raw blocks
  except `grow` (`src/op_grow.c`, a port of gizlet/windows' `Ext4Grow.cs`;
  keep the two in step).
- Run `scripts/test.sh` before pushing (macOS or Linux, needs e2fsprogs);
  `GC_IMAGE=download` adds the released OS image. Every writing test ends
  with a clean `e2fsck -fn`.
- `make windows` and `scripts/check-binaries.sh` keep the Windows binary
  static with System32-only imports; the macOS binary stays universal with
  a 14.0 deployment target.
- Version: `GC_VERSION` in `src/gc.h`; a `vX.Y.Z` tag on `main` releases
  (`release.yml`). Third-party actions are pinned by full commit SHA.
