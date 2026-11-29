# Runtime composition

- `include/cog/runtime.h` is the frontend entry point for starting and driving a session. `runtime_instructions.h` supplies instruction resolution. Keep session and tool behavior reachable from embedders as well as the terminal.
- For a tool-policy change, trace the advertised bindings through `src/runtime.c` and admission in `src/app_tools.c`. Check an unsolicited call to a denied tool before any workspace effect.
- For child execution, follow context and policy across local and native handoff. Use `runtime-instruction_transfer`, `runtime-child_capsule` or `runtime-native-instructions` according to the boundary crossed.
