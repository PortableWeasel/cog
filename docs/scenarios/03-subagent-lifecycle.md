# Scenario 03: Subagent spawn → execute → status → result → parent

The standalone terminal variant starts a durable session with a committed
profile and workspace. The parent proposes `delegate` and the terminal applies
the normal tool policy before admission. The local coordinator starts a child
with the selected model and reduced instructions, then returns its result to the
parent under the original call ID. The child does not advertise `delegate`.
After the parent replies, a one-shot terminal drains the coordinator and exits.
If a child searches with a file path where a directory is required, instruction
scope discovery returns a tool refusal before execution. The child can continue
its turn and its siblings can still complete.
For an oversized standalone child reply, the coordinator preserves its terminal
outcome and returns a durable session reference. Resuming the parent exposes
`read_child_result` under the existing delegation grant. The parent follows
bounded page offsets and cannot read children named only by another session.
The provider sees a task `profile` field on a headless parent with a resolver.
A standalone parent omits that field and refuses an unsolicited named profile
before any child request. Both accept an omitted profile and inherit the parent
connection. For the same oversized local child reply, the headless parent
reports a capture-limit failure and the standalone parent returns its durable
reference. See the `cli-chat-completions-history` acceptance fixture.

The installed socket coordinator samples bounded UTF-8 previews from the local
child executor. A native child publishes the same preview through its existing
sequenced agent update and receipt lane. `cli-retained-tool-output` holds two
commands open until both running child rows contain a marker past their
output capture limit, then holds their
provider streams open until the parent attachment observes both partial replies.
It also observes a root tool before completion and reads the children's
original retained bytes after completion.

```mermaid
sequenceDiagram
    participant Parent
    participant Core
    participant Orchestrator
    participant Child
    Parent->>Orchestrator: cog_orchestrator_place(load)
    Parent->>Core: cog_agent_spawn(config with owner_peer and execution_epoch,id)
    Core-->>Parent: queued SUBAGENT_SPAWN leased intent
    Parent->>Core: cog_agent_copy_config into owned task/parent/epoch storage
    Parent->>Child: application dispatch or framed remote task envelope
    Child->>Child: cog_agent_update_encode(CGA1)
    Child->>Core: routed CGA1 status/result envelope
    Parent->>Parent: cog_agent_update_decode into owned storage; validate peer
    Parent->>Core: cog_agent_apply_update(id,update)
    Parent->>Core: cog_agent_copy_update(id,owned event storage)
    Parent->>Core: enqueue copied notification; ack_update only after success
    Parent->>Core: cog_agent_status(id,status)
    Parent->>Core: cog_agent_result(id,buffer,capacity,length)
    alt Parent cancels or child times out
      Parent->>Core: cog_agent_cancel(id)
      Core->>Child: cancellation request; continue fair servicing
    end
```

## Header coverage

| Trace step | Exact declaration / member | Declaring header |
|---|---|---|
| Spawn identity / bounds | `cog_agent_spawn`; `cog_agent_config_t.timeout_ms`; `cog_agent_config_t.force_local`; `cog_agent_config_t.group_id`; `cog_agent_id_t` | [libraries/cog-core/include/cog/agent.h](../../libraries/cog-core/include/cog/agent.h) |
| Placement / process ownership | `cog_orchestrator_place`; `cog_orchestrator_spawn`; `cog_orchestrator_sessions` | [libraries/cog-orchestrator/include/cog/orchestrator.h](../../libraries/cog-orchestrator/include/cog/orchestrator.h) |
| Session hierarchy | `cog_session_set_parent`; `cog_session_parent_id` | [libraries/cog-core/include/cog/session.h](../../libraries/cog-core/include/cog/session.h) |
| Routed envelope | `cog_ipc_message_t`; `cog_ipc_register_session`; `cog_ipc_send_to_session` | [libraries/cog-ipc/include/cog/ipc.h](../../libraries/cog-ipc/include/cog/ipc.h) |
| Status/result notifications | `COG_EVENT_SUBAGENT_STATUS`; `COG_EVENT_SUBAGENT_RESULT`; `COG_EVENT_SUBAGENT_TIMEOUT`; `cog_event_ipc_t` | [libraries/cog-core/include/cog/event.h](../../libraries/cog-core/include/cog/event.h) |
| Constructor-bounded child registry | `cog_core_config_t.max_agents`; `cog_core_config_t.max_agent_message_bytes` | [libraries/cog-core/include/cog/core.h](../../libraries/cog-core/include/cog/core.h) |
| Spawn-bound owner and buffers | `cog_agent_config_t.owner_peer`; `cog_agent_config_t.execution_epoch`; `cog_agent_config_t.max_status_bytes`; `cog_agent_config_t.max_result_bytes` | [libraries/cog-core/include/cog/agent.h](../../libraries/cog-core/include/cog/agent.h) |
| Portable lifecycle envelope | `cog_agent_update_encode`; `cog_agent_update_decode` | [libraries/cog-core/include/cog/agent.h](../../libraries/cog-core/include/cog/agent.h) |
| Atomic attempt ingestion | `cog_agent_apply_update`; `cog_agent_update_t.owner_peer`; `cog_agent_update_t.execution_epoch`; `cog_agent_update_t.sequence`; `cog_agent_update_t.status`; `cog_agent_update_t.outcome`; `cog_agent_update_t.data`; `cog_agent_update_t.data_len` | [libraries/cog-core/include/cog/agent.h](../../libraries/cog-core/include/cog/agent.h) |
| Stable notification delivery / release | `cog_agent_copy_update`; `cog_agent_ack_update`; `cog_agent_release` | [libraries/cog-core/include/cog/agent.h](../../libraries/cog-core/include/cog/agent.h) |
| Public read/cancel surface | `cog_agent_notify_parent`; `cog_agent_status`; `cog_agent_result`; `cog_agent_cancel` | [libraries/cog-core/include/cog/agent.h](../../libraries/cog-core/include/cog/agent.h) |
| Bounded nonblocking frame service | `cog_ipc_endpoint_new_ex`; `cog_ipc_endpoint_config_t.max_frame_bytes`; `cog_ipc_endpoint_config_t.receive_frames`; `cog_ipc_endpoint_config_t.send_frames`; `cog_ipc_endpoint_config_t.service_quantum`; `cog_ipc_endpoint_service` | [libraries/cog-ipc/include/cog/ipc.h](../../libraries/cog-ipc/include/cog/ipc.h) |
| Nonblocking owned-process lifecycle | `cog_orchestrator_service`; `cog_orchestrator_request_shutdown`; `cog_orchestrator_config_t.service_quantum`; `cog_orchestrator_config_t.max_sessions` | [libraries/cog-orchestrator/include/cog/orchestrator.h](../../libraries/cog-orchestrator/include/cog/orchestrator.h) |

