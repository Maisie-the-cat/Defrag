# Changelog

All notable changes to Universal Defrag are recorded here.

## Unreleased

### Storage-media detection (temp branch)

- SSD/NVMe/rotational detection for the device backing each file, via
  sysfs (`queue/rotational`, NVMe naming/transport, partition-to-disk
  mapping, dm/LVM/RAID slave walking; mixed/virtual/unknown labelled).
  Surfaced in `--check`, batch, GUI and `--report-json` output. Generic
  copy-and-rename is refused on solid-state media unless
  `--allow-solid-state` is passed; native handlers warn and run.
  Fake-sysfs unit tests cover NVMe, SATA SSD, HDD, mixed dm, loop and
  unknown devices.

### Filesystem handlers and analysis (P0–P3)

- Fixed ext4 `EXT4_IOC_MOVE_EXT` units (blocks, not bytes), with donor
  FIEMAP verification, immediate donor unlink, chunked moves and
  `moved_len` checking.
- Before/after extent verification for every handler; results are
  structured (improved / unchanged / refused / failed / dry-run).
- Native failure no longer silently falls back to the inode-changing
  generic copy: `--allow-generic-fallback` is required. The generic copy
  no longer uses `copy_file_range`, which could reflink-share the original
  fragmented extents.
- FIEMAP analysis v2: physically adjacent extents merged, ideal extent
  count, flags surfaced, `statfs.f_bsize` units, SEEK_DATA fallback
  labelled "data runs". Files at the ideal count are skipped unless
  `--force`.
- Complete detection table with native/warn/refuse policy (incl. F2FS,
  exFAT, overlayfs, tmpfs, NFS/FUSE, EROFS/squashfs), `st_dev`-keyed
  cache, read-only-mount and immutable/append-only/verity/encrypted
  refusal.
- F2FS handler via `F2FS_IOC_DEFRAGMENT`, with flash write-amplification
  warning. Btrfs reflink-breakage warning. XFS: absolute `xfs_fsr`
  resolution (PATH ignored as root), captured diagnostics, timeout.
- CLI: `--dry-run`, `--batch`, `--report-json`, `--force`,
  `--allow-generic-fallback`; SSD/flash guidance pointing at `fstrim`.
- Tests: pure-function unit tests (move planning, FIEMAP reduction,
  policy table) plus `tests/loop-image-tests.sh` for native handlers
  (root + loop devices required; skips cleanly without them).

### Added

- Fallback chain: when a filesystem's native defragmentation handler fails,
  `defragment_file()` falls through to the generic copy-and-rename fallback
  instead of failing outright.
- CLI flags: `--check` / `-c` (fragmentation analysis only, via
  `DefragCore::analyze_file()`), `--help` / `-h`, `--verbose` / `-v`,
  `--version`, and `--recursive` / `-r` (default for directories).
- `Logger` module with verbose, info, and error levels, and clear error
  messages including `errno` values.
- Exit codes: `0` success, `1` failure or cancellation, `2` usage error.
- GUI: cancellation honoured between files, overall progress across the whole
  scan, scan safety, and resize handling.
- GitHub Actions CI workflow (`.github/workflows/ci.yml`): runs `make`,
  `make test`, and `make check` on `ubuntu-latest` with `libncurses-dev`
  installed.
- `make check` / `make sanitizers` target: builds both test suites with
  AddressSanitizer and UndefinedBehaviorSanitizer (leak detection enabled)
  and runs them.
- Clear build error when ncurses development headers are missing
  ("ncurses development headers not found — install libncurses-dev").

### Fixed

- Copy-xattrs race: extended attributes are now copied with a race-safe
  list-then-read sequence, and an attribute that cannot be copied fails the
  operation without replacing the source.
- Long-filename handling: the generic fallback fails cleanly (original
  untouched) when the temporary name pattern would exceed `NAME_MAX`.
- Directory-fsync warning: if syncing the containing directory after the
  atomic rename fails, a warning is emitted instead of the failure being
  silent.

### Changed

- Generic-copy optimisations: `fallocate` preallocation where supported,
  `copy_file_range` where available, a 1 MiB copy buffer, and sparse-file
  preservation (holes stay holes via `SEEK_DATA` / `SEEK_HOLE`).
- `statfs` results are cached per directory during scans.
- Tests: `tests/core_tests.cpp` replaces every `assert()` with explicit
  checks that print a `FAIL` message and return 1 (asserts disappear under
  `-DNDEBUG`), and adds coverage for sparse-file preservation, the generic
  fallback entry point, long filenames near `NAME_MAX` (including clean
  failure past it), and `--check` analysis via `analyze_file()`.
- Documentation: `DESIGN.md` now reflects the implemented design (XFS via
  `xfs_fsr`, not `XFS_IOC_SWAPEXT`; no safe JFS ioctl, so generic fallback
  by design; `Logger` and CLI flags exist; fallback chain exists), and
  `README.md` documents the flags, exit codes, and generic fallback
  behaviour.

## v0.1.0-rc.1 — 2026-11-12

### Added

- Per-file XFS processing through `xfs_fsr` from xfsprogs. Whole-filesystem defragmentation is not supported.
- Extended-attribute regression coverage for empty, binary, long-name, multiple, and larger values, plus safe refusal of multiply-linked files.

### Runtime requirements

- XFS processing requires `xfsprogs` with `xfs_fsr` on `PATH`.
- The binary is dynamically linked against ncurses and standard Linux runtime libraries.

### Verification

- A clean optimized build and `make test` passed on Linux x86_64.
- The xattr suite passed with AddressSanitizer, leak detection, and UndefinedBehaviorSanitizer enabled.
- The 2 KiB xattr-value case ran successfully on the build environment's filesystem.

### Post-release XFS verification — 2026-11-12

- Verified the published Linux x86_64 release archive inside a fresh Ubuntu 24.04.5 LTS virtual machine under QEMU TCG, booted from the official Ubuntu Noble cloud image. The guest verified the release archive's SHA-256 before extracting it.
- Created and mounted a fresh 512 MiB XFS filesystem in the guest, then ran the packaged application against `xfs file;literal.bin` on that filesystem.
- The UI reported `Completed`. An `execve` trace confirmed that the packaged application launched `/usr/sbin/xfs_fsr` with the filename passed as one argument.
- The 4,587,520-byte test file's SHA-256 remained `9d7d7352ad49d3bc64a990f90aaf3808bb99d23dd6a41800b765db931c31289b`, and its `user.defrag.release-check` extended attribute was preserved.

### Limitations

- The XFS test file was not deliberately fragmented. The integration run verifies XFS detection, utility invocation, successful completion, and preservation of file data and the tested xattr; it does not measure extent reduction, defragmentation effectiveness, or performance.
- The xattr suite adds coverage but does not change production xattr-copy logic.
- No performance optimization is included in this release candidate.
