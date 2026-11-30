# Scenario 11: UI disconnect → bounded buffer → reconnect → replay

```mermaid
sequenceDiagram
    participant UI
    participant App
    participant Provider
    UI-->>App: IPC disconnected
    loop Headless model processing continues
      Provider-->>App: typed stream delta
      App->>App: cog_ipc_replay_append(copied payload,sequence)
    end
    UI->>App: encoded CURSOR(session,generation,last_sequence)
    App->>App: cog_ipc_replay_decode(cursor)
    App->>App: cog_ipc_replay_copy_after(generation,last_sequence)
    alt Requested sequence retained
      App->>App: cog_ipc_replay_encode(DATA)
      App-->>UI: endpoint_send encoded DATA; deduplicate lifetime/sequence
    else Window overflow / gap
      App->>App: cog_ipc_replay_encode(GAP with window bounds)
      App-->>UI: explicit GAP
      App->>App: cog_cli_app_display_snapshot atomically anchors through_sequence
      App->>App: cog_cli_display_snapshot_encode(CGD1) before service mutation
      App-->>UI: full CGD1 display snapshot including active/incomplete text
      UI->>UI: decode CGD1 and replace display; cursor = generation/through_sequence
    end
    Note over UI,App: Replay never executes tools or retries model turns
```

## Header coverage

| Trace step | Exact declaration / member | Declaring header |
|---|---|---|
| Connection transitions | `COG_EVENT_IPC_DISCONNECTED`; `COG_EVENT_IPC_CONNECTED` | [libraries/cog-core/include/cog/event.h](../../libraries/cog-core/include/cog/event.h) |
| Connect / accept / identify | `cog_ipc_endpoint_connect`; `cog_ipc_endpoint_accept`; `cog_ipc_endpoint_get_peer_id` | [libraries/cog-ipc/include/cog/ipc.h](../../libraries/cog-ipc/include/cog/ipc.h) |
| Send replay frame | `cog_ipc_message_t`; `cog_ipc_endpoint_send`; `cog_ipc_send_to_session` | [libraries/cog-ipc/include/cog/ipc.h](../../libraries/cog-ipc/include/cog/ipc.h) |
| Bounded replay owner | `cog_ipc_replay_t`; `cog_ipc_replay_new`; `cog_ipc_replay_append`; `cog_ipc_replay_free` | [libraries/cog-ipc/include/cog/ipc.h](../../libraries/cog-ipc/include/cog/ipc.h) |
| Transactional cursor read | `cog_ipc_replay_copy_after`; `cog_ipc_replay_record_t.generation`; `cog_ipc_replay_record_t.sequence`; `cog_ipc_replay_record_t.first_sequence`; `cog_ipc_replay_record_t.last_sequence` | [libraries/cog-ipc/include/cog/ipc.h](../../libraries/cog-ipc/include/cog/ipc.h) |
| Defined portable envelope | `cog_ipc_replay_encode`; `cog_ipc_replay_decode`; `COG_IPC_REPLAY_DATA`; `COG_IPC_REPLAY_GAP`; `COG_IPC_REPLAY_CURSOR` | [libraries/cog-ipc/include/cog/ipc.h](../../libraries/cog-ipc/include/cog/ipc.h) |
| Headless service | `cog_core_run`; `cog_core_config_t.service_fn`; `cog_core_config_t.service_interval` | [libraries/cog-core/include/cog/core.h](../../libraries/cog-core/include/cog/core.h) |
| Provider progress remains independent | `cog_provider_poll`; `cog_provider_next` | [libraries/cog-provider/include/cog/provider_vtable.h](../../libraries/cog-provider/include/cog/provider_vtable.h) |
| Atomic visible resynchronization source | `cog_cli_app_display_snapshot`; `cog_cli_display_snapshot_t.session_id`; `cog_cli_display_snapshot_t.generation`; `cog_cli_display_snapshot_t.through_sequence`; `cog_cli_display_snapshot_t.items`; `cog_cli_display_item_t.status`; `cog_cli_display_item_t.text` | [applications/cog-cli/include/cog_cli/cli.h](../../applications/cog-cli/include/cog_cli/cli.h) |
| Portable full-display codec | `cog_cli_display_snapshot_encode`; `cog_cli_display_snapshot_decode` | [applications/cog-cli/include/cog_cli/cli.h](../../applications/cog-cli/include/cog_cli/cli.h) |
| Bounded nonblocking frame service | `cog_ipc_endpoint_new_ex`; `cog_ipc_endpoint_config_t.max_frame_bytes`; `cog_ipc_endpoint_config_t.receive_frames`; `cog_ipc_endpoint_config_t.send_frames`; `cog_ipc_endpoint_config_t.service_quantum`; `cog_ipc_endpoint_service` | [libraries/cog-ipc/include/cog/ipc.h](../../libraries/cog-ipc/include/cog/ipc.h) |

