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
