# Process lifecycle and placement

- `include/cog/orchestrator.h` defines the main process’s ownership of auxiliary cores. Follow placement, process death and reap through `src/orchestrator.c`.
- For wire changes, trace both endpoints through `src/orchestrator_wire.c` and the fixtures in `tests/orchestrator-wire/` at the repository root. Check malformed frames and child exit with outstanding work.
- Use `unit-orchestrator-wire` for encoding changes and `integration-orchestrator-ipc` for process and socket behavior.
