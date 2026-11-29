# Scenario 13: Session persistence, recovery and migration

## File journal publication and restart

1. The runtime saves the user node before provider admission. The store
   validates the locked checkpoint, appends the new node and selected
   position, and syncs the journal. The new manifest publishes that
   transaction. A later save adds the assistant and proposed calls.
2. Tool intent and its terminal result use the same commit path. A crash
   before manifest replacement leaves the previous prefix authoritative.
   Retry under the writer lock may discard the unpublished tail. A published
   STARTED intent is uncertain after a crash and requires recovery.
3. On restart, `cog_store_load_ex` reconstructs the latest committed checkpoint.
   `cog_store_checkpoint_load` reconstructs the exact requested prefix or
   reads the original file for an earlier v2–v4 token. An existing snapshot
   session starts a journal on its next successful save.

The store, codec and fencing tests cover constant bytes per equally sized
append, fork order, logs larger than the snapshot budget, retention of the
original checkpoint after migration, and failures at publication boundaries.

## Crash during a provider stream

1. Accept text after the prompt checkpoint. The runtime arms its one-second
   deadline and advances it through the normal service loop while the provider
   is stalled. Each timed flush syncs only the new text bytes and atomically
   publishes the draft frontier without advancing the session checkpoint.
2. Kill the process after two flushes. The exact prompt checkpoint remains
   readable. Explicit resume takes ownership and commits the surviving draft
   once as INCOMPLETE. A subsequent resume sees the same node.
3. Submit fresh input. It creates a sibling of the interrupted assistant node.
   The provider receives only that selected, replay-safe path.

`cli-session-ux` runs the SIGKILL trace with a delayed mock provider.
`unit-store-fencing` injects a prepublication failure, retries the append, and
verifies that finishing the reply retires the draft. `runtime-headless` checks
that pinned instruction preflight uses the same replay-safe parent while the
runtime view exposes the incomplete node.

## Browse history while a runtime owns the session

1. A frontend opens a separate store context and calls
   `cog_store_history_list` with its session count limit. If the list exceeds
   the limit, the call returns LIMIT and exposes no partial list.
2. The user selects a session. `cog_store_history_load` opens the published
   checkpoint in inspect mode. An owner-only reservation returns NOT_FOUND.
   A committed checkpoint returns its exact generation and uncertainty counts,
   even while another context holds the execution guard.
3. The frontend reads the branch tree with `cog_session_snapshot_view` and
   releases the owned session with `cog_session_free`. An active streaming
   draft stays out of the tree. A later load sees newly published replies
   without changing a previously loaded tree.
4. A subsequent resume request still goes through runtime ownership admission.
   In the GUI, the user can browse a session while its owner is live, then
   resume only after the owner has released it.

`unit-session-store` covers the bounded listing and absent session.
`unit-store-fencing` covers the live guard, draft exclusion, stable checkpoint
identity, and uncertain job evidence. The GUI browser suite exercises browsing
with a competing owner, resume, and branching.

## Original snapshot trace

Stage 14.D pass-2 retrace from public-contract baseline `29b41e8`.
This replaces the earlier schematic SVG as the normative call trace. The SVG is
retained as historical design material and is not current API coverage.

### Sequence diagram

```mermaid
sequenceDiagram
    participant App
    participant Session
    participant Store
    App->>Session: cog_session_append(structured message)
    App->>Store: cog_store_save(session)
    Store->>Store: write immutable v2 generation; fsync; atomic manifest
    App->>Store: cog_store_load_ex(id,REPLAY,report)
    alt v1 text-only
      Store-->>App: migrated in memory; no rewrite until explicit save
    else v1 unidentified tools / unknown version
      Store-->>App: refuse replay; explicit INSPECT only for legacy tools
    else v2 STARTED ledger
      Store-->>App: INDETERMINATE; replay_safe false
    end
```

## Exact public-header coverage

Names below are exact declared functions, types, enum members or struct fields;
application-only policy/envelope steps are identified explicitly rather than
presented as library calls. Each header path names the declaring public file.

