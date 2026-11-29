# Cog — System design

Cog is a pre-alpha C11 LLM harness and agent framework. A table-driven core
routes user input, provider progress, tool results and control events through
explicit handlers. Ten libraries provide a frontend-neutral runtime and a
minimal CLI adapter for a streaming coding agent with durable sessions, policy-controlled tools, headless clients and
bounded local/native children.

Public headers define the contract. This document explains the current system
and its boundaries; implementation contracts beside each library describe
module details. [README](README.md) has runnable commands and
[RELEASE](RELEASE.md) records the accepted code/profile and executable assertion
map. Completed plans, design passes and dated evidence live in git `tix`;
`tix show bcc629b` contains the full document migration index.

## Goals and supported scope

The delivered application streams text and structured tool calls through
OpenRouter, reads/searches/edits a workspace, executes permitted commands,
cancels work, and resumes or forks durable conversations. It supports a detached
UI and bounded delegation across local executors and owned native workers.
The public C libraries remain embeddable with explicit startup and teardown.

The supported transport profile is Linux/POSIX, HTTPS with a c-ares primary
resolver, fresh HTTP/1.1 connections and application-owned retry. Migration
transfers an exact quiescent checkpoint on the same host/shared store. GUI/web
clients, multimodal input, cross-host/live-handle migration, automatic context
summarization and a broad provider matrix remain outside this release scope.

## Blocks and ownership

The [original block diagram](diagram.svg) records the mock-client milestone.
The [tool-use block diagram](tool-use-blocks.svg) follows the active runtime
boundaries and highlights the proposed binding refinement.

| Block | Owns | Contract |
|---|---|---|
| `cog-core` | Event queue, static state dispatch, session tree, persistence and agent intent/update leases | [Public core](../libraries/cog-core/include/cog/core.h), [module contracts](../libraries/cog-core/contracts/README.md) |
| `cog-provider` | Immutable endpoint/model descriptors, typed provider operations, JSON/SSE and continuation encoding | [Provider contract](../libraries/cog-provider/contracts/CONTRACT.md) |
| `cog-toolkit` | Static tool lookup, schema validation, asynchronous execution, workspace/process ownership | [Toolkit contract](../libraries/cog-toolkit/contracts/CONTRACT.md) |
| `cog-ipc` | Framed Unix sockets, peer identity, bounded nonblocking delivery and replay primitives | [IPC contract](../libraries/cog-ipc/contracts/ipc/CONTRACT.md) |
| `cog-config` | Bounded dotted-path candidate/running tree, validation, commit and rollback | [Config contract](../libraries/cog-config/contracts/CONTRACT.md) |
| `cog-net` | Explicit HTTP lifecycle, bounded service, retained body delivery, cancellation and connection facts | [Net contract](../libraries/cog-net/contracts/CONTRACT.md) |
| `cog-obs` | Static structured fields/sinks, span stack and connection diagnostic snapshots | [Public obs API](../libraries/cog-obs/include/cog/obs.h) |
| `cog-orchestrator` | Managed worker identity, authenticated readiness, health, placement, stop/reap and advisory routes | [Orchestrator contract](../libraries/cog-orchestrator/contracts/CONTRACT.md) |
| `cog-instructions` | Bounded source loading, catalogs, prompt composition and immutable snapshots | [Public instructions API](../libraries/cog-instructions/include/cog/instructions.h) |
| `cog-runtime` | Turn scheduling, configuration generations, tool policy and durable admission, controller views, and local/native worker composition | [Public runtime API](../libraries/cog-runtime/include/cog/runtime.h) |
| `cog-cli` | Command-line options, terminal and headless-client adapters, compatibility fixtures | [App contract](../applications/cog-cli/CONTRACT.md), [public app API](../applications/cog-cli/include/cog_cli/cli.h) |

The link graph stays acyclic. Core links IPC and obs; those use the header-only
`cog::result` contract. Provider and toolkit link core; provider's OpenRouter
composition also uses net. Orchestrator links core/IPC. Runtime joins
these libraries and the instruction loader. The CLI links runtime. Core only borrows forward-declared provider types and does
not link provider, toolkit or net implementations.

## Invariants and resource lifecycle

- Public headers precede implementation. Dispatch/vtables are `static const`;
  there is no runtime implementation registry.
- There is no Cog global mutable state or implicit constructor. Contexts are
  caller-owned or explicitly constructed with a matching destructor. The host
  explicitly initializes networking dependencies before creating contexts and
  cleans them up after every context is gone.
- Constructors reserve bounded Cog queues, payload arenas, parser/writer pools,
  session/ledger storage and execution buffers. Service does not grow those
  reservations. Capacity exhaustion fails explicitly; output-buffer OVERFLOW
  reports required capacity without rerunning an effect.
- Two allocation boundaries require precision: accepting an IPC connection
  explicitly constructs an endpoint, bounded by `ipc_peer_capacity`, with a
  matching free; curl/c-ares/TLS handles can allocate during service until
  destruction. Hosts acknowledge DYNAMIC dependency memory. A total dependency
  byte ceiling is unsupported.
- One owner thread drives each context. `cog_core_stop` is the core API intended
  for cross-thread/signal use. Immutable descriptor tables may be shared.
  Callback reentry must follow each header's restrictions.
- Fail closed on invalid state, schema, identity or protocol. Cleanup preserves
  the first error while consuming remaining owned resources as specified by
  their individual contracts.

## Core scheduling and conversation flow

The state machine maps `(state, event)` to handlers through a static table.
Run and cooperative begin/step/end share the same driver. Configured service
quanta bound local/IPC dispatch, provider/tool progress and idle waits, so a
nonempty event queue cannot starve timers, cancellation or IPC. IPC ingress has
its own reserved descriptors; external event capacity remains configured.

A normal turn follows this sequence:

1. Resolve an immutable configuration/provider generation and append user input.
2. Copy the selected session history into a request. The provider validates and
   serializes it before accepting one asynchronous wire turn.
3. Fair service polls transport/provider and copies retained typed deltas into
   bounded application state. Display updates are distinct from durable history.
4. A completed model turn forms one assistant message with text, identified
   calls, continuation metadata and explicitly available usage.
5. For tools, require complete arguments, policy approval and schema validation,
   then durably save STARTED. Execute and save the correlated result and
   terminal ledger state before
   another model request.
6. Finish or preserve an explicit incomplete/failed/cancelled branch. Earlier
   queued input does not authorize continuation of failed work; fresh input
   selects a safe ancestor without replaying effects.

