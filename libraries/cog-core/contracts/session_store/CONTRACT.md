# session_store.h Contract

The public contract is `libraries/cog-core/include/cog/session_store.h`.
Stage 14.G.2 implements the approved version 2 transaction and same-host fencing
profile. Independent review accepted `619fa0a` after the focused revisions;
merge `3c4e39c` integrates that branch with the existing F/Q deliveries.

## Constructor and dispatch ownership

`cog_store_new` validates every required save/load/append/delete/list/exists and
load_ex callback before construction. Fenced callbacks are a complete optional
group; an incomplete group or require_owner with an incapable backend returns
UNSUPPORTED. Compression is unsupported. A custom backend receives exactly the
borrowed `backend_context`, including NULL for stateless implementations. The
wrapper neither interprets nor destroys it. Builtin contexts are constructor-owned.

The file constructor copies base_dir (default `.`) and reserves four buffers.
The decode descriptors and record-range index/comparison each use
`max_record_bytes` (default 16 MiB). Transaction encoding and payload storage
each reserve twice that budget plus 256 bytes for framing. These buffers never
grow during operations. The record limit bounds the logical snapshot and codec
workspace. The committed log may exceed it.
Save, append, owner_read, CAS, guard borrows/returns and checkpoint save perform
no runtime allocation. Directory scans use Linux getdents64 into fixed caller
storage rather than opaque allocating DIR handles. List is an explicit caller-owned output constructor;
load/checkpoint_load call the explicit session restore constructor; owner_acquire
and owner_acquire_recovery construct a separately matched guard. Free requires
all guards released, and never silently releases live ownership.

The null backend is nondurable: save and append return UNSUPPORTED, load and
delete return NOT_FOUND, exists is false, and list constructs an empty list.
It cannot satisfy require_owner or authorize a durable tool intent.

## File representation and commit point

```
base_dir/.cog-domain.lock             stable ownership-domain anchor
base_dir/session_id/.owner.lock      stable independently opened session anchor
base_dir/session_id/manifest.bin     single atomic owner/data authority
base_dir/session_id/transactions.bin  committed transaction prefix plus possible unpublished tail
base_dir/session_id/stream-draft.bin optional visible text for the current response
base_dir/session_id/generation-*.bin legacy immutable snapshots, when present
```

Integers use little-endian uint64 values. Checksums use FNV-1a 64-bit for
corruption detection. The 88-byte log manifest is the commit point.

| Offset | Field |
| --- | --- |
| 0 | Eight-byte `COGMAN3\0` marker |
| 8 | Manifest version, 3 |
| 16 | Latest committed generation |
| 24 | Exclusive end of the committed log prefix |
| 32 | Checksum of the latest complete transaction |
| 40 | Owner epoch, or zero for unowned |
| 48 | Owner process incarnation, or zero for unowned |
| 56 | First journal generation |
| 64 | Start of the latest transaction |
| 72 | Last legacy snapshot generation, or zero |
| 80 | Checksum of the preceding 80 bytes |

Each transaction starts with the eight-byte `COGTXN1\0` marker, followed by
generation, payload length, payload checksum, equivalent complete snapshot size
(including the legacy envelope), prior transaction checksum (zero for the
first), and the checksum of the preceding 48 header bytes.

The payload starts with active node ID, node ID high-water, audit high-water,
context high-water, binding high-water and selected binding ID. It then records
the one-byte inspection flag and five counts in section order. The first
transaction adds a byte length and the two legacy-format strings for session and
parent IDs. The sections that follow hold nodes, tool ledger, contexts, bindings
and jobs in that order. They use the existing record codecs and append the
binding ID to each node. Each row has a destination ordinal and a byte length.
An all-ones ordinal ends its section. A one-byte flag at the start of the ledger
section declares whether it contains aliases. A ledger row with length zero
then carries the source ordinal from the preceding generation. Only inserted
nodes, added contexts and bindings, and added or changed ledger and job rows
need to appear in a delta.

