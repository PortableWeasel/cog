---
name: phased-implementation
description: "Build software in gated phases: clarified goals, an overview SVG diagram, parallel header authoring, coherence iteration, then implementation and tests."
---

# Phased implementation

Build in five gated phases. Each phase produces exactly one deliverable; do not start the next phase until that deliverable exists and its gate passes.

## Phase 1 - Clarify goals

1. Capture intent, actors, entry points, inputs/outputs, constraints, non-goals, and done criteria in a goals note using `references/goals-note.md`.
2. Turn every ambiguity into a concrete question; if the requester cannot answer, pick a simple default and record it under assumptions.

Gate: the goals note exists, and non-goals and done criteria are each non-empty.

## Phase 2 - Overview diagram

1. Draw the system as an SVG block diagram: one box per module, arrows for calls or data flow, dashed boxes for external systems (`references/svg-diagram.md`).
2. Give every block a stable id and the header filename it will own in phase 3.

Gate: the requester approves the diagram, and every block maps to exactly one future header file.

## Phase 3 - Headers in parallel

1. Spawn one child per diagram block in a single delegate call; each task carries the goals note, the diagram, and that module's header brief (`references/header-briefs.md`).
2. Children write declaration files only: types, signatures, constants, and doc comments (Doxygen or the language equivalent). No function bodies, no files outside the assigned header.

Gate: one header file exists per diagram block, and each one parses on its own.

## Phase 4 - Coherence iteration

1. Run the coherence checklist (`references/coherence-checklist.md`) over the whole header set: parse together, resolve cross-references, and check duplicates, type mismatches, cycles, and drift from the diagram.
2. Fix conflicts directly, or spawn one reconciler child that owns the full header set.
3. Re-run the entire checklist after every fix round.

Gate: the header set parses or compiles together and agrees with itself and with the diagram. Headers are then frozen.

## Phase 5 - Implement and test

1. Implement in parallel, one child per module, restricted to its own module's files (`references/implement-and-test.md`).
2. If a frozen header turns out to be wrong, record the change in the goals note, apply the smallest fix, and re-pass the phase 4 gate before touching implementations again.
3. Unit tests per module, plus integration tests that follow the diagram's arrow flows.

Gate: the suite is green and every phase 1 done criterion maps to a test or a recorded manual check; report verified items and known gaps.