Only the application owns retry admission: one finite budget, whole-turn
deadline and timer-driven backoff. Neither provider nor transport multiplies
retries. Retryability alone is insufficient: accepted output, tool effects and
replay safety must permit it. Midstream failure never silently repeats output
or tool execution. [Scenario traces](scenarios/01-user-prompt.md) and the
[assertion map](RELEASE.md#original-0120-and-05b) cover the end-to-end joins.

## Providers, messages and prompts

Endpoint/model implementation tables are static and immutable. Resolved
endpoint configuration is owned per generation and remains alive through all
borrowing provider instances. A provider embeds the public first-member base;
external adapters need no private header.

The current vtable has nine required callbacks: connect, disconnect, preflight,
send, receive, poll, cancel, next and get_error. Connect reserves local state
without network activity. Send copies nested request data and accepts one turn;
the prior FINISH must be consumed before another send. Typed clients use next
for TEXT, TOOL_BEGIN/ARGUMENTS/END, OPAQUE, USAGE and FINISH. Legacy receive is
text-only and refuses structured items without consuming them. The
[vtable header](../libraries/cog-provider/include/cog/provider_vtable.h) specifies
ownership, errors and callback lifetimes.

`next` is transactional: insufficient caller storage changes only the required
capacity, retains the item/sequence and allows copy retry across poll calls.
Configured workspace exhaustion is terminal LIMIT. Full retention pauses only
the owning request. Cancel preserves accepted retained items and a queued
successful completion; otherwise it produces an aborted terminal outcome.

OpenRouter uses Chat Completions with one choice, strict private yyjson pools,
depth preflight, UTF-8 validation and duplicate-key rejection. SSE tolerates
arbitrary fragmentation. Tool IDs/names/arguments assemble privately; only
validated completion permits tool readiness. There is no implicit model
selection, substitution, retry or fallback to mock.

Opaque continuation is owned/persisted separately from visible text under a
pinned namespace/format. The recognized field grammar and streaming closure
rules are in the [provider contract](../libraries/cog-provider/contracts/CONTRACT.md).
Unknown required formats fail before effects; usage/cost availability stays
explicit. Preflight checks selected history and provider compatibility without
network, allocation, state mutation or effect admission. PENDING_TOOLS permits
only the final unresolved assistant group; ordinary send requires COMPLETE.

System-role messages and request `tools_json` already exist. Child admission
records provenance as a system message. General system-prompt composition,
tool-use instruction generation from registered descriptors and provider/model
template selection are part of the proposed instruction-support blocks below:
`tix show e321ec3`.
Prompt text never grants execution policy or replaces schema validation.

## Instruction, agent and skill blocks

**The seven approved boundaries have implementations and executable integration tests.**
The user confirmed that agents means both named agent-definition files and
runtime subagents, and approved keeping the seven block boundaries on
2026-11-17. Parent `e321ec3` owns this design; `76aa2a9` records the block-planning
work. The goals cross-check, diagram, three header passes and final review
are recorded in `04800f5`.
Loaders/catalogs are frontend-neutral; CLI is a minimal test/proof host. Public
headers define the contracts. The real native-worker fixture validates the joined
activation, resource and scope-publication protocol against a local TLS provider.

The requested capabilities are to assemble system instructions, read scoped
`AGENTS.md` files, select named agent profiles, discover/activate file-based
skills, and apply provider-specific request conventions. Their shared needs
are bounded source access, deterministic selection and exact lifetime/provenance.
Use seven responsibilities, with one shared reader and one composition path:

| Block | Inputs → outputs | Responsibility and proposed owner |
|---|---|---|
| B1. Bounded source reader | Explicit roots/relative references or caller-supplied blobs → owned UTF-8 source bytes, source identity and content digest | `cog-instructions`: read resources with file/count/depth/aggregate limits and no-follow containment. Own copied bytes and I/O progress; do not interpret instructions or execute files. Reuse workspace traversal techniques without depending on private toolkit internals. Embedders can supply bytes without filesystem discovery. |
| B2. Workspace instruction resolver | Workspace/working-directory/target scope plus B1 → ordered applicable `AGENTS.md` fragments with scope metadata | `cog-instructions`: resolve root-to-specific instruction applicability and deterministic ordering. Keep host-provided instructions separate from project text. Core and UI do not parse Markdown or discover files. |
| B3. Named agent catalog | Agent-definition sources plus explicit selection → validated role profile | `cog-instructions`: describe name, purpose, instruction fragment, model constraint, tool subset, skill references and limits. The headless runtime binds the profile to existing local/native admission. A definition is data; selection alone does not spawn, register code or expand permissions. |
| B4. Skill catalog and activation | `SKILL.md` metadata, explicit or validated model selection, referenced resources → skill listing and activated content | `cog-instructions`: discover bounded names/descriptions first; disclose selected bodies/resources on activation. Track activation identity and resource scope. Runtime admission owns effects; parsing/discovery does not run scripts. |
| B5. Prompt composer and tool guidance | Host/base instructions, B2, selected B3/B4, task context and effective static tool bindings → provider-neutral prompt bundle | `cog-instructions`: establish fragment order, source boundaries, deduplication and byte budgets. Derive names/descriptions/schemas/guidance from original effective static descriptors. Return neutral data without provider request or UI types. |
| B6. Provider request adaptation | B5 plus selected endpoint/model capabilities and a versioned static template → validated wire request | Map instruction roles and tool declarations into the selected protocol. Keep JSON/wire encoding and provider-required continuation in existing provider adapters. Model/template selection is explicit and validated; no guessed fallback or second competing prompt compiler. |
| B7. Snapshot lifecycle and runtime binding | Resolved sources/profiles/activations plus current branch, generation and admission state → retained instruction snapshots and child/restore inputs | Planned headless `cog-runtime`: own publication, borrowing, durable provenance and cleanup; reuse core/config/store/agent/orchestrator lifecycles. Children receive resolved context and intersected capabilities. CLI supplies input/control and renders views. |

These responsibilities share one frontend-neutral `cog-instructions` library
for B1–B5. Its draft target currently exports headers only; it has no UI,
provider/net or terminal dependency. Neutral `cog/prompt.h` data belongs to core.
B6 stays in `cog-provider`, consuming the neutral bundle independently of the
loader. B7 belongs in a reusable headless `cog-runtime` extraction, tracked by
`fa56e22`, which joins the existing engine/services. It adds no second session
store, process supervisor or subagent scheduler. Existing composition is still
physically in `applications/cog-cli`; extraction is planned, not claimed done.
New loading/composition logic must not be added to the CLI. The CLI becomes a
minimal test/proof frontend over runtime operations and immutable views.
File catalogs are data; implementations/callbacks remain static.

### Composition and authority

The proposed data path is sources → scoped instructions/catalog selection →
prompt bundle → provider adaptation. Runtime binding supplies the effective
profile and retains each published result. Agent files choose a role;
`AGENTS.md` supplies workspace instructions; skills supply selected procedures
and resources. None can grant ALLOW, expose credentials, mutate a live static
table or bypass durable STARTED admission.

Host/base instructions, workspace rules, role instructions, skill instructions,
task context and conversation history need an explicit composition order.
Exact conflict/override semantics remain a review decision: putting text later
in one system message is not enforcement of permissions. Structural controls
stay in the existing tool-policy, path, schema, guard and budget checks.
Provider templates adapt representation without reclassifying project text as
host authority. Full fragment accounting must include advertised skills and
tools; overflow must fail before send rather than silently omit instructions.

Discovery is bounded by configured roots. Project discovery does not
implicitly walk outside the configured workspace or import a home directory;
host/user sources are explicit separate roots. Optional absent files and
explicit missing selections need distinct outcomes. Malformed, unreadable,
oversize, escaping or ambiguous sources must produce an attributable failure,
with no partially published catalog or context. Source text and local paths
are not diagnostic payloads by default.

### Integration seams found in the current implementation

- [Tool assembly](../applications/cog-cli/src/app_tools.c) already selects from
  static workspace/delegation tables. Its JSON generation includes name/schema
  but omits the existing descriptor description. B5 needs one effective binding
  view for advertisement, guidance and dispatch, including ASK/DENY behavior.
- [Ordinary request assembly](../applications/cog-cli/src/app_turn.c),
  [restored tool preflight](../applications/cog-cli/src/app_sessions.c),
  [reload preflight](../applications/cog-cli/src/app_reload.c) and
  [staged execution preflight](../applications/cog-cli/src/execution.c)
  currently assemble their own request views. All four must consume the same
  composed context and limits; changing only ordinary send would be incomplete.
- [Provider requests](../libraries/cog-provider/include/cog/provider_request.h)
  currently take provider-specific `tools_json`; the
  [message contract](../libraries/cog-core/include/cog/message.h) has SYSTEM,
  USER, ASSISTANT and TOOL roles. B5/B6 must decide the neutral tool/role
  representation before promising additional provider template support.
- [Agent configuration](../libraries/cog-core/include/cog/agent.h) carries a
  task, parent/placement/attempt identity and limits, but no named profile or
  instruction snapshot. Existing
  [child configuration](../applications/cog-cli/src/child_profile.h) intersects
  permissions and bounds. These are extension seams, not grounds to replace
  the existing spawn/cancel/status/result machinery.
- [Child SYSTEM provenance](../applications/cog-cli/src/child_context.c)
  records execution identity, not a general role or skill instruction set.
  [Store checkpoints](../libraries/cog-core/include/cog/session_store.h)
  preserve structured sessions but do not establish a full prompt-source
  manifest. B7 needs an explicit persistence/compatibility decision.

### Initial contract questions

1. **Scope changes:** how are nested `AGENTS.md` rules discovered before a
   workspace operation enters a new subtree? A proposed call must not execute
   under newly discovered rules it never saw. Commands can access more than
   their working directory; instruction scoping cannot claim OS confinement.
2. **Formats and selection:** which configured user/project roots, agent-file
   metadata grammar, `SKILL.md` metadata subset, duplicate/override rules and
   explicit activation syntax are supported initially? Compatibility with any
   other harness requires a named, researched target; no general YAML/Markdown
   execution or implicit recursive includes are assumed.
3. **Activation versus pinning:** distinguish a catalog generation, active
   skills and the exact snapshot for each provider request. Resolve progressive
   skill loading during tool continuation without changing the context of an
   already admitted effect. Specify atomic refresh/activation and stale-source
   behavior before adding live reload or watchers.
4. **Restoration and transport:** hashes alone cannot reproduce changed/deleted
   source content. Decide which exact resolved bytes are persisted and sent to
   children, how branch history references them, how store/bootstrap versions
   change, and how inspection/recovery avoids source scans or model/tool work.
5. **Provider boundary:** choose typed tool declarations or a validated neutral
   representation, supported instruction roles and versioned template selection.
   Preserve opaque continuation and preflight invariants across every path.

Future header traces must cover cold startup, nested scope entry, malformed or
missing sources, duplicate names, agent selection, local/native child parity,
skill discovery/activation/resources, tool advertisement and denial, provider
variation, context exhaustion, retry, restart/fork with changed files, reload,
handoff and cancellation/cleanup. These are coverage requirements for the next
stages; this block proposal claims no completed header passes or runtime proof.
Research and later execution plans stay under `tix show e321ec3`.

### Goals cross-check and diagram iterations

The approved seven boundaries serve these testable goals. They add no new
library dependency from core to the application or provider implementation.

| Goal | Blocks | Smallest proving observation |
|---|---|---|
| Load only explicitly configured sources | B1 | Unknown root/escape fails before content is published; caller blobs need no reader. |
| Apply the correct workspace rules before effects | B1,B2,B7 | Root-to-target rules are present before admission; a newly discovered scope denies stale proposals and requires replanning. |
| Select named agents without granting capabilities | B3,B7 | A role narrows existing bindings/limits and uses the existing child lifecycle. |
| Discover skills cheaply in model context | B4,B5 | Metadata is advertised first; unselected bodies are cached off-prompt. |
| Activate procedures/resources deliberately | B1,B4,B7 | Exact selected bytes become a new immutable snapshot; scripts are ordinary tools, never parse-time execution. |
| Keep advertisement and dispatch consistent | B5,B6 | Names, descriptions and schemas derive from the same original static descriptors. |
| Encode for the selected provider | B6 | Exact static template/table agreement; mismatch fails without a provider call. |
| Reproduce context across retry/restart/children | B7 | Exact bytes survive; no source reread or hash-only reconstruction. Exact checkpoint and worker capsule tests verify the joined contract. |

![Instruction support block diagram](instruction-blocks.svg)

The first diagram pass mapped the
seven blocks onto existing processes/libraries. Pass 2 made caller-supplied
sources bypass the shared reader for every catalog/scope path. Pass 3 separated
the implemented lifecycle from the still-open durable/worker capsule contracts.
Pass 4 places B1–B5 in `cog-instructions`, B7 in the planned headless runtime,
and a minimal CLI/test frontend outside loading and execution ownership.
Pass 5 removes redundant service-edge labels so ownership and data paths remain
readable at ordinary zoom.
Pass 6 closed the header joins; pass 7 recorded module implementation and
runtime integration. Pass 8 marks all seven implemented blocks and their joined
checkpoint/worker paths. Green marks implemented components; dashed blue and
purple outlines identify process boundaries.

### Initial source, catalog and provider profile

The following choices enable independent header authoring. They do not close
the full B7 app/store/worker gate. New contracts are
[instruction_source.h](../libraries/cog-instructions/include/cog/instruction_source.h),
[instructions.h](../libraries/cog-instructions/include/cog/instructions.h) and
[provider_prompt.h](../libraries/cog-provider/include/cog/provider_prompt.h).
Shared [prompt.h](../libraries/cog-core/include/cog/prompt.h) contains only
neutral borrowed data and an opaque static-tool reference. The loader target
uses core's header-only `cog::result` include contract; it does not link UI,
provider or networking code. Providers consume the neutral bundle without
depending on the loader. `cog-runtime` composes both with existing services;
CLI/test hosts depend on that runtime. Execution, policy, session and worker
state now live in the runtime library. The CLI owns terminal input and rendering.
A relocated installed consumer builds and runs with the CLI target disabled.

| Target boundary | Dependencies / output |
|---|---|
| `cog::instructions` | Neutral core headers through `cog::result`; reader/catalog/snapshot APIs, no UI/provider request types. |
| `cog::provider` | Existing core/net dependencies; consumes `cog_prompt_bundle_t` without linking the loader. |
| `cog::runtime` | Joins instructions, provider and existing execution services; owns effects, state and lifecycle. |
| Minimal CLI/test PoC | Calls runtime operations and renders progress/views; does not discover or parse agent/skill files. |

The compile-only `instruction-loader-no-ui` consumer exposes only instruction
and neutral core include roots, with no UI/provider/net/IPC targets or headers.
It guards the dependency boundary independently of the main CLI build.

**Discovery and scope.** A host passes explicit logical root IDs and absolute
opened directories. There is no implicit home scan or walk above the workspace.
Agent scans list direct `.md` files; skill scans list direct child directories
with `SKILL.md`. A SCOPE job reads the `AGENTS.md` ancestor chain from workspace
root through the target directory. Existing workspace code supplies the proven
descriptor-relative/no-follow technique; the new reader requires its own
bounded public owner, not access to private toolkit structs. Poll bounds bytes
and work units; OS filesystem latency remains outside that guarantee.
The initial Linux reader follows existing workspace search's caller-buffer
[`getdents64`](https://man7.org/linux/man-pages/man2/getdents.2.html) path, with
reserved/in-place resumable sorting. It does not create allocating directory
streams during poll; unsupported filesystem backends fail construction.
Reader failures retain logical root/path diagnostics; catalog/snapshot
constructors can return an optional caller-owned diagnostic with source identity
and original byte offset. They expose neither source contents nor absolute host
paths, and no failed-constructor storage escapes through a diagnostic pointer.

The [AGENTS.md convention](https://agents.md/) supports nested files and
closer-file precedence. Cog retains the root-to-specific text with scope
labels, keeps direct user instructions as user messages, and enforces
permissions structurally. Before a workspace call enters a new scope, the app
must compare applicable sources with the snapshot used for its proposal. A
changed scope closes unstarted proposals with identified no-effect denials,
then publishes the replacement context only after the group is closed. Any
next model turn is ordinary bounded continuation, not a rerun of the old call.
Commands use their declared cwd scope; this is not a claim to know every path
an arbitrary command may access. The joined publication is a B7 gap below.

**Metadata and progressive disclosure.** The
[Agent Skills specification](https://agentskills.io/specification) defines
`SKILL.md` with name/description frontmatter and optional resources. Its
[client guide](https://agentskills.io/client-implementation/adding-skills-support)
separates catalog metadata, activated instructions and referenced resources;
it also permits caching bodies during discovery. Cog's initial parser is an
explicit bounded subset, not a claim of complete YAML or client compatibility.
Names use ASCII lowercase letters/digits/hyphens, match directory/basename and
fit 64 bytes. Descriptions support 1–1024 UTF-8 characters, compatibility up to
500. Invalid syntax fails closed instead of being guessed or silently repaired.

Frontmatter starts/ends with a line exactly `---`, with LF or CRLF. Required
skill keys are name/description; optional keys are license, compatibility,
metadata and allowed-tools. Agent files additionally require `cog-agent: 1`;
their keys are name,description,model,tools,skills,max-context-bytes,
max-output-tokens,max-tool-rounds. Agent numeric limits are positive decimal
reductions when present. Sources are retained byte-for-byte; parsing normalizes
line endings only in decoded metadata. Supported string scalars are plain,
single-quoted (doubled quote escapes), double-quoted (JSON escape set), and
literal/folded `|`/`>` blocks with two-space indentation. Block chomping/indent
modifiers, anchors, aliases, tags, collections and nested metadata maps return
UNSUPPORTED. Plain `: ` requires quoting; a whitespace-preceded unquoted `#`
starts a comment. A single metadata string map is allowed. Duplicate keys or
malformed scalars are PROTOCOL; unknown keys are UNSUPPORTED.

Catalog sources are HOST/AGENT/SKILL; per-snapshot additions are AGENTS and
explicitly loaded RESOURCE text. The host assigns precedence: higher wins a
same-kind catalog name; equal-precedence duplicates fail. Project roots should
be assigned above user roots explicitly. Effective entries and advertised
skills sort by name, independent of directory iteration order. Markdown bodies
remain text, with no include/shell/template evaluation. Agent tool/skill lists
are space-separated exact names. A model field constrains a selected profile;
the host still validates/selects that exact model through existing configuration.
No implicit model routing, recursive child delegation or new process scheduler
is introduced.

Skill `allowed-tools` is treated as required capability metadata, never an
approval grant. The initial profile accepts exact tool names; pattern dialects
are unsupported on explicit activation. Ineligible skills are omitted from
advertisement, while an explicit missing/unsupported choice produces a specific
error. Child policy intersection still applies, including noninteractive ASK
denial. Complete bounded source bodies are cached at catalog construction;
only selected bodies enter fragments. Resources are loaded through B1 and
explicitly supplied to a replacement snapshot. Parsing does not execute scripts.

**One compiler and static templates.** Snapshot fragment order is host,
root-to-specific workspace, selected role, skill metadata, active skill names
in lexical order, explicit resources, then tool guidance. Request history and
opaque continuation remain separate. The host supplies the same effective
original static descriptors used by dispatch; denied tools are omitted, ASK is
advertised as requiring a decision, and descriptions are encoded with schemas.
The [OpenRouter client-tools contract](https://openrouter.ai/docs/guides/features/tool-calling)
uses names/descriptions/parameters and correlated tool results; its wire
representation belongs in the provider codec.

A static template descriptor binds ID/revision to an exact provider vtable and
one pure render callback. It receives explicit scratch/output capacities and
has no provider calls, I/O or allocator. A compiler reserves two output lanes;
only successful complete validation replaces the old copied request view.
The snapshot view returns a `cog_prompt_bundle_t` with no provider request type.
The headless runtime pairs it with selected history/settings. The bundle carries
template ID/revision into compiler input; compile validates both before calling
the renderer. The runtime uses the same
compiled context for ordinary send, restored-tool preflight,
reload preflight and staged-execution preflight. No developer-role expansion
or additional provider is promised by the initial template interface.

### Joined contracts and header gate

The in-memory manifest retains the complete bounded catalog plus applicable
scope/resources and exact resolved fragments. This allows restoration without
reading changed source files, but it is not a native memory wire/disk format.
Instruction data must not be placed in provider opaque continuation, and hashes
alone cannot reconstruct it. The joined draft now declares the following boundaries under `1ddb6d2`:

- Generic immutable session contexts/revisions and exact node associations in
  `session.h`, including branch cursor selection and unresolved-group pinning.
- COGSNAP3 and explicit context-preserving backend capabilities in
  `session_store.h`; recovery-only guards cannot publish replacement contexts.
- CGB2/CGS2 and one bounded CGIR context-transaction lane in the private
  `instruction_transfer.h`/control/execution headers. Coordinator preparation
  handles activation, resources and scope queries. Worker COMMIT plus exact
  checkpoint verification precedes READY; only then may new admission resume.
  Identical scope probes have a no-change path, so normal tools do not enter
  an endless denial/retry loop. No-change model controls still save their
  ordinary terminal result and ledger before continuation.
- `cog/runtime.h` defines cooperative driving, acknowledged views, exact ASK
  identities, paired provider/context reload, named child selection and explicit
  instruction replacement. `runtime_instructions.h` declares static activation
  and resource controls and the scope-before-effects rule. V1 calls spanning
  distinct directory scopes fail UNSUPPORTED rather than merge sibling rules.

The continuation adds [instruction_codec.h](../libraries/cog-instructions/include/cog/instruction_codec.h)
with the canonical CGIM format shared by persistence and native bootstrap.
Wire version 2 records the selected provider connection. Manifests without that
field use wire version 1.
It encodes explicit little-endian fields, complete cached sources, source hashes,
selection, effective tool metadata and exact fragments. Decode performs the same
semantic validation as restoration; neither source hashes alone nor supplied
fragments are sufficient proof of a consistent snapshot. Constructors may copy
bounded bytes; ordinary queries and encoding do not allocate. Instruction data
is private session content, excluded from UI replay and diagnostic logs.

Context records are opaque to core. `cog_session_context_add` copies namespace,
format and payload; `cog_session_context_publish` appends an immutable revision
anchored to the idle active leaf. Nodes retain the revision that produced them;
tool results retain their originating assistant's revision. An idle replacement
can differ from the leaf's historical context, so runtime resolves the selected
cursor through `snapshot_view.context_bindings` and then `context_view`, never
by guessing from the active node or highest ID. `context_select` explicitly
restores a pending same-leaf revision. Nonleaf forks inherit the fork-point
context on divergent insertion and preserve sibling activation history.
Unresolved groups pin their original binding in live state and restored snapshots.

Store v3 adds an explicit `COGSNAP3` suffix under the existing checksummed
`COGGEN2` generation envelope. Required `COG_STORE_CAP_CONTEXT_V3` support is
checked before instruction-aware load and again before any context-bearing save,
including custom callbacks. Result, ledger, contexts and bindings publish in one
guarded checkpoint. Failed or uncertain saves freeze admission; they never turn
candidate context into an executable replacement. Legacy loads do not scan sources.

Snapshot identity belongs to the owning session and catalog generation. The
coordinator allocates from the maximum across all durable context history, not
just the selected branch; live candidates burn increasing IDs. Published IDs
are never reused. Independent child sessions own separate identity domains,
carried by the existing authenticated session/attempt envelope. Uncertain native
publication freezes the transaction until recovery rather than reissuing an ID.

Child/replacement construction partitions the pinned manifest sources into
HOST/AGENT/SKILL for `catalog_new` at the same catalog generation, retaining
applicable AGENTS/RESOURCE additions. `snapshot_new` uses a fresh identity and
intersected settings. Children preserve the selected role and active skills;
unavailable required capabilities fail DENIED unless the host explicitly chose
an alternative role before admission. No silent dropping or parent source reread.
A resource's package-relative request path is joined to the pinned SKILL.md
parent within the same logical root before becoming a RESOURCE source. Execution
settings must match the resulting reduced snapshot, not merely its advertised text.

Original runtime delegation descriptors are exposed as a static public table;
custom descriptors with matching names do not gain builtin authority. Delegate
tasks may select a named agent and skills through the same host selection API.
Each child receives an explicit constructor-time session reservation, a separate
instruction/compiler owner and its reduced snapshot before its first checkpoint.
The session reservation is copied during spawn and never escapes as a borrowed
configuration pointer. Native workspace effect authority is an explicit worker
configuration path, separate from instruction source roots and logical scope IDs.
These integration amendments and their three-pass traces belong to `dc78c7f`.

The runtime boundary reuses the existing cooperative executor and event loop.
Terminal parsing/output lives in the CLI adapter. Public runtime
configuration contains resolved values, no argv/environment precedence or FILE
objects. Existing `cog::cli` interfaces remain compatibility adapters. A
runtime-only installed consumer verifies operation with CLI building disabled.

The standalone CLI can bind the original `delegate` descriptor for an eligible
named profile. The runtime drives the local coordinator without opening a UI
socket and retains the resolved root profile through child drain. The terminal
still owns input, approval and output. Each local child gets a separate
transport with the resolved profile and the existing reduced tool and
instruction bindings.
The standalone parent can read bounded pages of a durable child reply when a
saved delegation receipt names that child on the active parent branch. The
lookup inherits the parent's delegation policy, checks the child's durable
parent ID, and opens the child in inspect mode.

The implementation dependency plan is tracked by `tix show 7eb6cf9`; the
[instruction contract inventory](../libraries/cog-instructions/contracts/CONTRACT.md)
defines module obligations without duplicating progress in this docs folder.

The complete draft surface is traced in the consolidated
[instruction scenarios](scenarios/P01-instruction-support.md), including all 20
baseline extensions. Ticket `04800f5` records acceptance after three full passes
and an additional final review. Ticket `7eb6cf9` records implementation of core
contexts/store v3, instruction loading/composition/CGIM, the provider compiler,
and the headless runtime. Contract tests cover publication, effect admission,
source-free resume and paired reload; an actual native process verifies named
local/native child parity through guarded resource transactions. Native V1 uses
the fixed profile documented in `runtime.h`; the public root executes locally,
and optional native workers execute bounded children. The installed headless
CLI uses that same root for saved prompts and agent profiles, with its UI socket
serving the controller. Chat Completions workers use the selected contract's
URL rules and prompt template. CGB4 preserves an explicit parallel-tool-call
setting and scope. Pinned capsules accept CGIM v2 with the provider connection
identity, as well as CGIM v1.

## Tools and effect admission

The toolkit resolves static descriptors. Complete strict JSON and its bounded
schema subset are validated before execution; unknown validation keywords fail
UNSUPPORTED. Partial streamed arguments cannot execute. Async tools use
new/start/poll/cancel/result/destroy; poll/cancel do bounded work without sleeping.
The execution borrows its durable guard through cleanup.

UNDECIDED cannot start work. DENY is terminal without effects. ALLOW still
requires valid ownership, policy, budgets and a successfully persisted STARTED
record. Tool results correlate by `(assistant node ID, call ID)` within a branch.
Tools run sequentially in the application. Explicit toolkit parallelism requires
REENTRANT and INDEPENDENT descriptors; batch storage is reserved before effects,
and startup barriers prevent partial worker creation from launching work.

Workspace operations use an opened root, descriptor-relative I/O and no-follow
component traversal. Commands are separately enabled, receive a copied explicit
environment and run in an owned process group supervised by a helper. TERM/KILL
cleanup drains/reaps inherited-group descendants. Process execution permission
does not provide an OS sandbox; group escape is outside this cancellation scope.

Synchronous compatibility calls retain one 64 KiB capture and invoke their
handler at most once. Output copy retry never reinvokes it. These blocking paths
refuse fenced owner stores and do not run in the real-client service loop.

### Tool-use blueprint refinement

This proposal covers the existing sequential runtime tool loop in embedded,
terminal, detached-controller and native-child use. It preserves the static descriptor model, guarded
session ledger and toolkit execution boundary.

| Goal | Responsible blocks | Observable behavior |
|---|---|---|
| Advertise the tools the executor can consider | Runtime bindings and provider compiler | Declarations and dispatch resolve the same original descriptor and schema. Tools unavailable to the executor are omitted, including tools that require guarded admission in a store-disabled executor. Eligible ASK tools remain visible to the model. A standalone runtime can opt into a host restriction on its constructor bindings. The restriction applies to future turns and leaves durable context and job receipts intact. |
| Admit only a complete, authorized call | Provider, runtime and toolkit | Terminal wire validation precedes the proposal. Strict descriptor argument validation precedes ASK or scoped context work. An approval names one immutable proposal and expires with it. |
| Bound effects and preserve outcomes | Runtime, core/store and toolkit | STARTED is durable before any invocation. A correlated result and terminal state are saved together before the next call or provider request. Cancellation drains owned work within the supported process profile. |
| Restore safely across interruption | Runtime, core/store and provider | A restored PROPOSED call gets fresh admission after pending-history preflight. A restored uncertain invocation requires explicit reconciliation. Already closed siblings are reused. |

The [ownership diagram](tool-use-blocks.svg) and [admission and recovery
diagram](tool-use-lifecycle.svg) share the following boundaries.

1. **Resolve eligibility once per pinned execution context.** Runtime projects the
   original immutable descriptor, effective policy, executor role, store/workspace
   availability and instruction context into one bounded view. Both declaration
   encoding and runtime dispatch consume that view. The provider still owns wire
   encoding. The runtime must also prove name lookup resolves to that exact
   table member. A guard still has to be live at effect admission. Legacy
   adapters and deterministic fixture profiles keep their documented entry
   points. Their observable parity with the resolved path is a header-stage trace.
2. **Validate arguments before asking or resolving scope.** Today, coarse
   eligibility can lead to ASK and a scope probe before the toolkit constructor
   validates the descriptor schema. Move the pure toolkit check ahead of both so
   a schema-invalid call yields an identified no-effect result without prompting,
   allocating an execution handle or publishing a scope change. Keep the toolkit
   execution API safe for standalone callers. Runtime still checks current
   policy, cancellation, deadlines and the owner guard before admission.
3. **Keep delivery, consent and durability separate.** The runtime retains one
   ASK with session/assistant/call identity, exact name and argument bytes,
   configuration and instruction identity, a serial and deadline. An authorized
   controller must see the actionable proposal and answer that same proposal.
   The embedded runtime already exposes exact approval bytes and an acknowledged
   view. Legacy headless projection carries the tool name and an identity tuple.
   The contract pass must choose how authorized controllers obtain bounded
   argument details across that transport, with the existing watcher/replay
   exposure preserved. A delivery acknowledgement never authorizes a call.
4. **Separate a scope probe from tool execution.** After policy allows a
   validated proposal, a matching scope or exempt descriptor proceeds to
   no-effect preparation. A changed scope closes the current and remaining
   unstarted calls and commits the replacement binding with those denials.
   Earlier results stay intact. Native context publication uses the existing
   verified COMMIT/READY join. The model can propose new calls under the new
   context. An approval for the previous proposal carries no authority forward.
5. **Keep the three checkpoints visible.** Save the assistant and PROPOSED group
   before admission. Save STARTED before launch, including before a headless
   publication pause that may still prevent launch. Save the TOOL result and
   terminal ledger together before continuing, including any paired context change.
   Cancellation retires outstanding approvals and closes unstarted proposals.
   A live executor cancelled at the post-STARTED publication gate closes the
   admitted call without launching it if it can verify launch never occurred.
   In-flight execution is drained. A crash after STARTED and before terminal commit
   requires reconciliation even if invocation might never have begun. A retained
   result can be copied again without another invocation.

#### Diagram iterations and scenario cross-check

The first pass traced compiled ownership and found the mock-era diagram had
placed runtime responsibilities in the CLI. The second followed a completed
provider turn through ASK, schema, scope and dispatch. It exposed the split
declaration paths and the current ordering of ASK, scope and schema validation.
The third followed interruption, checkpoint faults and native scope replacement.
It made publication, exact authorization and the three durable checkpoints
separate gates. Details and independent reviews are tracked under `32b5102`.

| Trace | Diagram check | Evidence needed for the refinement |
|---|---|---|
| [15](scenarios/15-multi-turn-tools.md), [R04](scenarios/R04-tool-round.md) | Complete FINISH, sequential calls, result before continuation | Compare advertised names/schemas with exact dispatch identity across roles and context modes. Count one invocation per admitted call and check durable history at next send. |
| [R05](scenarios/R05-tool-denial.md), [20](scenarios/20-interrupt-and-queue.md) | No-store, schema-invalid, stale approval, cancel before launch | Verify no dispatch or STARTED on ineligible calls and on cancellation before durable admission. A schema-invalid eligible call never prompts or publishes a replacement scope. A duplicate or late answer never reopens a proposal. |
| [R04](scenarios/R04-tool-round.md), [13](scenarios/13-session-persistence.md), [L01](scenarios/L01-terminal-reconcile-identity.md) | Restored PROPOSED versus uncertain STARTED, including the post-save publication gap | Verify pure preflight and fresh admission for PROPOSED, zero re-invocations for uncertain STARTED, and no continuation on a result-save fault. |
| [P01](scenarios/P01-instruction-support.md), [03](scenarios/03-subagent-lifecycle.md) | Unchanged and changed scope, restricted children, local/native parity | Check prior results survive scope replacement, unstarted suffix calls never launch, and native continuation waits for verified publication. |
| [06](scenarios/06-parallel-tools.md), [R09](scenarios/R09-process-timeout.md) | Sequential runtime over existing async toolkit and process supervisor | Keep the explicit toolkit batch and command cleanup contracts covered independently. |

The background-job header phase specifies a reusable bounded toolkit
validator for pre-approval and pre-scope checks. Full headless approval detail
and compatibility remain a separate contract change. The validator rejects
malformed or mismatched arguments with INVALID_ARG, unsupported schema
semantics with UNSUPPORTED, and reservation exhaustion with LIMIT. Runtime
returns an identified no-effect result for model input errors; a malformed
configured schema is an admission/configuration failure.

### Embedded background tool jobs

The [background-job diagram](background-tool-jobs.svg) and
[R10 scenario](scenarios/R10-background-tool-jobs.md) extend the existing
foreground-call lifecycle. The [PoC](../pocs/tool-use/README.md) verified that a
real model could choose a launch template, answer an unrelated prompt during
execution, and retrieve an outcome with a separate status call.

- **One call result, one independent job.** Commit the assistant and PROPOSED
  call, then STARTED and job INTENT together. At supervisor acceptance commit
  the correlated launch receipt, terminal call ledger, and job ACCEPTED together.
  The runtime retains the toolkit handle under the same guard. It can service
  later foreground turns while the job is live. On completion only the job
  record changes. A status call has its own provider call ID.
- **One owner and bounded service.** The initial profile opts in one active
  job per embedded root using exact static start/status descriptors and an
  owned V4 store. While admitted, a job pins the workspace and context binding.
  Block additional workspace mutations and child admission until it drains.
  A tool that would replace scope receives an identified refusal before
  effects. Reload returns AGAIN before retaining a new candidate so it cannot
  suppress otherwise admissible input. Fork and handoff require durable drain.
  CLI, detached controllers and delegated workers keep their existing profile.
- **Own the helper and its descendants.** Acquire the helper and its pidfd in
  one Linux operation with CLONE_PIDFD. Use pidfd readiness and waitid for the
  exact helper; existing helper-side process-group controls and subreaping own
  the command's descendants within their supported profile. Missed/uncertain
  reap is an indeterminate outcome. The parent does not signal using a
  previously recorded numeric PID. [Linux clone contract](https://www.man7.org/linux/man-pages/man2/clone.2.html)
- **Recover intent without inventing outcomes.** V4 stores typed job records
  in the same guarded snapshot, with no process IDs or handles in the payload.
  Restore converts unresolved jobs to indeterminate and refuses ordinary
  ownership. Offline recovery requires verified prior process fencing. Preserve
  a committed receipt; if one was never committed, resolve the matching call
  and job together. Retain all terminal states and reserve their storage before
  launch. V1–V3 snapshots load with no job records.

The first header pass established descriptor, call and job identities. The
second traced foreground responsiveness, process ownership and cancellation.
The third checked committed-prefix preservation, capacity and recovery across
the pre-receipt and post-receipt crash windows. R10 records the expected
observations for each pass.

### Terminal and detached job controls · draft

The [frontend trace](scenarios/R11-background-job-frontends.md) specifies
explicit primary configuration and status/cancel commands for standalone and
attached terminals. The host maps these operations to the same runtime job
identity, branch visibility and cancellation path as the embedded profile.
The detached path binds private status and approval details to a negotiated
controller lease. Watchers receive the ordinary conversation projection with
job TOOL rows summarized. A disconnected client leaves the server responsible
for continued supervision and durable completion.

## Sessions, persistence and recovery

The session is a bounded tree of structured messages and immutable shared
ancestors. Selected-path history carries roles, identified calls/results,
continuation, timing and known billing. Fork preserves old effects and identity;
selecting a nonleaf fork point leaves the active leaf intact until fresh input
creates the divergent child. Incomplete or unresolved work cannot be forked.

The store uses static backend dispatch, explicit backend-context ownership,
versioned records, immutable checkpoints, exact owner/epoch compare-and-swap
and normal/recovery guards. The file backend appends transaction deltas to a
per-session journal. A manifest publishes the committed prefix and its owner.
Each message is written once to the journal, with tool/job state changes
committed alongside their results. Older snapshot files retain their tokens
after the first journal save. The runtime syncs newly accepted assistant text
to a guarded draft after one second, including during a provider stall. Resume
commits a surviving draft as an incomplete node before fresh input. Exact
checkpoints and provider requests use the committed session tree.
Custom backend contexts outlive all guards and
`cog_store_free`; generic free does not destroy them. The
[store header](../libraries/cog-core/include/cog/session_store.h) and
[store contract](../libraries/cog-core/contracts/session_store/CONTRACT.md)
specify load, migration, atomicity and committed-prefix recovery.

A tool begins PROPOSED; denial becomes DENIED. STARTED is durably committed
before effect admission, then becomes SUCCEEDED, FAILED, CANCELLED or
INDETERMINATE. Crash-restored uncertain work refuses ordinary resume. This is
at-most-once admission; it does not make filesystem/process effects an
exactly-once transaction. Failed saves freeze further admission and retain
results instead of executing again.

A new app saves an empty durable checkpoint before publication. Explicit resume
can repair an owner-only checkpoint-zero reservation only after checked absence
of recognized legacy remnants, exact owner CAS, guard acquisition and successful
save. Inspection errors are not absence. NEW collisions remain refusals.

LIST/RECOVER need no provider, net, workspace, model or key. Recovery requires an
explicit operator fencing assertion; that assertion does not stop prior writers.
Reconciliation records one identified outcome and evidence durably without
executing tools. Ordinary resume is explicit after the ledger is safe.

For a valid live guard, INVALID_STATE alone refuses release without consumption.
OK and all other cleanup results, including IO and AGAIN, consume both backend
handle and public wrapper. Callers clear consumed aliases, never retry them and
retain cleanup errors. Wrapper storage is reserved before custom acquire
callbacks. A checked app destructor's output pointer distinguishes complete
consumption from cleanup-only retained ownership. Custom retain-on-error
backends require explicit migration; see the
[public fenced example](../tests/external-consumer/project/fenced_store.c).

## Configuration and reload

The config tree reserves aggregate node/string/transaction/validator pools at
construction. Candidate mutation, validation, commit and rollback do not grow
them. CLI precedence is explicit options, environment, bounded config file,
defaults. Credentials resolve from references into owned startup memory; they
are excluded from durable history, logs, fixtures and UI replay. See
[CLI configuration](../applications/cog-cli/CONFIGURATION.md) for exact grammar.

Reload admits model/base-URL/credential-reference changes with fixed
store/workspace/policy/capacity reservations. Preparation constructs and checks
an idle generation before transactional publication. The whole active
model/tool turn pins the old generation. Safe idle activation changes app and
core borrowed provider references before disconnecting the old provider and
clearing its secret. Failed preparation retains the running generation;
consuming cleanup errors remain errors. Resolved child copies transfer neither
source-file reread authority nor credential resolver callbacks.

### Shared provider and prompt settings

Cog owns the settings schema and resolves it for both the CLI and embedders.
Use `cog-config` for the bounded dotted-key tree and its candidate transactions.
Add file persistence at the configuration boundary so the tree itself remains
free of I/O. The Cog runtime layer resolves a committed snapshot into provider
configuration and an optional instruction snapshot. Frontends supply the
settings location and display or edit values through Cog's public contracts.

The first schema uses four named record types in the existing bounded
`dotted.key = value` syntax.

| Keys | Responsibility |
|---|---|
| `apis.<name>.*` | `contract` and `revision` select a compiled Cog adapter and its wire expectations. The contract defines request routing and encoding, authentication scheme, response framing, and continuation format. It supplies the matching prompt template. |
| `providers.<name>.*` | `api` selects the API record. `base-url`, `credential-ref`, and optional `ca-bundle` connect that API to a specific service. Multiple connections can share one API record. |
| `profiles.<name>.*` | `provider` selects the connection. `model` is the exact service model ID. `system-prompt` optionally selects a prompt record. Multiple profiles can share a connection. |
| `prompts.<name>.*` | `file` identifies the system instruction source for Cog to load. |

`openrouter.chat-completions` revision `1` selects the existing OpenRouter
adapter. It appends `/chat/completions` to the HTTPS base URL and uses bearer
auth, a JSON request body, and SSE for streamed responses. Its pinned
continuation format is `json-v1`. The adapter keeps wire methods, headers,
parsers, and prompt framing in code. The API contract establishes protocol
support. The selected model still needs the capabilities a turn requires, and
Cog's tool policy determines which configured tools can run. An unknown
contract or revision fails before credentials are resolved or requests are sent.
[Cog OpenRouter contract](../libraries/cog-provider/include/cog/openrouter.h) ·
[OpenRouter API reference](https://openrouter.ai/docs/api/api-reference/chat/send-chat-completion-request)

The offline editor accepts HTTP and HTTPS provider URLs for
`openai.chat-completions` revision 1, including self-hosted vLLM endpoints.
It resolves the named API from the candidate before validating the URL scheme.
OpenRouter connections require HTTPS. Runtime adapter availability is checked
separately from the saved settings schema.

Execution budgets resolve independently across the provider, selected model
alias and profile, in increasing priority. The settings resolver returns the
merged limits from the same committed revision as the connection. The CLI
layers the legacy file, environment and explicit flags over these defaults.
The runtime consumes the resulting numbers through its existing configuration,
instruction snapshot and child admission contracts. See the [execution limit
fields and units](../applications/cog-cli/CONFIGURATION.md#set-execution-limits-on-a-saved-connection).

The settings examples each select one profile. To combine their records into
one file, keep a single `profiles.selected` entry. OpenRouter and OpenAI Chat
Completions have compiled adapters. The Responses and Messages examples specify
proposed adapters. Chat Completions renders canonical session messages on each
request. Tool calls and results retain their IDs across compatible adapters.
Namespaced reasoning bytes remain attached to their original assistant turn.
Preflight rejects an unsupported continuation before sending it to a different
protocol. Standalone and headless CLI sessions can resolve a committed connection and model with
`--profile NAME`, including when resuming an instruction-free session.

| Cog contract and example | Wire behavior |
|---|---|
| [`openrouter.chat-completions`](examples/openrouter.conf) | OpenRouter Chat Completions with the existing OpenRouter continuation format. |
| [`openai.chat-completions`](examples/openai-chat-completions.conf) | `/chat/completions`, developer instructions in `messages`, SSE completion chunks, and `tool_call_id` on tool result messages. [OpenAI API reference](https://developers.openai.com/api/reference/resources/chat/subresources/completions/methods/create) |
| [`openai.responses`](examples/openai-responses.conf) | `/responses`, top-level `instructions` sent on each request, typed SSE events, and `function_call_output` items keyed by `call_id`. Cog replays local history with `store=false`. [OpenAI Responses guide](https://developers.openai.com/api/docs/guides/migrate-to-responses) |
| [`anthropic.messages`](examples/anthropic-messages.conf) | `/messages`, bearer authentication, `anthropic-version` pinned to `2026-10-21`, top-level `system`, and SSE content blocks. A `tool_result` references its original `tool_use` block. Preserve signed thinking blocks unchanged when replaying them with tool results. [Anthropic API reference](https://platform.claude.com/docs/en/api/messages/create) · [Thinking replay](https://platform.claude.com/docs/en/build-with-claude/thinking-tool-workflows) |

Record names are single segments. `selected` is reserved in `profiles` and
`providers`, where `providers.selected` has existing CLI semantics. A provider
connection can specify a CA bundle. Prompt paths are relative to the explicitly
configured settings directory and use the bounded instruction reader. A profile
with a system prompt requires an owned, context-aware store. A profile without
one keeps instruction-free startup available. Keep legacy `--config` inputs
and the current explicit CLI/environment precedence working. Reject missing
references, unsupported adapters, and scalar values that cannot round-trip
through the file grammar. Editing or listing settings resolves no credentials.

Model catalog discovery is an explicit read-only provider operation. The CLI resolves a committed connection independently of profiles, drives a bounded catalog GET through cog-net, and prints the provider-validated IDs. Catalog availability has no bearing on offline model alias resolution.

The installed `cog config` editor exposes `list` for schema inspection.
A collection selects a record type and a user-chosen name identifies the
instance. Filling a declared field creates the staged record. Unknown fields
fail at edit time; commit checks required fields and named references.
The editor also supports provider-local model aliases (`id` and an optional
`defaults` reference), a `parallel-tool-calls` model default or per-offering
override, and agent instruction sources and ordered, space-separated profile
names. The installed settings API resolves a committed profile or an agent and
its profile from a single file read. The selection carries the adapter ID,
connection, model and offering overrides along with any relative instruction
paths. The CLI uses the same profile resolver. A runtime host can prepare a
snapshot with the bounded settings source reader. The reader loads the prompt
as host instructions and parses the selected agent under the host's model,
tool policy and limits. Compatible pinned resume restores the saved snapshot.
The noninteractive commands are documented in the
[CLI configuration reference](../applications/cog-cli/CONFIGURATION.md#offline-settings-commands).

The file-backed interface supports UCI-style `get`, `show`, `set`, `delete`,
`changes`, `commit` and `revert`. An editor's candidate persists between
invocations and is scoped to that editor or named edit session. A commit
validates a temporary tree transaction, including profile references, then
checks its base revision under a stable writer lock. A failed validation can
reset the temporary transaction while the persisted edits remain available for
repair. A stale candidate remains available for inspection or revert. Write
the complete replacement to a private sibling file, sync it, rename it over
the committed file, and sync the parent directory.
An error before rename leaves the previous file in place. A directory sync
failure after rename reports indeterminate durability and requires a fresh
read before retry. Revert discards only the editor's staged changes.

Commit saves settings for subsequent starts. A running runtime applies a
committed revision on explicit reload. The resolver reads the selected prompt
as `COG_INSTRUCTION_HOST`, resolves the credential reference in host memory,
and prepares an immutable provider generation. For new durable sessions, Cog
binds the prompt through an instruction snapshot. Resuming a pinned session
requires a model and template compatible with the checkpoint and restores the
recorded prompt bytes. Report a mismatch before sending and let the caller
choose a compatible profile. An instruction-free session requires explicit
legacy adoption to gain a pinned context. A prompt refresh in a pinned session
uses the instruction replacement API. A model/template change supplies a matching
snapshot to `cog_runtime_reload`, so both activate together at safe idle.
Failed local resolution or preflight leaves the active generation in place.
Startup and reload validation are traced in [scenario 08](scenarios/08-config-reload.md#shared-settings-store).

## Headless control, children and handoff

The coordinator owns the canonical projection and UI listener; the orchestrator
owns a separate worker-control fabric. Each endpoint has one receive/service
owner. All peer references are fabric-scoped. Kernel PID/UID, immutable owned
spawn identity and matching bootstrap must agree before a worker becomes READY.
Same-UID UI clients are inside the local trust boundary.

One bounded logical controller lease authorizes mutations; watchers are
read-only. Exact command identities and retained original bytes distinguish
transport acceptance, semantic completion and receipt consumption. Duplicate
commands repeat retained results without repeating effects. Reconnect HELLO has
its own receipt lifetime; it cannot acknowledge an unrelated pending command.
Retired/expired identities cannot gain new authority by retransmission.

The projection is bounded and separate from execution. CGD1 snapshots contain
visible active/incomplete state; CGR1 retention carries DATA/GAP/CURSOR; CGV1
replacement anchors the canonical view. GAP requests atomic replacement, never
model/tool replay. Prompt delivery must succeed before ASK can authorize work.

Core reserves agent records, copied config and leased SPAWN/CANCEL intent
events. Application dispatch executes locally or forwards to an authenticated
owned worker. CGA1 updates retain exact attempt/epoch/sequence identity until
copy/ack/release; terminal results remain readable until release. Remote terminal
UPDATE receipt consumption precedes physical slot reuse. Transport-copy
ownership, semantic request ownership and reply-delivery retention remain
separate, with bounded resend eligibility and unchanged operation deadlines.

At launch the coordinator records which delegation options the parent can use.
It passes those capabilities to the executor before provider preflight. Both
prompt compilation and direct tool JSON use them to declare named profiles and
background delivery. Admission checks the same capabilities before starting any
child. The canonical descriptor remains the identity for grants and saved
instructions. A staged parent carries the coordinator’s named-profile capability
across handoff. Only a parent with durable child-result retrieval offers
`read_child_result` or refers the model to it when a reply exceeds inline capacity.

The installed headless coordinator resolves each optional `delegate.tasks[].profile` at
group reservation. Provider settings, credential, trust bundle and child prompt
are pinned before STARTED. An omitted name inherits the active parent generation.
Local and native children use the same configuration and restricted prompt.
Workspace discovery, durable store defaults and Unix socket names belong to the
installed CLI. The UI listener claims the configured address before creating the
root session, so concurrent default launches cannot replace the running host.

Child permissions/limits intersect the parent profile; inherited ASK on
noninteractive children denies before effects. Children cannot recursively
delegate. Worker failure freezes uncertainty and drains/reaps owned processes;
it grants no automatic replay or replacement of an admitted attempt. Logical
child capacity is separate from primary/staged physical executor slots.

Handoff orders QUIESCE, guarded CHECKPOINTED, target PREPARED, source guard
release, exact owner CAS, target guarded READY, route publication and ACTIVATE.
Disposal receipts precede slot reuse. Failed release/CAS never thaws the old
source or rewinds the epoch; cleanup errors cannot become success evidence.
Only the exact quiescent same-host checkpoint transfers. Detailed private wire,
receipt and phase design is archived under `tix show 035219b`, `300e835`,
`4536a17`, `5b90444` and `2fee64f`; declarations remain beside the implementation
in [control.h](../applications/cog-cli/src/control.h) and
[handoff.h](../applications/cog-cli/src/handoff.h). The private host runtime is
not an installed public embedding API.

## Observability

Static field/sink tables, a bounded explicit span stack and fixed connection
snapshot slots share a caller-owned obs context. No ambient global/TLS span or
per-call key registration exists. The transport owns actual connection facts.

An optional constructor-borrowed numeric net callback copies values, checked
callback-time timestamps and prepared scope into a host-owned bounded bridge.
The host drains outside net/provider callbacks into sanitized obs rows.
Request metadata pins its real configuration generation through reload. Only
an admitted app retry emits RETRY; readiness reflects actual DNS/TCP/TLS state.
Provider/tool duration, status and usage availability are typed and explicit.

Credentials, URLs, bodies, tool arguments/results and opaque continuation are
absent from diagnostics. Callback/bridge/sink failure stops later admission
through normal cleanup while preserving the primary request/effect outcome.
It never makes a completed POST or tool replayable. Diagnostic borrows end
before obs destruction; bridge storage outlives net destruction.

## Development and verification

Every design decision, gap and implementation task belongs in `tix`. Amend
headers first, trace end-to-end scenarios, complete at least three full passes
and one additional final review before implementation. Keep current decisions
here, detailed module contracts beside their code, and ongoing ownership,
dependencies, review notes and dated evidence in tickets. Do not create another
Markdown WBS or per-ticket progress report in `docs/`.

All original 01–20 traces, R01–R18 and L01 remain in `scenarios/`, with sequence
diagrams, header coverage and gap analysis. The original 01–10 executable cases
live in `tests/scenarios`; 11–20 live in `applications/cog-cli/tests`. Release
coverage maps the actual assertions, including 05b, rather than inferring
conformance from names alone. Research and standalone `pocs/` are supporting
evidence, not linked production implementations.

Run strict builds, meaningful contract/negative and integration/scenario tests,
standalone public headers, separate sanitizer profiles and installed/relocated
consumer checks as appropriate. Commands are in [README](README.md); exact
accepted historical selections and limits are in [RELEASE](RELEASE.md).
Keep builds/logs inside checkout-local `build*` directories and git worktrees
beside the checkout under `../cog-worktrees/`.

The completed implementation trees are `tix wbs 96d36f6` (original engine/mock
baseline) and `tix wbs 2b9d0ea` (real client). The latter retains A–Q package
dependencies, O's source/review/integration/finalize tickets and later fixes.
`tix show bcc629b` maps all removed document paths to their verbatim ticket
records, with source revision and content hashes. Historical draft/gate wording
in those attachments does not supersede current headers or reopen completed work.

Embedded controllers can opt into foreground tool output in acknowledged runtime
views. Tool previews share the transient node ID and incomplete status used for
assistant text. The terminal tool result remains the durable record. A separate
optional transport inspector exposes HTTP message bytes to the host for
node-scoped examination. The existing lifecycle observer remains payload-free.

### Ordered parent turns

The [ordered turn scenario](scenarios/ordered-parent-turns.md) specifies
admission, batching and branch recovery for project `d3dea29`. The
[turn event contract](../libraries/cog-core/include/cog/turn_event.h) defines
source identity and projection to provider history. The owner checkpoints admitted inputs, seals one ready prefix, and records dispatch intent before provider I/O. The parent may change provider or model while its stream, background job or child is running. A validated replacement takes effect at the next compatible request boundary.
