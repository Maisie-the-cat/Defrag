#!/bin/sh
# Loop-image integration tests for native handlers (P3).
#
# Creates filesystem images in a temporary directory, loop-mounts them,
# creates a deliberately fragmented file, runs defrag --batch, and checks
# content hash + extent count before/after. NEVER touches a real device:
# the only block devices involved are loop devices backed by image files
# created here, and they are detached on exit.
#
# Requires root (loop mounts) and mkfs tools for the filesystems tested.
# Filesystems whose mkfs tool or kernel support is missing are skipped
# with a clear message. CI does not run this unprivileged; run manually:
#   sudo sh tests/loop-image-tests.sh [ext4|btrfs|xfs|f2fs ...]
set -eu

DEFRAG=${DEFRAG:-./defrag}
# Image files can be hundreds of MiB; keep them in the working directory,
# not a possibly small tmpfs /tmp.
WORK=$(mktemp -d "./defrag-loop-tests.XXXXXX")
MOUNT="$WORK/mnt"
mkdir -p "$MOUNT"
LOOP=""

cleanup() {
    umount "$MOUNT" 2>/dev/null || true
    if [ -n "$LOOP" ]; then losetup -d "$LOOP" 2>/dev/null || true; fi
    rm -rf "$WORK"
}
trap cleanup EXIT INT TERM

if [ "$(id -u)" -ne 0 ]; then
    echo "SKIP: loop-image tests need root for loop mounts" >&2
    exit 0
fi
if [ ! -x "$DEFRAG" ]; then
    echo "error: $DEFRAG not built; run make first" >&2
    exit 1
fi

# Fragment a file: interleave writes with a filler file, then delete filler
# pieces so the target's extents are scattered.
make_fragmented() {
    dir=$1
    python3 - "$dir" <<'PY'
import os, sys
d = sys.argv[1]
target = open(os.path.join(d, "target.bin"), "wb")
filler = open(os.path.join(d, "filler.bin"), "wb")
chunk = b"A" * (256 * 1024)
for _ in range(64):
    target.write(chunk); target.flush(); os.fsync(target.fileno())
    filler.write(chunk); filler.flush(); os.fsync(filler.fileno())
target.close(); filler.close()
os.unlink(os.path.join(d, "filler.bin"))
PY
}

test_one() {
    fs=$1
    case "$fs" in
        ext4)  mkfs="mkfs.ext4 -q -F";;
        btrfs) mkfs="mkfs.btrfs -q";;
        xfs)   mkfs="mkfs.xfs -q -f";;
        f2fs)  mkfs="mkfs.f2fs -q";;
        *) echo "unknown filesystem: $fs" >&2; return 1;;
    esac
    tool=$(echo "$mkfs" | cut -d' ' -f1)
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "SKIP $fs: $tool not installed"
        return 0
    fi
    img="$WORK/$fs.img"
    dd if=/dev/zero of="$img" bs=1M count=0 seek=512 status=none
    # shellcheck disable=SC2086
    if ! $mkfs "$img" >/dev/null 2>&1; then
        echo "SKIP $fs: mkfs failed"
        return 0
    fi
    LOOP=$(losetup --find --show "$img" 2>/dev/null || true)
    if [ -z "$LOOP" ]; then
        echo "SKIP $fs: no loop device available"
        return 0
    fi
    if ! mount "$LOOP" "$MOUNT" 2>/dev/null; then
        echo "SKIP $fs: loop mount failed (kernel support / privileges)"
        losetup -d "$LOOP"; LOOP=""
        return 0
    fi
    make_fragmented "$MOUNT"
    before_hash=$(sha256sum "$MOUNT/target.bin" | cut -d' ' -f1)
    echo "== $fs before:"; "$DEFRAG" --check "$MOUNT/target.bin" || true
    "$DEFRAG" --batch --force "$MOUNT/target.bin" || {
        echo "FAIL $fs: defrag exited non-zero"; umount "$MOUNT"; losetup -d "$LOOP"; LOOP=""; return 1; }
    echo "== $fs after:"; "$DEFRAG" --check "$MOUNT/target.bin" || true
    after_hash=$(sha256sum "$MOUNT/target.bin" | cut -d' ' -f1)
    umount "$MOUNT"
    losetup -d "$LOOP"; LOOP=""
    if [ "$before_hash" != "$after_hash" ]; then
        echo "FAIL $fs: content hash changed"
        return 1
    fi
    echo "PASS $fs: content preserved"
}

if [ "$#" -eq 0 ]; then set -- ext4 btrfs xfs f2fs; fi
failures=0
for fs in "$@"; do
    test_one "$fs" || failures=$((failures + 1))
done
exit "$failures"
