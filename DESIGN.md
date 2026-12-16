# Defragmentation Tool Design Document

This document describes the tool as implemented. Earlier drafts described
planned features in the future tense; this version records what the code
actually does.

## 1. Program Architecture

The defragmentation tool is a command-line utility written in C++17, with an
ncurses interface in `defrag_gui.cpp` and the filesystem logic in
`defrag_core.cpp`. The core components are:

-   **`main` function** (in `defrag_gui.cpp`): Parses command-line arguments,
    initializes the ncurses UI, scans the target, and dispatches files to the
    core defragmentation entry point.
-   **`FilesystemDetector` class** (in `defrag_core.cpp`): Identifies the
    filesystem type of a given path using `statfs`/`fstatfs` and the `f_type`
    field of `struct statfs`. Results are cached per path prefix so a
    directory scan does not repeat the syscall for every file.
-   **`Defragmenter` base class/interface**: Defines a common interface for
    defragmentation operations (`defragment(path, progress_callback)`).
-   **Filesystem-specific `Defragmenter` implementations**: `Ext4Defragmenter`,
    `BtrfsDefragmenter`, `XfsDefragmenter`, and `GenericDefragmenter` (fallback
    for JFS, FAT, NTFS, Ext2/3, and any other filesystem without a native
    handler). There is no `JfsDefragmenter`: JFS exposes no safe, documented
    defragmentation ioctl, so JFS files use the generic fallback by design.
-   **`Logger` module**: Outputs status, warnings, and errors, with a verbose
    mode enabled by `--verbose` / `DefragCore::set_verbose(true)`.
-   **Public core API** (`namespace DefragCore`):
    - `bool defragment_file(path, progress_callback)` — dispatches to the
      defragmenter for the file's filesystem, falling back to the generic
      copy-and-rename path when no native handler applies or the native
      handler fails.
    - `bool analyze_file(path, extent_count, total_blocks)` — reports the
      file's extent count and total block count without modifying it; used
      by `--check`.
    - `void set_verbose(bool)` — enables or disables verbose logging.

## 2. Command-Line Interface (CLI)

The program accepts the following arguments:

-   `<path>`: The target file or directory to defragment. If a directory, it
    is processed recursively.
-   `-c`, `--check`: Perform a fragmentation analysis only, without
    defragmenting. Reports the extent count and block total.
-   `-r`, `--recursive`: Recursively process subdirectories. This is the
    default behaviour for directories.
-   `-v`, `--verbose`: Enable verbose output.
-   `-h`, `--help`: Display usage information and exit.
-   `--version`: Display the program version and exit.

Example usage:
```bash
sudo ./defrag /mnt/data
sudo ./defrag /home/user/large_file.iso --check
```

Exit codes: `0` success, `1` failure or cancellation, `2` usage error.
Cancellation (`q` in the UI) is honoured between files; an in-progress file
operation is allowed to finish before the program exits. The UI shows overall
progress across the whole scan, not just the current file.

## 3. Filesystem Detection Logic

Filesystem type is determined with `statfs`/`fstatfs`; the `f_type` field in
`struct statfs` identifies the filesystem. Common `f_type` values handled
include:

-   `EXT4_SUPER_MAGIC` (for Ext2/3/4)
-   `BTRFS_SUPER_MAGIC`
-   `XFS_SUPER_MAGIC`
-   `JFS_SUPER_MAGIC`
-   `MSDOS_SUPER_MAGIC` (for FAT16/32)
-   `NTFS_SB_MAGIC` (for NTFS; `statfs` may report FUSE for `ntfs-3g`
    mounts, in which case the generic fallback applies)

Detection results are cached (see §7) so directory scans do not repeat the
syscall per file. No `libblkid` dependency is used.

## 4. Defragmentation Strategies per Filesystem

### Ext4 (and Ext2/3 fallback)
-   **Primary**: Use the kernel `EXT4_IOC_MOVE_EXT` ioctl to move extents
    online, using a donor file for contiguous space.
-   **Fallback**: For Ext2/3, or if `EXT4_IOC_MOVE_EXT` fails, the generic
    copy-and-rename method is used.

### Btrfs
-   **Primary**: Use the kernel `BTRFS_IOC_DEFRAG_RANGE` ioctl to defragment
    a file or a range within it.
-   **Fallback**: Generic copy-and-rename if the ioctl fails.

### XFS
-   **Primary**: Call `xfs_fsr` from xfsprogs for the specified regular file
    (invoked as a single argument via `posix_spawn`, with the canonical path).
    It does not run a whole-filesystem pass. `xfs_fsr` may report no
    improvement or fail if there is insufficient free space, quota, or access.
-   **Not used**: `XFS_IOC_SWAPEXT`. An earlier draft of this document named
    it as the XFS strategy; it is not implemented, and the `xfs_fsr`
    invocation above is the actual XFS path.
-   **Fallback**: Generic copy-and-rename if `xfs_fsr` is unavailable or fails.

