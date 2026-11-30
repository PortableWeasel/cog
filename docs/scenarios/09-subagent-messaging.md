# Scenario 09: Subagent-to-subagent messaging across cores

```mermaid
sequenceDiagram
    participant AgentA
    participant Router
    participant AgentB
    AgentA->>Router: cog_agent_session_id(target)
    AgentA->>Router: cog_ipc_send_to_session(target,bounded message)
    Router->>AgentB: framed application message
    AgentB->>AgentB: validate session/type/length before private handler
    alt Lifecycle notification routed to its owning parent
      AgentB->>AgentB: cog_agent_update_decode(CGA1) into owned storage
      AgentB->>AgentB: validate transport peer/attempt before apply_update
      AgentB->>AgentB: copy_update then ack after owned event enqueue
    else Ordinary agent-to-agent request/reply
      AgentB->>AgentB: process bounded application data without lifecycle mutation
    end
    AgentB->>Router: cog_ipc_send_to_session(source,reply)
    Router-->>AgentA: validated reply envelope
    alt Peer disconnected or route stale
      Router-->>AgentA: NOT_FOUND/IO, no automatic task replay
    end
```

## Header coverage

| Trace step | Exact declaration / member | Declaring header |
|---|---|---|
| Session discovery | `cog_agent_session_id` | [libraries/cog-core/include/cog/agent.h](../../libraries/cog-core/include/cog/agent.h) |
| Route lifecycle | `cog_ipc_register_session`; `cog_ipc_unregister_session`; `cog_ipc_send_to_session` | [libraries/cog-ipc/include/cog/ipc.h](../../libraries/cog-ipc/include/cog/ipc.h) |
| Frame construction / receive | `cog_ipc_message_t`; `cog_ipc_message_new`; `cog_ipc_endpoint_send`; `cog_ipc_endpoint_recv` | [libraries/cog-ipc/include/cog/ipc.h](../../libraries/cog-ipc/include/cog/ipc.h) |
| Application payload event | `cog_event_ipc_t.msg_type`; `cog_event_ipc_t.msg_payload`; `cog_event_ipc_t.msg_payload_len`; `COG_EVENT_IPC_MESSAGE` | [libraries/cog-core/include/cog/event.h](../../libraries/cog-core/include/cog/event.h) |
| Portable lifecycle envelope | `cog_agent_update_encode`; `cog_agent_update_decode` | [libraries/cog-core/include/cog/agent.h](../../libraries/cog-core/include/cog/agent.h) |
| Atomic attempt ingestion | `cog_agent_apply_update`; `cog_agent_update_t.owner_peer`; `cog_agent_update_t.execution_epoch`; `cog_agent_update_t.sequence`; `cog_agent_update_t.status`; `cog_agent_update_t.outcome`; `cog_agent_update_t.data`; `cog_agent_update_t.data_len` | [libraries/cog-core/include/cog/agent.h](../../libraries/cog-core/include/cog/agent.h) |
| Stable notification delivery / release | `cog_agent_copy_update`; `cog_agent_ack_update`; `cog_agent_release` | [libraries/cog-core/include/cog/agent.h](../../libraries/cog-core/include/cog/agent.h) |
| Fair IPC progression | `cog_core_config_t.ipc_peer_capacity`; `cog_core_config_t.ipc_service_quantum`; `cog_core_config_t.service_interval`; `cog_core_run` | [libraries/cog-core/include/cog/core.h](../../libraries/cog-core/include/cog/core.h) |
| Bounded nonblocking frame service | `cog_ipc_endpoint_new_ex`; `cog_ipc_endpoint_config_t.max_frame_bytes`; `cog_ipc_endpoint_config_t.receive_frames`; `cog_ipc_endpoint_config_t.send_frames`; `cog_ipc_endpoint_config_t.service_quantum`; `cog_ipc_endpoint_service` | [libraries/cog-ipc/include/cog/ipc.h](../../libraries/cog-ipc/include/cog/ipc.h) |

## Failure boundaries

- Every endpoint has constructor-reserved frame queues and bounded nonblocking service. A peer that sends a partial length prefix or stalls halfway through payload retains its own cursor and cannot block unrelated peers. Send OK copies one frame exactly once; retry only AGAIN, which accepted nothing. Receive OVERFLOW reports required bytes and retains the same complete frame across service calls.
- Session routing is a bounded framing/routing primitive, not an authenticated application protocol or proof that a remote execution record was updated.
- Ordinary agent-to-agent message types/payloads are application-defined bounded data under the IPC framing contract; they cannot change lifecycle records or admit tools. A lifecycle subtype instead uses the CGA1 codec and is routed to the owning parent, carrying explicit agent/owner-peer/attempt/sequence/status/outcome and length. Decode is transactional and allocation-free, rejects invalid version/codes/UTF-8/bounds, and never transmits native padding or pointers. Session routing supplies the destination; ingress checks authenticated transport peer and spawned attempt before any record mutation.
- Event payloads are borrowed; copy anything retained past handler execution. Do not queue pointers into an IPC buffer that may be reused.
- Backpressure/disconnect preserves an explicit pending/failed state; it never authorizes duplicate remote effects. Service IPC even while local events remain queued.

## Gap assessment

Peer IDs are scoped to an endpoint. Routing a sibling message also requires its admitted group and current attempt.

CTest: `scenario-test_09_subagent_messaging`.
