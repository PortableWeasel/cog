# Test ownership

- Use `unit/` or a library’s own tests for local invariants, `integration/` for collaborating libraries, and `scenarios/` for core end-to-end flows. CLI acceptance fixtures live under `applications/cog-cli/tests/`.
- `critic-smoke/` checks standalone public headers. `external-consumer/` exercises public interfaces from a consumer. Include the relevant check when changing what an embedder sees.
- Inspect the configured build with `ctest --test-dir build -N`. Test registration depends on the build profile.