## Failure boundaries

- Every endpoint has constructor-reserved frame queues and bounded nonblocking service. A peer that sends a partial length prefix or stalls halfway through payload retains its own cursor and cannot block unrelated peers. Send OK copies one frame exactly once; retry only AGAIN, which accepted nothing. Receive OVERFLOW reports required bytes and retains the same complete frame across service calls.
- Provider progress and durable history cannot depend on the UI staying connected. Application buffers are bounded and have stable session/sequence identity.
- Dropping an old display frame must produce an explicit replay gap; it cannot silently claim the UI received a complete stream or replay an external effect.
- Reconnect validates session, nonreused stream generation and last accepted sequence before replay. Duplicate replay is deduplicated by `(session,generation,sequence)`, not text equality or a sequence reused after restart. Matching-generation cursor beyond tail is INVALID_ARG; mismatched generation or evicted prefix yields explicit GAP.
- Constructor limits both entries and payload bytes. One oversized record/sequence wrap returns LIMIT atomically; ordinary append evicts only enough oldest records. `copy_after` does not consume or mutate a shared cursor, and destination OVERFLOW writes only required capacity.
- CGR1 encodes fixed-width big-endian scalar fields and exact session/payload bytes; never send native C struct/pointers. Decode rejects bad version/kind, UTF-8, bounds or trailing bytes without publishing partial output.
- On GAP, obtain the atomic display snapshot anchored at `(generation,through_sequence)`, including active/incomplete visible text even where provider copy_history refuses replay. Encode CGD1 before app mutation/service invalidates its scratch view. UI verifies the snapshot session ID matches its requested session, decodes into owned item/text arrays, atomically replaces its display and resumes DATA after that exact anchor; if another gap occurs, snapshot again. It never renders opaque continuation or uses this display state to authorize execution.
- Snapshot/codec capacity failure is explicit and publishes no partial display. Provider history is not a display snapshot and cannot substitute for unresolved/active aggregates.
- Borrowed provider/IPC storage is copied before buffering. A slow UI cannot hold transport views forever and starve unrelated work.

## Gap assessment

A bounded replay cursor covers a temporary disconnect. An expired cursor requires a complete replacement view.

CTest: `scenario-test_11_ui_reconnect`.

## R13: UI detach, bounded replay gap and active-display resynchronization

- Replay ring copies bounded display records; eviction reports GAP, never silently presents a contiguous stream. Identity is (session_id,generation,sequence). Empty ring mismatch returns GAP with first=last=sequence=0.
- GAP cannot be repaired by provider copy_history: it may reject incomplete/unresolved turns and has no active text. Instead app owns complete visible display plus active aggregate and returns an atomic replay anchor with a bounded scratch snapshot, excluding opaque/credential data.
- Client validates session identity, decodes full snapshot transactionally, replaces display and then requests data after through_sequence. New gap during snapshot transfer triggers another snapshot; never re-execute model/tools to reconstruct output.
- App snapshot views are encoded/copied before any later app mutation/service. UI cursor advances only after successful render; reconnect duplicates at/below cursor are ignored.

- Replay copy/codec/recv destination OVERFLOW changes required size only and preserves source. Output send AGAIN accepts no frame, so caller retains exact encoded bytes for retry; send OK accepts once despite future partial writes.
- Slow peer sends only prefix or never reads: bounded nonblocking endpoint_service must still permit unrelated net, timer, tool and cancellation progress. Snapshot LIMIT is an explicit failed resync, never partial state publication.
