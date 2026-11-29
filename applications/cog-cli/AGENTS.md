# Terminal and configuration commands

- `cog` and `cog-cli` invoke the same executable. Follow arguments from `src/main.c` into `host_options.c`, `options.c` or `settings_command.c` according to the command. Check [CLI configuration](CONFIGURATION.md) when changing user-visible syntax.
- Consult the source lists in `CMakeLists.txt` before editing files that also exist under cog-runtime. Terminal presentation belongs here. Shared execution and session behavior belong to the runtime.
- For a settings command, exercise the built `cog config` against an isolated settings directory and inspect its exit code and output. For an interactive change, launch with `--backend mock --no-store --interactive` and exit with `/quit`.
