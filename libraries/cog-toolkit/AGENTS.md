# Tool execution and workspace effects

- The compiled descriptor lives in `cog/tool.h` in cog-core. Workspace descriptors, their schemas and their implementations meet in `src/workspace.c`. Keep a tool’s advertised arguments in sync with what its handler accepts.
- Follow prepare, admission, start, poll and result collection through `include/cog/toolkit_exec.h`. A caller retrying result collection with a larger buffer must observe one invocation.
- Use `unit-workspace` for path and file behavior, `unit-toolkit-async` for execution lifecycle and `unit-toolkit-fencing` for owner checks.
