# Implementation and testing

The header set is frozen after phase 4.

## Rules

1. Implement in parallel, one child per module; each child touches only its module's implementation and test files.
2. Implementation children may not edit headers. If a header is wrong, stop: record the change in the goals note, apply the smallest fix, and re-pass the phase 4 gate before resuming.
3. Implementations must match frozen signatures exactly; no new public API.

## Tests

1. Unit tests per module, owned by the same child as the implementation.
2. Integration tests follow the arrow flows of the overview diagram end to end.
3. Every phase 1 done criterion maps to at least one test or a recorded manual check.

## Exit report

For each done criterion, state verified (name the test) or known gap (name the reason). List anything left open.