### JFS
-   **No native ioctl**: JFS has no safe, documented defragmentation ioctl
    available to this tool, so there is no `JfsDefragmenter`. JFS files use
    the generic copy-and-rename fallback by design.

### FAT16/32, NTFS, and other filesystems (Generic Fallback)
-   **Strategy**: A generic copy-and-rename in the same directory:
    1.  Open the source with `O_NOFOLLOW` and verify it is a regular file
        with exactly one hard link; refuse symlinks, non-regular files, and
        multiply-linked files.
    2.  Create a temporary file beside the source with `mkstemp`, using the
        pattern `.<name>.defrag-XXXXXX`. If the name is so long the pattern
        would exceed `NAME_MAX`, creation fails and the operation returns
        failure with the original untouched.
    3.  Copy the data efficiently: `copy_file_range` where available, with a
        1 MiB buffer, and `fallocate` on the destination where supported.
        Holes are preserved (sparse files stay sparse) via `SEEK_DATA` /
        `SEEK_HOLE` handling rather than writing zeroes.
    4.  Verify the source has not changed during the copy (device, inode,
        size, and timestamps); if it has, abort and leave the original
        untouched.
    5.  Preserve ownership, permissions, timestamps, and extended attributes
        on the copy. Extended attributes are copied with a race-safe
        list-then-read sequence, and any attribute that cannot be copied
        causes failure without replacing the source.
    6.  `fsync` the copy, then atomically `rename` it over the original.
    7.  `fsync` the containing directory. If the directory sync fails, a
        warning is emitted (the replacement has already happened, so this is
        reported rather than silently ignored).
-   This fallback does not guarantee contiguous allocation or reduced
    fragmentation; it is a best-effort layout refresh.

### Fallback chain
`defragment_file()` selects the handler by filesystem type and, when the
native handler fails, falls through to the generic copy-and-rename fallback
rather than failing outright. The generic fallback is the last step in the
chain for every filesystem type.

## 5. Error Handling and Logging

-   The tool provides clear error messages for failed operations, including
    `errno` values where appropriate, via the `Logger` module.
-   Logging levels (verbose, info, error) are supported; `--verbose`
    (`DefragCore::set_verbose(true)`) enables verbose output.
-   Permissions checks are performed (e.g., root access for most
    defragmentation operations).
-   Failures are reported with distinct exit codes: `0` success, `1`
    failure/cancelled, `2` usage error.

## 6. Build System (Makefile)

The `Makefile` compiles the C++17 sources with `-Wall -Wextra -Wpedantic`,
links the `defrag` binary against ncurses, and provides test targets:

```makefile
CXX ?= g++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra -Wpedantic -pthread
LDFLAGS ?= -pthread
LDLIBS ?= -lncurses

TARGET = defrag
SRCS = defrag_gui.cpp defrag_core.cpp
```

Targets: `all` (default, builds `defrag`), `test` (runs `core_tests` and
`xattr_tests`), `check` / `sanitizers` (rebuilds both test suites with
`-fsanitize=address,undefined` and runs them with leak detection), `clean`.
Building `defrag` without ncurses development headers fails with a clear
error message telling the user to install `libncurses-dev`, instead of a
bare compiler error. GitHub Actions CI (`.github/workflows/ci.yml`) runs
`make`, `make test`, and `make check` on `ubuntu-latest`.

## 7. Performance Notes

-   `statfs` results are cached per directory during scans, so filesystem
    detection is not repeated for every file in the same directory tree.
-   The generic copy path uses `copy_file_range` where available and a
    1 MiB buffer, and preallocates with `fallocate` where supported, to
    avoid the byte-at-a-time behaviour of an unoptimised copy loop.

## 8. Update — filesystem handlers P0–P3 (2026-12-16)

Sections 1–7 describe the design as of the previous release; the
following supersedes them where they conflict. The public API is now
`defrag_core.h`: structured `Result` (improved/unchanged/refused/failed/
dry-run, handler, errno, before/after `Analysis`), `Options`
(`allow_generic_fallback`, `dry_run`, `force`, xfs timeout), detection
with an explicit native/warn/refuse policy table keyed by `st_dev`, and
FIEMAP analysis v2. Native handlers: ext4 (block-unit, donor-verified,
chunked `MOVE_EXT`), btrfs (reflink warning), XFS (`xfs_fsr` resolved to
an absolute path, PATH ignored as root, diagnostics captured, timeout),
F2FS (`F2FS_IOC_DEFRAGMENT`). The generic copy-and-rename is best-effort,
inode-changing, no longer uses `copy_file_range`, and runs after native
failure only with `--allow-generic-fallback`. Memory/stacked/network/
read-only filesystems and immutable/append-only/verity/encrypted files
are refused by default. CLI adds `--dry-run`, `--batch`, `--report-json`
and `--force`. Direct block-device defragmentation is explicitly out of
scope. Native-handler verification on real filesystems requires
`tests/loop-image-tests.sh` as root with loop devices; it was not
available in the build VM for this change.
