# Cog — System design

Cog is a pre-alpha C11 LLM harness and agent framework. A table-driven core
routes user input, provider progress, tool results and control events through
explicit handlers. Ten libraries provide a frontend-neutral runtime and a
minimal CLI adapter for a streaming coding agent with durable sessions, policy-controlled tools, headless clients and
bounded local/native children.

Public headers define the contract. This document explains the current system
and its boundaries; implementation contracts beside each library describe
module details. [README](../README.md) has runnable commands and
[RELEASE](RELEASE.md) records the accepted code/profile and executable assertion
map. Completed plans, design passes and dated evidence live in git `tix`;
`tix show bcc629b` contains the full document migration index.

## Goals and supported scope

The delivered application streams text and structured tool calls through
OpenRouter, accepts ordered text, image, audio and video parts, reads/searches/edits a workspace, executes permitted commands,
cancels work, and resumes or forks durable conversations. It supports a detached
UI and bounded delegation across local executors and owned native workers.
The public C libraries remain embeddable with explicit startup and teardown.

The supported transport profile is Linux/POSIX, HTTPS with a c-ares primary
resolver, fresh HTTP/1.1 connections and application-owned retry. Migration
transfers an exact quiescent checkpoint on the same host/shared store. Cross-host/live-handle migration, automatic context
summarization and a broad provider matrix remain outside this release scope.

