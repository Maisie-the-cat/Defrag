# Universal Defrag

A Linux C++17 utility with an ncurses interface for processing files. It uses native filesystem interfaces where implemented and refuses some unsafe or unsupported replacements rather than risking user data.

See [Research.md](Research.md) for the plan to investigate additional filesystem support.

## Implemented methods and limits

- **Ext4**: attempts online extent movement with the kernel `EXT4_IOC_MOVE_EXT` interface. It can fail when the filesystem lacks suitable donor space or permissions.
- **Btrfs**: requests file defragmentation with the kernel `BTRFS_IOC_DEFRAG_RANGE` interface.
- **XFS**: calls `xfs_fsr` from xfsprogs for the specified regular file. It does not run a whole-filesystem pass. `xfs_fsr` may report no improvement or fail if there is insufficient free space, quota, or access.
- **Other filesystems**: uses a best-effort same-directory copy-and-rename fallback for regular files with one link. That does not guarantee contiguous allocation or reduced fragmentation.
- The copy fallback refuses symlinks, non-regular files, and files with multiple hard links. It checks read/write/metadata errors, copies extended attributes, synchronizes the replacement, and atomically renames it only after completion. Filesystem-specific metadata that cannot be copied causes the operation to fail without replacing the source.
- The progress map is a UI visualization, not a physical disk map or fragmentation measurement.

Defragmentation may change file layout and should be used only with a current backup. Do not run this utility against raw devices or directories whose contents you do not intend to process.

## Requirements

- Linux
- C++17 compiler and GNU Make
- ncurses development headers and library (`libncurses-dev` on Debian/Ubuntu)
- xfsprogs installed to process XFS files (`xfs_fsr` must be on `PATH`)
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
./defrag --recursive /path/to/directory
./defrag --verbose /path/to/file
./defrag --help
./defrag --version
```

The program scans directories recursively. Press `q` to leave the UI; an in-progress file operation is allowed to finish before the program exits. Cancellation requests are honoured between files, and the UI shows overall progress across the whole scan.

### Flags

- `--check`, `-c`: analyse fragmentation only and report the extent count and block total, without defragmenting.
- `--recursive`, `-r`: process directories recursively. This is the default behaviour for directories.
- `--verbose`, `-v`: enable verbose logging of what is being done and why a step failed.
- `--help`, `-h`: display usage information and exit.
- `--version`: display the program version and exit.

### Exit codes

- `0`: success — all requested files were processed (or, with `--check`, analysed) without error.
- `1`: failure or cancellation — at least one file could not be processed, or the run was cancelled before completing.
- `2`: usage error — unknown flag, missing path, or other invalid invocation.

### Generic fallback behaviour

When no native defragmentation interface applies to a file's filesystem (for example JFS, FAT, NTFS, or any filesystem without a dedicated handler), the tool falls back to a same-directory copy-and-rename: it copies the file to a temporary file beside the original, preserving permissions, ownership, timestamps and extended attributes, then atomically renames it over the original. The copy preserves sparse files (holes stay holes), uses `fallocate` where supported, and copies data efficiently (`copy_file_range` where available, with a 1 MiB buffer). The fallback refuses symlinks, non-regular files, and files with multiple hard links, and refuses to replace the original if the source changes during the copy. If the filename is so long that the temporary name (`.<name>.defrag-XXXXXX`) would exceed `NAME_MAX`, the operation fails cleanly and the original is left untouched. The fallback does not guarantee contiguous allocation or reduced fragmentation — it is a best-effort layout refresh, and on filesystems with a native handler the native path is tried first.

## License

GNU General Public License v3; see [LICENSE](LICENSE).