Under the same writer lock, a writer validates the authoritative checkpoint
and the prospective changes. It appends the transaction and syncs the log.
Before the first log publication it also syncs the log's directory entry.
It writes and syncs an exclusively created `.manifest.tmp`, renames it over
`manifest.bin`, then syncs the session directory. Stale temporary names are
detached before creation. New anchors are synced through the session and base
directories. The base directory's parent is synced before ownership-domain
creation or publication, including retry after uncertain directory creation.

A failure before manifest replacement leaves the old committed prefix
authoritative. Readers ignore any bytes beyond that prefix. A writer may
truncate only the unpublished tail before retrying under the exclusive lock.
A missing or corrupt committed byte fails closed. A failed final directory
sync returns IO for save and INDETERMINATE for owner CAS. The held guard blocks
new execution borrows after uncertain save publication. An identical owner CAS
retry revalidates and syncs the current data, manifest and directory.

Exact journal loads replay the committed prefix through the requested token.
Replay tracks file ranges for selected records and materializes each selected
record once. Existing `COGMAN2` manifests and `COGGEN2` snapshots remain
readable. A first successful write starts the journal at a new generation
with one baseline. Legacy snapshots and their exact generation tokens stay
in place. Loading, listing and inspecting never migrate any files.

## Streaming draft and resume

The owned file backend can sync a draft under the same normal owner guard as
the active committed parent. Each call takes the last acknowledged text offset
and the next accepted UTF-8 span. It appends only that span and syncs the file.
The same atomic manifest then publishes its committed end and checksum.
A manifest with a draft uses `COGMAN4\0`, version 4, and 112 bytes. It keeps the
fields through offset 72. Offsets 80, 88 and 96 hold the active parent node ID,
draft byte length and whole-prefix checksum. Offset 104 holds the manifest
checksum. Draft publication leaves the session generation unchanged.

Draft reads require a normal owner guard. A failed append before publication
leaves its previous prefix readable and retry discards only the unpublished
tail. An uncertain manifest sync blocks new execution borrows. Ordinary
checkpoint loads and public inspection retain the exact committed tree.
An unrelated save that keeps the same active parent and context binding
preserves the draft reference. A save which advances the active node or context
drops that reference in the same atomic publication. The file is reused for
the next draft.

The runtime arms a one-second monotonic deadline at the first unsynced text
delta. It flushes that text when the owner loop reaches the deadline, including
if the transport is stalled. Terminal success, cancellation and failure use
their ordinary immediate message save. On normal resume the runtime acquires
ownership, verifies any draft, appends one incomplete assistant node with its
text, and saves it before accepting input. The ordinary continuation gate keeps
the interrupted reply out of provider history. Tool calls, arguments and
provider continuation are handled by the normal terminal message path.

## Monotonic committed history

Every save/append, including direct builtin callbacks and require_owner=false,
locks and validates the current committed generation before comparing data.
The complete canonical codec bytes of each retained node must match: identity,
parentage, stable sibling order, legacy fields, structured messages, exact
opaque bytes, usage, timing, cost and provider diagnostic fields. All old nodes
remain, allocator/audit high-water never decreases, and newly introduced node
and audit identities exceed the committed high-water. A replacement object
using the same session ID cannot erase history or rebind identities.

Every prior ledger key and immutable audit prefix remains. Only approved
PROPOSED->STARTED/DENIED and STARTED->SUCCEEDED/FAILED/CANCELLED/INDETERMINATE
transitions are accepted by ordinary save. Final outcomes/results cannot change.
Existing ledger updates require save; append accepts exactly one new node with
unchanged prior ledger state and uses the same complete transaction. Unresolved
old work prevents unrelated newly inserted work. Invalid associations return
PROTOCOL; valid but nonmonotonic changes return INVALID_STATE, without publication.

Recovery-only saves allow only conservative STARTED->INDETERMINATE normalization
and explicit audited reconciliation of INDETERMINATE to a supported final state.
All old messages remain byte-exact; newly added nodes must be matching results
for preexisting uncertain calls, never new user/assistant/tool-call work. Recovery
guards refuse execution borrows, append and checkpoint save, even after the final
uncertainty is closed. Release, CAS a new epoch against the resulting exact
checkpoint, then acquire an ordinary guard to resume execution.