Sessions reference immutable media by session-scoped ID. The store publishes
verified bytes before a turn references them, so replay, fork, and range reads
are independent of the original path. The selected provider operation and model
must both support the actual parts and requested output type. OpenRouter chat
can return inline images or streamed audio. Video generation has a separate
job lifecycle with persisted submission and retrieval state. See the
[media scenarios](scenarios/README.md#multimedia).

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
| `cog-cli` | Command-line options, terminal and headless-client adapters, compatibility fixtures | [CLI guide](../applications/cog-cli/CONFIGURATION.md), [public app API](../applications/cog-cli/include/cog_cli/cli.h) |

The link graph stays acyclic. Core links IPC and obs; those use the header-only
`cog::result` contract. Provider and toolkit link core; provider's OpenRouter
composition also uses net. Orchestrator links core/IPC. Runtime joins
these libraries and the instruction loader. The CLI links runtime. Core only borrows forward-declared provider types and does
not link provider, toolkit or net implementations.

The [project workspace contract](PROJECT-WORKSPACES.md) assigns workspace
selection, durable folder identity, endpoint discovery and the committed project
catalog to the runtime SDK. CLI and GUI share these interfaces.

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


## Headless control, children and handoff

The coordinator owns the canonical projection and UI listener; the orchestrator
owns a separate worker-control fabric. Each endpoint has one receive/service
owner. All peer references are fabric-scoped. Kernel PID/UID, immutable owned
spawn identity and matching bootstrap must agree before a worker becomes READY.
Same-UID UI clients are inside the local trust boundary.

The machine attach interface requests an explicit controller grant (HELLO v3).
A busy or expired lease yields a denial before the client can submit. The
browser may open a separate watcher to keep observing the selected session.

One bounded logical controller lease authorizes mutations; watchers are
read-only. Exact command identities and retained original bytes distinguish
transport acceptance, semantic completion and receipt consumption. Duplicate
commands repeat retained results without repeating effects. Reconnect HELLO has
its own receipt lifetime; it cannot acknowledge an unrelated pending command.
Retired/expired identities cannot gain new authority by retransmission.

The projection is bounded and separate from execution. CGD1 snapshots contain
visible active/incomplete state; CGR1 retention carries DATA/GAP/CURSOR; CGV1
replacement anchors the canonical view. GAP requests atomic replacement, never
model/tool replay. Machine attach stdout continues an accepted record at the
unwritten suffix when its pipe briefly fills, with a one-second write deadline.
The socket coordinator continues independently during that wait. Workspace tools
publish a bounded live tail from the existing raw output observer. Terminal
artifact storage and model-facing results retain their own limits. Prompt
delivery must succeed before ASK can authorize work.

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
An explicit aggregate child request ceiling reserves worst-case requests for
each task's effective configuration. With the ceiling omitted, round, retry,
deadline and concurrent child limits govern delegation. The parent receives the
required and remaining request credit when its group exceeds the ceiling.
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


## Instructions and tools

The instruction reader discovers bounded sources under configured roots. The
runtime binds the selected agent, skills, workspace scopes and tool grants to
an immutable snapshot. Provider preflight checks the composed request before
the session publishes a new binding. Resume and fork restore the saved bytes.
A child can narrow its parent's authority. The provider sees only the effective
declarations; execution rechecks policy and scope before each effect.

Settings-based snapshots include the Cog runtime guide as a distinct host
source. Inspection decodes the selected saved binding with fixed bounds and
returns the ordered fragments without reopening source files. At provider
compile time, Cog uses the eligible pinned skill catalog, committed profile
names and the current branch's pending reply IDs to describe relevant tool
values. The reply tool is advertised while a child request is pending. Workspace
descriptions show valid path syntax and defaults for omitted parameters. These projections are borrowed for request compilation. The pinned
descriptors and the execution-time grants remain authoritative. Each workspace
call resolves its target through the admitted reader. If the target directory
changes but its effective instruction sources, fragments and tool grants match,
the runtime retains the current instruction binding and executes the original call.
A change to effective instructions publishes a new binding. The tool result names
the changed source so the model can reconsider pending proposals under that binding.

Complete tool calls are admitted against the saved assistant proposal. Persist
STARTED before running an effect and checkpoint its identified terminal result
before the next provider request. Recovery leaves uncertain effects for explicit
reconciliation. Background jobs retain ownership across foreground turns.
See [tool admission](scenarios/15-multi-turn-tools.md),
[background jobs](scenarios/R10-background-tool-jobs.md) and
[ordered parent turns](scenarios/ordered-parent-turns.md).

## Configuration and reload

Edits change a candidate tree. Commit validates and publishes the running
configuration. A live turn pins its generation through retries and tool calls.
Prepare and preflight replacement provider and instruction settings together
before publishing them for the next eligible request. A failed edit or preflight
leaves the old generation usable. See [reload](scenarios/08-config-reload.md)
and the [CLI guide](../applications/cog-cli/CONFIGURATION.md).

The [version 1 settings tree](configuration/README.md) defines shared models,
sparse per-provider offerings, profile selection and ordered Markdown agents.
Cog validates typed `settings.json` and stores immutable committed revisions
through atomic replacement. An editor stages changes independently. A failed
schema or reference check leaves the committed plan usable. Existing
`settings.conf` revisions remain readable when there is no version 1 file.

Each profile composes its named system prompt and selected agent bodies in
profile order. Request settings resolve from explicit launch inputs, profile
fields, shared defaults, and host defaults. The provider’s effective model
limits cap the request and inform tool advertisement. Provider requests omit
bearer authentication when the version 1 connection has no credential reference.


Committed profile resolution can also retain the numeric contributions of each
layer. Independent input and output modality declarations belong to the selected
model offering. Each provider operation admits only the formats it implements.
Workers receive the same capability flags as the parent generation through the
versioned configuration capsule. The installed limit report combines that snapshot with the launch policy,
known transport bounds and optional read-only catalog data for the exact service
model. Callers can identify an absent serving ceiling separately from an explicit
request budget. Externally supplied route bounds have provenance distinct from
the local runtime. See [CLI configuration](../applications/cog-cli/CONFIGURATION.md).


### Agent configuration proposals

A project host can grant its local runtime inspection and staging tools. The
host binds the settings directory, workspace and root session. Eligible local
children inherit the binding and remain subject to their tool permissions.
The model supplies a logical target and proposed content. The runtime keeps
the validated candidate in a private settings subdirectory across reconnects.

The operator CLI and editable workbench controller review the exact before
and after values. Each decision carries a digest of the reviewed record.
Apply checks the base and validates the change under the writer lock. A changed
base requires a new proposal. An interruption with an uncertain publication
outcome requires inspecting the target before staging another change.

On a proposal-enabled host, Linux filesystem and syscall restrictions give
shell processes read access to permitted inputs and a private writable scratch
directory. File edits go through the workspace API, which protects instruction
sources and control metadata. Operator processes with direct access to the
private stores retain their authority to publish.

### Retained foreground tool output

The bounded tool-result message is the canonical input to the next model turn.
It preserves the call ID, execution status, side-effect flag and exit code.
Oversized results include a head/tail preview and an immutable artifact reference
scoped by store, session, assistant node and call ordinal. A folded conversation
can carry the reference while the original result stays inspectable. Built-in
workspace tools deliver raw output to a per-execution observer before the
normal text capture sanitizes or truncates it. Arbitrary asynchronous tools
retain the bytes their implementation actually supplies.

The file store serializes quota admission and publication across sessions. It
syncs the bytes before publishing the result reference in the next checkpoint.
A crash can therefore leave a bounded unreferenced artifact. Identical
publication is idempotent. The reference resides in ordinary tool-result text, so previous releases can
read the checkpoint. A store keeps at most
64 MiB/1,024 artifacts, a session 16 MiB/256 artifacts and a result 4 MiB.
See [CLI configuration](../applications/cog-cli/CONFIGURATION.md) for retrieval.

### Reviewed proposal session boundaries

When the host enables reviewed agent proposals, the same workspace facade
continues to own tool execution. Direct edits are restricted to ordinary
workspace content. The command helper installs a kernel filesystem policy
and syscall filter in the shell child before exec, so descendants share the
restriction while the coordinator retains its own sockets and store access.
Each workspace receives private temporary build storage. The host keeps
controller state and approval storage outside every admitted workspace.
The [toolkit contract](../libraries/cog-toolkit/contracts/CONTRACT.md#workspace-commands-in-reviewed-proposal-sessions)
specifies the deployment prerequisites and checks.