| Trace step | Exact declaration / member | Declaring header |
|---|---|---|
| Store construction / format | `cog_store_new`; `cog_store_config_t`; `COG_STORE_FORMAT_V2` | [libraries/cog-core/include/cog/session_store.h](../../libraries/cog-core/include/cog/session_store.h) |
| Atomic generation write | `cog_store_save`; `cog_store_append`; `cog_store_vtable_t.save`; `cog_store_vtable_t.append` | [libraries/cog-core/include/cog/session_store.h](../../libraries/cog-core/include/cog/session_store.h) |
| Explicit load policy / report | `cog_store_load_ex`; `COG_STORE_LOAD_REPLAY`; `COG_STORE_LOAD_INSPECT`; `cog_store_load_report_t` | [libraries/cog-core/include/cog/session_store.h](../../libraries/cog-core/include/cog/session_store.h) |
| Structured copied node | `cog_session_append`; `cog_session_add_message`; `cog_node_data_t.message` | [libraries/cog-core/include/cog/session.h](../../libraries/cog-core/include/cog/session.h) |
| Persisted text/tool/opaque/usage | `cog_message_t`; `cog_message_tool_call_t`; `cog_message_opaque_t`; `cog_usage_t` | [libraries/cog-core/include/cog/message.h](../../libraries/cog-core/include/cog/message.h) |
| Uncertain effect state | `COG_TOOL_EXECUTION_STARTED`; `COG_TOOL_EXECUTION_INDETERMINATE` | [libraries/cog-core/include/cog/session.h](../../libraries/cog-core/include/cog/session.h) |

## Ownership, errors and adversarial branches

- Existing storage is v1, not unversioned. Text-only v1 can migrate in memory; explicit save writes v2. Unidentified v1 tools cannot receive invented IDs or silently become replay-safe.
- v2 retains complete assistant/tool associations, exact opaque byte lengths/namespace/format, usage-known bits and branch-local execution ledger.
- Only opt-in recovery of one unterminated final record after a validated committed prefix is permitted. Middle corruption, bad complete records, unsupported versions/metadata and invalid associations fail.
- Save publishes one durable generation manifest after fsync; independently replacing node/index files is not atomic. IO around publication is uncertain and cannot admit effects.
- STARTED loading becomes INDETERMINATE, even if a crash may have occurred before the actual effect. Missing derived index may rebuild only from validated authoritative log.

## Gap analysis and release amendment

No public `cog_session_save/load/serialize/deserialize` or `file_save` function exists; the store owns those boundaries. Custom backends require the new load_ex operation and must reject unsupported format/semantic capabilities. Actual v2 codec/migration remains gated delivery G.

## Executable evidence and required follow-up

Existing baseline test: [`applications/cog-cli/tests/test_13_session_persistence.c`](../../applications/cog-cli/tests/test_13_session_persistence.c). It exists as historical
engine/mock application evidence. It was not rerun in this design-only pass and
does not prove the new mandatory headers, real transport or durable-tool behavior.

Future conformance requirements: v1 text migration/no implicit rewrite; unsafe v1 INSPECT; opaque exact roundtrip; crash at every STARTED/final save boundary; malformed middle/tail and manifest failure injection.

Header tracing is complete only where the gap analysis says so. Production
implementation and executable scenario migration remain gated by pass 3 and the
independent final review; no passing runtime result is inferred from these tables.

## Pass-3 recovery retrace (E01)

A crash leaves STARTED as INDETERMINATE. Ordinary guard acquisition still refuses
execution. After fencing/reaping the old incarnation and admitting a fresh epoch
against the exact latest checkpoint, an explicitly authorized operator uses the
restricted recovery path below; there is no automatic task or tool replay.

```mermaid
sequenceDiagram
    App->>Store: cog_store_owner_acquire_recovery(id,current_owner,guard)
    App->>Session: cog_session_reconcile_tool(assistant,id,resolution,identified_result)
    App->>Store: cog_store_save(reconciliation only)
    App->>Store: cog_store_owner_release(recovery_guard)
    App->>Store: owner_read; owner_compare_exchange(NEW epoch,exact checkpoint)
    App->>Store: cog_store_owner_acquire(normal guard) only after safe validation
```