## Locks and ownership

Bootstrap and deletion serialize through the stable base ownership-domain lock.
All writers, CAS and acquisition use independently opened flock descriptions
with CLOEXEC; contexts in the same process contend. An ordinary live matching
guard holds the lock across save operations. Unguarded saves cannot change
owned state, regardless of require_owner. CAS returns AGAIN while a guard or
writer holds the anchor; it compares exact old owner and latest checkpoint,
checks monotonic epoch without wrap, and publishes owner+checkpoint in one
manifest transaction. Adopting an unowned structured checkpoint validates
the exact data. A v1 session needs an explicit save before adoption. Coherent
PROPOSED may acquire a normal guard. STARTED/INDETERMINATE requires the explicit
recovery path.

No store path unlinks or replaces either anchor. Any session containing an
ownership anchor or manifest is undeletable through delete/delete_, including
unowned structured sessions after every guard releases. Only unowned legacy
deletion is supported, with a complete known-file preflight before any removal. An operator
must not externally remove/replace lock anchors while the store is in use.
Callers fence/reap any old owned process group before admitting a fresh process
incarnation; the store does not pretend an OS lock alone proves remote effects.
Fork/exec callers must close inherited descriptors in their child before doing
work; CLOEXEC prevents retention after exec. Library code does not fork commands.

A guard retains its store/context lifetime and counts bounded execution
constructor borrows. Release refuses live borrowers. Checkpoint save also
requires no borrowers, no unresolved effects and a complete selected replay path.
Exact checkpoint load never substitutes latest and never activates execution.

## Load, legacy migration, paths and limits

Public loads decode into reserved workspace then call cog_session_restore to
validate full tree/ledger/audit/branch semantics and normalize committed STARTED
to INDETERMINATE. Raw codec decode deliberately retains STARTED for writer diffs.
Failed public load sets out=NULL; report and owner/checkpoint outputs remain
unchanged on failure. Load never rewrites disk. No advisory index is required.

The original v1 meta.json/nodes.jsonl input is preserved. Replay-safe text
migrates only in memory. Explicit save starts its journal. Unidentified legacy tools
require INSPECT and cannot invent call IDs or authorize replay. Embedded-NUL
legacy fields that cannot be represented losslessly return UNSUPPORTED. Tail
recovery is optional and discards only one unterminated record beyond the
validated committed v1 count. Legacy binary snapshots and committed journal
records fail closed on truncation or corruption, independently of v1 tail recovery.

Session IDs are nonempty printable path components excluding slash, backslash,
`.`/`..` and the reserved `.cog-domain.lock`. Controls fail INVALID_ARG; lengths
over 128 bytes fail OVERFLOW. Descriptor-relative no-follow file/directory opens
prevent symlink traversal. max_sessions holds the stable ownership-domain admission lock through
counting/publication, including owner bootstrap, so distinct session IDs cannot
oversubscribe it. Concurrent admission may return AGAIN; after the winner commits
a full store returns LIMIT and never prunes stored sessions. Capacity failures return LIMIT without publication.

## Frontend history inspection

A frontend opens a store on its owning thread and calls
`cog_store_history_list` with a count limit. The file backend returns a sorted,
owned result or an error with empty outputs. It checks the count before
allocating. The existing custom backend interface has no bounded list callback,
so custom backends may continue to use `cog_store_list`.

The frontend passes a selected ID to `cog_store_history_load`. The file backend
pins the generation from the published manifest and materializes that exact
committed tree within the configured checkpoint capacity. A newer commit from
another context may become visible on the next call. The returned owned session
supplies node and parent IDs through `cog_session_snapshot_view`. The report
identifies the generation and preserves uncertainty about prior tool and job
effects. An absent session or owner-only reservation returns NOT_FOUND. Loading
history acquires no execution guard, recovers no streaming draft, and performs no
provider or tool work. Resume, fork, and recovery retain their existing authority
checks and APIs.

## Executable evidence

