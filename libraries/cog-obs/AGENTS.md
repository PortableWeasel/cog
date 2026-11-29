# Structured observation

- Use `include/cog/obs_types.h` for record shapes and `include/cog/obs.h` for sink, span and diagnostic lifetimes. Keep the span stack and connection table on the context.
- Preserve bounded hot-path formatting. Exercise a short output buffer or full diagnostics table and check the error a caller receives.
- Run `unit-obs` and `unit-obs-types` for record changes. Use scenario 18 when changing what a session observer sees.
