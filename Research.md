# Research plan: expanding filesystem defragmentation support

## Problem and approach

Universal Defrag currently has native per-file handlers for ext4, Btrfs, and
XFS, plus a cautious copy-and-rename fallback for other filesystems. This
research will identify technically viable ways to extend that coverage and
assess whether direct hardware/block-level defragmentation belongs in this
project. Proposals will be based on the current implementation and authoritative
filesystem/kernel interfaces, and prioritized by user value, implementation
effort, safety, and testability.

## Research questions

1. What filesystem detection, defragmentation dispatch, analysis, fallback
   behavior, and limitations does the current implementation have?
2. Which additional filesystems expose practical native per-file
   defragmentation mechanisms, and what are their prerequisites, constraints,
   and realistic test options?
3. Is block-device-level defragmentation technically feasible and safe, as
   distinct from filesystem-aware file defragmentation?
4. Which repository-specific changes offer the best value, and what are their
   tradeoffs and implementation boundaries?

## Scope and priorities

- Prioritize practical filesystem-native per-file handlers.
- Assess direct block-device defragmentation separately, emphasizing
  feasibility and safety rather than treating it as an equally likely
  implementation path.
- Treat the existing copy-and-rename fallback as best-effort; it does not
  guarantee contiguous allocation or reduced fragmentation.
- Verify API availability and semantics from primary sources before proposing a
  filesystem handler.
- This document records research scope, not implementation commitments. No
  repository behavior changes are implied.

## Implementation status (2026-12-16)

The P0–P3 options from the follow-up research were implemented in the
`muse/filesystem-handlers-p0-p3` change: ext4 block-unit fix with donor
FIEMAP verification and chunked, `moved_len`-checked moves; before/after
extent verification for every handler; native-to-generic fallback made
opt-in (`--allow-generic-fallback`); FIEMAP analysis v2 (physical
adjacency, ideal count, flags); complete detection table with
native/warn/refuse policy, `st_dev`-keyed cache and read-only refusal;
F2FS handler via `F2FS_IOC_DEFRAGMENT`; structured results, privilege
model (absolute `xfs_fsr` resolution, captured diagnostics, timeout),
`--dry-run`/`--batch`/`--report-json`, SSD/flash guidance, and
`tests/loop-image-tests.sh`.

Verification limits, stated plainly: the build VM has no loop devices, so
native handlers (ext4/btrfs/XFS/F2FS) have not been exercised on their
real filesystems in this change; the loop-image script skips cleanly there
and must be run as root on a machine with loop devices and the relevant
`mkfs` tools. Unit tests cover the pure logic (move planning, FIEMAP
reduction, policy table) and the generic path; CI builds, tests and runs
sanitizers. Direct block-device defragmentation remains explicitly out of
scope for the safety reasons recorded in the research.