`test_session_store` covers public lifecycle/error paths, journal checkpoints,
constant bytes per equally sized message, branching within the saved preorder,
logs larger than a snapshot budget, replacement-save refusal, list order,
limit rejection without pruning,
opaque embedded-NUL bytes, known usage, explicit v1 migration and exact custom
backend_context/public snapshot restore. `test_session_codec` opens a legacy
binary fixture, continues it through the journal and loads the original token. `test_store_adversarial` covers exact
old checkpoints, stale CAS/guards, same-process contention, borrow lifetime,
PROPOSED eligibility, recovery-only normalization/reconciliation, replacement
result immutability and corrupt-latest refusal without fallback.

`test_store_fencing` uses real fork+exec children and independently opened locks,
SIGKILL/reap after durable STARTED, fresh-epoch recovery, and anchor inode
stability. Test-only linker wrappers inject EIO and abrupt process exit at write,
sync, unlink and rename boundaries of STARTED->SUCCEEDED+result publication
and owner CAS. A retry fixture also injects unpublished-tail truncate failure. Every restart observes exactly complete old
or complete new state, old exact checkpoint remains valid, and identical CAS
retry durably resolves uncertain publication. The same test injects every store
constructor allocation failure and proves zero direct Cog allocations during
save/read/CAS/checkpoint/borrow/release (explicit guard constructor OOM is tested).
The wrappers call real syscalls and are absent from production builds. A
deterministic multiprocess admission race verifies max_sessions across distinct
IDs. A retained manifest-temp hardlink fixture and injected unlink EIO verify that retries
preserve the committed manifest and journal prefix. Successful or uncertain publication marks
source nodes committed; generic custom-save bookkeeping is conservative on IO,
and reset/discard cannot erase those source nodes, including live occupied slots
beyond holes left by discarded drafts. Parent-directory syscall ordering is
verified for first save and owner bootstrap; injected parent fsync EIO prevents
publication and retry confirms durability through EEXIST. These are filesystem
ordering/failure tests, not a simulated power-loss guarantee.

Seven targeted CMake tests pass under C11 Werror and ASan/UBSan with leak
detection. These are targeted G evidence; unrelated provider/application delivery
and broad package integration are separate gates. Independent review and combined
G/Q integration evidence are recorded below.

## Stage 14.G private codec boundary (implemented)

`session_store_codec.c/.h` encodes public snapshots as explicit little-endian
scalars with an 8-byte `COGSNAP2` version marker, explicit presence/length byte
strings, binary64 bit patterns, complete nodes/messages/opaque/usage and
ledger/audit records. No native structs, padding, pointers or platform indexes
are serialized. The transaction backend wraps this payload in a checksummed
immutable generation; the codec itself neither publishes files nor grants
execution ownership. Constructor-owned input/output and descriptor scratch are
supplied explicitly; encode/decode never allocate or grow memory.

Binary decode retains committed STARTED exactly for monotonic diff comparison.
Public load must pass the decoded snapshot through `cog_session_restore` for
full tree/association/audit validation and conservative INDETERMINATE
normalization. A successful raw decode is not replay admission. Failure leaves
the output snapshot unchanged; scratch/output bytes may have been consumed.

The v1 migration parser accepts the original writer's fixed meta/node schemas,
canonical base64, checked integer/scalar values and valid UTF-8 text. It rejects
duplicate/unknown members, malformed complete records, missing committed
records/bytes and unsupported versions. Optional recovery only discards one
unterminated record beyond the metadata's complete committed record count.
Unidentified legacy tools require INSPECT and never acquire invented call IDs.
Legacy embedded-NUL/nonrepresentable tool strings or invalid UTF-8 text return
UNSUPPORTED without rewriting the source; those old files remain available for
external forensic inspection. No truncation or guessed replay is performed.

`tests/unit/test_session_codec.c` directly verifies exact byte round trips,
opaque embedded NUL, usage, committed STARTED vs restored INDETERMINATE, every
binary truncation boundary, descriptor/encoded capacity failure, unsupported
wire versions, trailing bytes and strict v1 migration/inspection/tail behavior.
Targeted C11-Werror and ASan/UBSan codec/session executions pass. This evidence
does not alone establish atomic manifest transactions or ownership fencing;
the separately reviewed transaction/fencing tests above cover those boundaries.