## Failure boundaries

- Orchestrator spawn/stop admit nonblocking intent; readiness, heartbeat, timeout and reap progress through `cog_orchestrator_service`. UNKNOWN peers receive no session work. The legacy blocking shutdown helper is excluded from responsive hooks; use request_shutdown/service and free only after all owned children are reaped. Auto-replacement creates idle capacity, never restarts an unresolved task.

- Every endpoint has constructor-reserved frame queues and bounded nonblocking service. A peer that sends a partial length prefix or stalls halfway through payload retains its own cursor and cannot block unrelated peers. Send OK copies one frame exactly once; retry only AGAIN, which accepted nothing. Receive OVERFLOW reports required bytes and retains the same complete frame across service calls.
- Placement failure returns UNAVAILABLE before a child is admitted; spawn/OOM must leave no orphan child session or process.
- Spawn reserves task/status/result storage, selected owner peer and nonreused attempt epoch. Ingress checks matching peer/epoch and contiguous sequence; identical last update is idempotent, conflicting duplicates or stale/late terminal data fail without changing the record.
- CGA1 uses fixed-width big-endian IDs/peer/epoch/sequence/status/outcome/length plus exact UTF-8 bytes. Native structs/pointers are never transmitted; version/status/outcome/UTF-8/length/trailing-byte failures publish nothing.
- Only one unacknowledged notification is retained. A distinct update gets AGAIN until the prior snapshot is copied into independently owned event storage, successfully enqueued and acknowledged. Queue/copy overflow consumes neither upstream update nor notification; later ingestion cannot invalidate queued event bytes.
- `cog_agent_status` only queries. A result envelope is not permission for an application to mutate a private record.
- Cancellation is cooperative and late results must be correlated to the still-current child attempt. A child with unresolved tool intent is not restarted automatically.

## High-round parent delegation

The installed chat fixture launches a coordinator with 294 tool rounds and
zero retries. It dispatches two short children and then a third in the same
parent turn. The fixture counts each child's provider request and checks its
reply. With an explicit 64-request aggregate ceiling, the same two-child call
gets one matched refusal before effects. The parent can still dispatch a child
with a smaller preset that fits the remaining credit. The execution parser
keeps the original call and its ID when a group supplies a default profile,
a task supplies an unambiguous background mode, or an empty agent is omitted
during role selection. See `cli-chat-completions-history`.

## Gap assessment

Owner peer, attempt epoch and sequence distinguish a child update from a stale or duplicate delivery.

CTest: `scenario-test_03_subagent_lifecycle`.

## R14: Bounded remote child attempt, cancellation, crash and result ingress

- Application validates source connection against immutable owner_peer and nonreused execution_epoch before ingress. Update sequence is contiguous; identical latest retry is idempotent, conflicting/stale update fails. No pointer-containing native update crosses IPC.
- Apply copies bounded payload atomically. A prior pending notification backpressures new updates; copied event storage is independent, and ack occurs only after enqueue succeeds. Event queue OVERFLOW cannot release upstream data or repeat a mutation.
- Cancel rejects later RUNNING/COMPLETED but permits one correlated drained CANCELLED/TIMEOUT/fenced FAILED terminal. Terminal accepted before cancel wins; no second completion. Release requires terminal state and notification ack.
- Crash recovery fences/reaps owned local processes, records failed/indeterminate work and never automatically replays tool effects. Quiescent same-host migration is original17 with durable epoch ownership, not a restart shortcut.

- Spawn capacity/NOMEM sends no task. Oversized status/result returns LIMIT unchanged; caller must report bounded terminal failure rather than silently truncate task identity.
- Late result for an older owner/epoch after a new attempt is rejected. Result/notification destination OVERFLOW retries only copying. Continuous queues still service heartbeat/cancel/reap.
