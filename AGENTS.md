# Working on Cog

Keep the primary checkout on `main`. Create topic branches in linked worktrees
under `../cog-worktrees/<ticket>`. Use a short ticket ID for Unix socket tests. For example, from the primary checkout run
`git worktree add -b work/abc1234 ../cog-worktrees/abc1234 main`.
Keep builds, scratch files and logs under that worktree’s ignored `build/` or
`build-<profile>/`. Follow the [build instructions](README.md#build-and-run)
inside the worktree, including submodule initialization.

Read the scoped AGENTS.md files along the path to changed code. Use the
[Cog development skill](.agents/skills/cog-development/SKILL.md) for the
affected entry points and checks. Track decisions, gaps and work in git tix.
Commit as `type(scope): summary` and explain why the change is needed.

For every substantive update integrated into `main`, increase the three-part
Cog project version in the root `CMakeLists.txt` relative to the previous
`main` version. Changes confined to `docs/` and Markdown files are trivial;
all other changes require an increase. Include the bump with the update before
integration, and resolve concurrent version bumps against the current `main`.
Install the repository's version check with
`git config --local core.hooksPath .githooks` (Python 3 is required). The
pre-push hook checks updates to remote `main` against its previous tip; Git
hooks are local and can be bypassed, so this does not replace review or a
server-side check. Installing it replaces any existing `core.hooksPath` setting.

Before setting up a CLI session or suggesting profile creation, check existing
profiles with `cog config list profiles` and inspect relevant settings. Reuse a
compatible committed profile when available; avoid overwriting existing settings.

## Public contracts

Draft changed public headers before implementing behavior. Trace affected
[scenarios](docs/scenarios/README.md) through their real entry points and cover
success and relevant failure or recovery paths. Add a trace and executable
verification for new behavior that crosses a public boundary.

For major public contract changes, make three passes. Draft the headers, trace
affected scenarios and amend gaps, then review consistency and edge cases.
Resolve any remaining gaps before implementation.

For public contract changes, run the affected header, scenario, and consumer
checks. For a release, follow [docs/RELEASE.md](docs/RELEASE.md).

Read [DESIGN.md](docs/DESIGN.md) before changing state dispatch, provider
selection, tool execution or configuration. Update it in the same commit when
an architectural decision changes. Follow [frontend coordination](docs/FRONTEND-COORDINATION.md)
for public contracts and downstream builds. Edit standalone diagrams in SVG.

## Design constraints (non-negotiable)

1. **The interface is the truth.** Public headers in `include/cog/` define the
   contract. Implementation details go in `src/` and stay private.
2. **Static const dispatch tables.** `(state, event) -> handler` and the
   provider/toolkit/store tables are `static const` data: indexer-friendly,
   no dynamic registration.
3. **No global mutable state.** Every context struct is caller-allocated and
   passed by pointer.
4. **Zero global constructors.** No `__attribute__((constructor))`, no implicit
   init. If the user doesn't call `cog_init()`, nothing happens.
5. **Every allocation is visible.** The library never mallocs behind the
   caller's back. Buffers are caller-provided, or returned by a constructor
   with a matching destructor. Output buffers take an explicit capacity
   parameter.
6. **Fail closed, fail loudly.** Every API returns an error code
   (`cog/result.h`). Assert internal invariants in debug builds; never
   swallow an unexpected state.
7. **Single-threaded first.** One agent loop, one thread. `cog_core_stop` is
   the only call intended to be safe from another thread or a signal handler.

## Conventions

- Namespace: `cog_` for functions, `COG_` for macros/constants, `_t` for types.
  Headers live under `include/cog/`, guard `COG_<NAME>_H`, wrapped in
  `extern "C"`, documented with Doxygen (`@file`, `@brief`, `@param`).
- Headers must compile standalone and warning-free under the strict flags.
- CMake targets are `cog-<name>` with an alias `cog::<name>`, install rules
  and an exported `cog-<name>-targets` set under namespace `cog::`.
- Config is a hierarchical dotted-path tree (`providers.openai.base-url`) with
  candidate/commit/rollback semantics; see `pocs/config-tree`.
- Sessions are hierarchical trees with forking, timing, and billing;
  see `libraries/cog-core/include/cog/session.h`.
- Persistence uses a pluggable backend (static dispatch table);
  see `libraries/cog-core/include/cog/session_store.h`.

Use public headers for API contracts, executable tests for verification, and
tix for dated plans and evidence. Link to the owning document when a procedure
or rule applies in several places. PoCs are standalone references, never linked
into libraries. Keep library dependencies acyclic.