Additional codec adversarial coverage mutates every byte of a valid structured
record and checks bounded decode/restore without effects, exercises arbitrary
scratch-buffer alignment, duplicate v1 fields, noncanonical base64 padding and
embedded-NUL legacy payload refusal. Scratch allocation aligns actual addresses,
including callers that supply an unaligned byte-buffer start.

## Independent acceptance and combined G/Q integration

Tickets `f94a903`, `953ed5c`, `0a33dd7` and `b8a6fc1` record independent
review, merge and combined validation. Review rejected branch-local result
omission, divergent-draft active selection, a legacy helper regression, sparse
source commit marking and missing store-root parent durability. The accepted
branch also fixes the independently reproduced temporary-hardlink checkpoint
corruption, global session-count admission race and persisted PROPOSED denial.
All reviewed fixes remain in the merge history.

The merged `test_core_service` target links the real `cog-core`, `cog-ipc` and
`cog-obs` archives, including the migrated session/store implementation; it uses
no isolation store double. F transport and Q scheduler CMake registrations are
preserved additively. Twenty-seven targeted tests pass in Debug C11 Werror and
ASan/UBSan with leak detection: the seven G suites, core/service/event/state/
handler/result/tool/IPC/observability units, five core/store integration tests,
and executable scenarios 13/14. Scenario 13 now uses identified assistant calls,
durable STARTED and a correlated final result; scenario 14 preserves shared
ancestor identity and verifies immutable ancestry and independent child metrics.
Legacy core fixtures now zero-initialize complete messages, exclude the text
terminator from UTF-8 byte lengths, provide mandatory custom load_ex and expect
the approved v2 deletion refusal.

Independent reproducers under `/tmp/g2-independent` also pass strict and
sanitizer builds for sparse committed slots, base-parent descriptor syncing,
post-link cleanup EIO/retry, and concurrent max_sessions admission. The permanent
fencing suite covers 16 save and 11 owner CAS syscall boundaries with EIO and
process-exit injection. These checks establish the tested ordering and restart
behavior; they do not simulate a physical power failure.

This is a library delivery gate, not the full application/release gate. The
default full build still stops at the old fake provider vtable's missing poll
initializer in `test_core_provider.c`, owned by H integration. Legacy unit-agent
expectations still assume dynamic results/256 default records rather than Q's
constructor-reserved buffers/16 default slots; release ticket `b569276` tracks
that migration. H/K must finish the real provider/tool conversation loop and
remaining application scenarios. I/J/L/N/O and full installed packaging/release
gate P remain separate; no live or paid model calls were used here.

## Draft v3 instruction context extension

The new `session.h` context/binding APIs and `session_store.h` v3 suffix are
header-first contracts, not implemented by the v2 baseline above. Context IDs,
revision IDs and node associations are immutable. A branch explicitly selects
its recorded or same-leaf pending revision; it cannot inherit a sibling's latest
activation. Reset/discard cannot erase context history or binding anchors.

`COG_STORE_CAP_CONTEXT_V3` is required before instruction-aware load and is
independently checked before any context-bearing save/append/checkpoint callback.
Unknown/unsupported required capabilities fail before callbacks. Custom backend
source must be recompiled for the appended vtable field; binary compatibility
with an old shorter table is not claimed. The whole checkpoint atomically stores
messages, ledger/audit, opaque context bytes, binding revisions and node bindings.
Recovery guards cannot publish contexts or change selection; reconciliation
results retain their originating assistant context.

Tests must cover sparse IDs/high-water, repeated idle publication, sibling and
nonleaf forks, explicit pending-binding selection, inactive leaf discard, blocked
anchor discard/reset, capacity-failure atomicity, malformed/cross-branch restore,
source-free v3 load, v1/v2 legacy zero initialization, unsupported custom callbacks
not invoked, recovery-only refusal, committed-data immutability, and failed-save
freeze. File loads derive context constructor reservations from validated bounded
snapshot records. Existing transaction/fencing tests must remain intact.
