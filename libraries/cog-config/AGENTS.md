# Settings and transactions

- `include/cog/config.h` defines tree and transaction operations. `include/cog/settings.h` defines the schema-backed editing and persistence interface used by the CLI.
- For a new dotted field, start in `src/settings.c`. Follow the schema pattern through field lookup, completion, reference checks and commit validation. Check both a real instance name and an unknown one.
- Use `cli-config-commands` to exercise staging, failed commit, revert and visibility to another editor. A runtime setting also needs a consumer of the committed value.
