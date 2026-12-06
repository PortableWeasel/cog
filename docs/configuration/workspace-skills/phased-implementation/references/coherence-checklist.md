# Header coherence checklist

Run top to bottom over the full header set. The phase 4 gate is every item passing.

## Mechanical

1. Every header parses under the project's checker (`gcc -fsyntax-only`, `tsc --noEmit`, `python -m py_compile`, `go vet`, `cargo check`, or the project's doc parser).
2. No duplicate or conflicting symbol definitions across the set.
3. Every cross-module reference resolves to a symbol that actually exists.
4. Types used across module boundaries agree in name and shape.
5. No header cycles, or every cycle is deliberate and documented in the goals note.

## Semantic

6. One header per diagram block and one block per header; names agree (block id <-> file <-> primary types).
7. Error contracts agree: no module catches errors another module documents as never raised.
8. Ownership matches the briefs: no symbol owned by two modules, no orphaned public symbols.
9. No unresolved TODOs: every one is fixed or recorded as an open question in the goals note.

## Repair

Fix the smaller side of each conflict, or spawn one reconciler child that owns the entire header set (no per-module split for this round). Re-run the whole checklist after every round - never only the failed items.
