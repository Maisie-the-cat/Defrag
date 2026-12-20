# Universal Defrag

A Linux C++17 utility with an ncurses interface for processing files. It uses native filesystem interfaces where implemented and refuses some unsafe or unsupported replacements rather than risking user data.

See [Research.md](Research.md) for the filesystem-support research and its
implementation status.

## Implemented methods and limits

Native per-file handlers (filesystem moves the data and updates its own
metadata; the inode is preserved):

- **Ext4**: online extent movement with `EXT4_IOC_MOVE_EXT`. Move lengths
  and offsets are in filesystem blocks; moves are chunked, `moved_len` is
  honoured, the donor file is unlinked immediately, and the move only
  proceeds when FIEMAP shows the donor layout improves on the target.
  Ext2/ext3 share the ext4 magic but do not support the ioctl, and
  fscrypt-encrypted files return `EOPNOTSUPP`; both are reported, not
  silently copied (see fallback policy below). Unverified on a real ext4
  filesystem in CI (no loop devices); see `tests/loop-image-tests.sh`.
- **Btrfs**: `BTRFS_IOC_DEFRAG_RANGE` with an explicit 256 KiB target
  extent size. The target is advisory. **Defragmenting breaks
  reflink/snapshot sharing** and may increase space usage; the tool warns
  before doing it.
- **XFS**: delegates to `xfs_fsr` from xfsprogs for the specified regular
  file (never a whole-filesystem pass, never `XFS_IOC_SWAPEXT` directly).
  As root, `xfs_fsr` is resolved only from fixed system directories
  (`PATH` is ignored); diagnostics are captured and a timeout applies.
- **F2FS**: `F2FS_IOC_DEFRAGMENT` byte-range ioctl. F2FS is
  log-structured for flash, so this rewrites blocks and costs write
  amplification; the tool warns. The ioctl historically required
  `CAP_SYS_ADMIN`; the current-kernel privilege requirement is unverified.

Every attempt is analysed before and after (FIEMAP extent counts with
physically adjacent extents merged, compared against the ideal count), so
the result distinguishes *improved*, *unchanged*, *refused* and *failed*.
Files already at their ideal extent count are skipped unless `--force`.

### Fallback policy (no silent downgrade)

The generic same-directory copy-and-rename is **best-effort only**: it does
not guarantee contiguous allocation or reduced fragmentation, it changes
the inode (open handles/mmaps/locks keep referring to the old file), and
it breaks reflink/snapshot sharing. It therefore never runs silently
after a native handler fails: pass `--allow-generic-fallback` to opt in.
Filesystems with no native mechanism (JFS, FAT, exFAT, NTFS, ReiserFS,
NILFS2, OCFS2, CephFS, CIFS) use it with an explicit warning. Filesystems
where defragmentation is meaningless or unsafe — tmpfs/ramfs, overlayfs,
NFS, FUSE, EROFS, squashfs, read-only mounts, and unrecognised
filesystems — are **refused** unless `--allow-generic-fallback` overrides.
Immutable, append-only, fs-verity and fscrypt-encrypted files are refused.
The copy itself is a real read/write copy (not `copy_file_range`, which
could reflink-share the original fragmented extents), preserves sparse
holes, ownership, mode, timestamps and xattrs, fsyncs, and atomically
renames; any metadata it cannot preserve aborts without replacing the
source.

### Storage-media detection (SSD / NVMe)

The device backing each file's filesystem is classified from sysfs
(`st_dev` -> `/sys/dev/block`, partition mapped to its parent disk,
`queue/rotational`, NVMe device naming/transport, eMMC/SD flash), walking
dm/LVM/RAID `slaves` so a stack is classified by its real underlying
devices: `rotational`, `ssd`, `nvme`, `mixed` (both media underneath),
`virtual` (loop/ram), or `unknown` when sysfs cannot answer (memory,
network or stacked filesystems) — never guessed. The result is shown in
`--check`, batch and GUI output and as `storage`, `storage_device`,
`is_ssd`, `is_nvme`, `is_solid_state`, `rotational` and
`underlying_devices` fields in `--report-json` output. On solid-state
media native handlers run with a write-endurance warning, but the generic
copy-and-rename (a whole-file rewrite) is refused unless
`--allow-solid-state` is passed.

Direct block-device defragmentation is **not** implemented and will not
be: moving blocks below the filesystem breaks extent pointers, checksums,
journals, CoW/reflink accounting and crash consistency. This tool operates
through filesystem APIs or not at all. On SSD/flash it warns about write
endurance and points at `fstrim` for free-space discard — discard is not
defragmentation and is not implemented as such.

## Requirements

- Linux
- C++17 compiler and GNU Make
- ncurses development headers and library (`libncurses-dev` on Debian/Ubuntu)
- xfsprogs installed to process XFS files (`xfs_fsr`; as root it is looked up only in fixed system directories)
- Permissions appropriate for the target file and filesystem operation

## Build and test

```bash
make
make test
make check
```

The `make test` target runs focused tests for content preservation, the old temporary-name collision case, refusal to replace multiply-linked files, safe XFS utility invocation, sparse-file preservation, the generic fallback entry point, long filenames near `NAME_MAX`, and `--check` analysis. Tests use explicit checks that print a `FAIL` message and exit non-zero, not `assert()` (which disappears under `-DNDEBUG`).

The `make check` target (`sanitizers` is an alias) rebuilds both test suites with AddressSanitizer and UndefinedBehaviorSanitizer, with leak detection enabled, and runs them.

## Usage

```bash
./defrag /path/to/file
./defrag /path/to/directory
./defrag --check /path/to/file
./defrag --dry-run /path/to/directory
./defrag --batch --report-json /path/to/file
./defrag --allow-generic-fallback /path/to/file
./defrag --allow-solid-state /path/to/file
./defrag --recursive /path/to/directory
./defrag --verbose /path/to/file
./defrag --help
./defrag --version
```

The program scans directories recursively. Press `q` to leave the UI; an in-progress file operation is allowed to finish before the program exits. Cancellation requests are honoured between files, and the UI shows overall progress across the whole scan.

### Flags

- `--check`, `-c`: analyse only. Reports merged extent count, ideal count,
  block total, fragmented/contiguous and detected storage media, without
  defragmenting.
- `--dry-run`: report the handler and plan per file; write nothing.
- `--batch`: defragment without the ncurses UI (scripts and tests).
- `--report-json`: one JSON object per file in check/dry-run/batch modes.
- `--allow-generic-fallback`: opt in to the best-effort copy-and-rename
  after native failure, and on refused/unrecognised filesystems.
- `--force`: run even when a file is already at its ideal extent count.
- `--allow-solid-state`: allow the generic copy-and-rename on SSD/NVMe/flash
  media (refused by default there; native handlers warn and run).
- `--recursive`, `-r`: process directories recursively (default).
- `--verbose`, `-v`: verbose logging.
- `--help`, `-h`, `--version`: usage / version and exit.

### Exit codes

- `0`: success — all requested files were processed (or, with `--check`, analysed) without error.
- `1`: failure or cancellation — at least one file could not be processed, or the run was cancelled before completing.
- `2`: usage error — unknown flag, missing path, or other invalid invocation.

### Generic fallback behaviour

See "Fallback policy" above. In short: best-effort, inode-changing,
opt-in after native failure, refused by default on memory/stacked/network/
read-only filesystems, and measured before/after so a no-improvement copy
is reported as unchanged rather than success.

## License

GNU General Public License v3; see [LICENSE](LICENSE).
