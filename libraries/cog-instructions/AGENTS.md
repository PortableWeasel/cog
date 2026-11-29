# Instruction sources and snapshots

- `instruction_source.h` owns bounded filesystem discovery. A scope read walks ancestor `AGENTS.md` files from the supplied root to the target directory. A skill scan takes an explicit root containing package directories.
- `src/metadata.c` parses agent and skill frontmatter. Keep source identity, path normalization and limits consistent with `src/catalog.c`. Run the `instruction-` tests for parser and allocation changes.
- `src/snapshot.c` resolves host bindings, scoped text and agent selections. For manifest changes, check encoding in `src/codec.c` and restoration in `src/restore.c`. Test that restored text and tool policy match the original selection.
