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

## Header coverage

| Trace step | Exact declaration / member | Declaring header |
|---|---|---|
| Store construction / format | `cog_store_new`; `cog_store_config_t`; `COG_STORE_FORMAT_V2` | [libraries/cog-core/include/cog/session_store.h](../../libraries/cog-core/include/cog/session_store.h) |
| Atomic generation write | `cog_store_save`; `cog_store_append`; `cog_store_vtable_t.save`; `cog_store_vtable_t.append` | [libraries/cog-core/include/cog/session_store.h](../../libraries/cog-core/include/cog/session_store.h) |
| Explicit load policy / report | `cog_store_load_ex`; `COG_STORE_LOAD_REPLAY`; `COG_STORE_LOAD_INSPECT`; `cog_store_load_report_t` | [libraries/cog-core/include/cog/session_store.h](../../libraries/cog-core/include/cog/session_store.h) |
| Structured copied node | `cog_session_append`; `cog_session_add_message`; `cog_node_data_t.message` | [libraries/cog-core/include/cog/session.h](../../libraries/cog-core/include/cog/session.h) |
| Persisted text/tool/opaque/usage | `cog_message_t`; `cog_message_tool_call_t`; `cog_message_opaque_t`; `cog_usage_t` | [libraries/cog-core/include/cog/message.h](../../libraries/cog-core/include/cog/message.h) |
| Uncertain effect state | `COG_TOOL_EXECUTION_STARTED`; `COG_TOOL_EXECUTION_INDETERMINATE` | [libraries/cog-core/include/cog/session.h](../../libraries/cog-core/include/cog/session.h) |

## Failure boundaries

- Existing storage is v1, not unversioned. Text-only v1 can migrate in memory; explicit save writes v2. Unidentified v1 tools cannot receive invented IDs or silently become replay-safe.
- v2 retains complete assistant/tool associations, exact opaque byte lengths/namespace/format, usage-known bits and branch-local execution ledger.
- Only opt-in recovery of one unterminated final record after a validated committed prefix is permitted. Middle corruption, bad complete records, unsupported versions/metadata and invalid associations fail.
- Save publishes one durable generation manifest after fsync; independently replacing node/index files is not atomic. IO around publication is uncertain and cannot admit effects.
- STARTED loading becomes INDETERMINATE, even if a crash may have occurred before the actual effect. Missing derived index may rebuild only from validated authoritative log.

## Named limits across a restart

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

## Gap assessment

The store owns publication and restore. A custom backend must provide the capabilities required by the session, including fencing where applicable.

CTest: `scenario-test_13_session_persistence`.

## R10: Save, restart, version migration and safe recovery

- v1 already exists; this is v1->v2 migration, not initial versioning. Text-only migration is lossless in memory; explicit save publishes v2. Never invent call IDs/effects for v1 tool records.
- v2 atomically commits tree identity, associated results and ledger, usage availability and exact opaque bytes. No independent node/index publication. Unknown versions/unsupported custom backend fail UNSUPPORTED.
- Tail recovery may discard only an unterminated record AFTER the manifest-validated committed prefix. Missing committed bytes/results/STARTED, middle corruption or malformed complete records fail. It must not erase an effect by calling it a tail.
- Failed directory durability sync means IO/uncertain, never permission to execute after STARTED. Crash after a real effect but before final result publication loads INDETERMINATE without rerun.

- Owned-session or ownership-anchor deletion returns UNSUPPORTED through both public and backend paths; require_owner=false is not a bypass. Race deletion against bootstrap/adoption and verify the stable anchor is never unlinked/recreated. Free the store only after all guards/borrowers are released.

- Fixtures must include v1 text, v1 tools inspect/refusal, v2 complete, unknown version, STARTED, unknown opaque namespace, missing derived index and each atomic-publish crash point.
- INSPECT is not a bypass for provider_send or tools. It allows observation only; replay_safe=false is propagated.