| Recovery step | Exact declaration | Declaring header |
|---|---|---|
| Restricted ownership | `cog_store_owner_acquire_recovery`; `cog_store_owner_guard_borrow`; `cog_store_save` | [session_store.h](../../libraries/cog-core/include/cog/session_store.h) |
| Atomic explicit result closure | `cog_session_reconcile_tool`; `COG_TOOL_EXECUTION_ACKNOWLEDGED` | [session.h](../../libraries/cog-core/include/cog/session.h) |

Recovery guard cannot admit model/tool/child work or ordinary append/checkpoint.
Only explicit monotonic ledger/result reconciliation is saveable; all original
messages, opaque bytes and audit evidence remain. ACKNOWLEDGED preserves unknown
effects in its result instead of claiming they did not happen. A failed save or
crash retains uncertainty; it never repeats execution. Releasing recovery guard
does not itself grant execution: a new durable epoch and normal guard are required.
Future G/L tests must cover rejected execution borrows, wrong call IDs, capacity
failure atomicity, failed final save and crash after every recovery boundary.

## Independent final-review revision: committed identity (E08)

Discard/reset cannot remove identified/admitted/effect-bearing/fork-shared state.
Safe disposal remains limited to uncommitted text drafts, without rewinding node
IDs. Save/append compare the locked committed generation even if the caller
constructs an empty replacement with the same session ID: committed call/assistant/
ancestor identity, arguments, opaque data, results and prior audit evidence cannot
be removed/rebound or rolled backward. Only documented monotonic ledger progress
is permitted; final results are immutable and INDETERMINATE closes only through
explicit recovery. Newly indeterminate work halts new admission under an already
held guard as well as during acquisition. Failed/uncertain save never makes prior
intent erasable. Test discard/reset/replacement-save against a saved STARTED leaf
with no result, and against a completed result/audit; expect refusal and zero reruns.

## Independent final-review revision: public exact restore (E10)

Custom save callbacks obtain complete records with `cog_session_snapshot_view`;
load callbacks return a session through `cog_session_restore`, without private
layout, ID setters or dummy-node burning. This includes sparse IDs, parent/sibling
order, selected active leaf, node/audit high-water, exact identified ledger and
audit/evidence bytes. STARTED conservatively normalizes to INDETERMINATE.

| Public persistence boundary | Exact declaration | Declaring header |
|---|---|---|
| Complete bounded records | `cog_session_snapshot_t`; `cog_tool_ledger_record_t`; `cog_tool_audit_record_t`; `cog_session_snapshot_view` | [session.h](../../libraries/cog-core/include/cog/session.h) |
| Explicit identity restore | `cog_session_restore`; `cog_session_snapshot_t.active_node_id`; `cog_session_snapshot_t.node_id_high_water`; `cog_session_snapshot_t.audit_high_water` | [session.h](../../libraries/cog-core/include/cog/session.h) |

Snapshot arrays are borrowed and must be encoded/copied before mutation; restore
transitively copies them into explicit constructor reservations. A larger restore
may retry recovery LIMIT without changing identity/history or growing in place;
keep the old object until construction succeeds. Test sparse IDs/active branch,
wrong high-water, duplicate IDs, malformed audit chain, custom-context round trip
and a last-node STARTED snapshot restored with enough room to append recovery.

### Named limits across a restart

1. The editor stages a provider limit, a model override and a profile override.
   Commit validates each scalar and its record. A rejected draft remains
   editable and another process continues to read the last committed revision.
2. Startup resolves the provider, selected alias and profile using
   `cog_settings_resolve_profile` or `cog_settings_resolve_agent` in
   `cog/settings.h`. CLI configuration overlays the legacy file, environment
   and explicit options. The provider request carries the effective output
   token count. Context and tool-result buffers use separate byte budgets.
3. A pinned turn records context bytes, output tokens and tool rounds in its
   instruction manifest. Resume checks the restored manifest against current
   admission ceilings before sending. A larger launch allowance preserves the
   snapshot's narrower limit. Instruction-free resume uses the newly selected
   configuration. Child admission intersects the effective parent limits with
   child caps and transfers those values to the worker.

The installed CLI fixtures `cli-config-commands` and
`cli-chat-completions-history` exercise the editor, wire requests, resume and
delegated turns. The installed runtime-only consumer inspects the resolved
fields, including explicit zero retries.
