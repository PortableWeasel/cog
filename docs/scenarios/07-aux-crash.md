# Scenario 07: Auxiliary core crash → detection → safe recovery

```mermaid
sequenceDiagram
    participant Parent
    participant Core
    participant Orchestrator
    participant IPC
    participant Store
    Orchestrator->>Orchestrator: heartbeat/health check
    IPC-->>Parent: COG_EVENT_IPC_DISCONNECTED
    Parent->>Orchestrator: service/reap and cog_orchestrator_sessions(dead_peer)
    Parent->>Parent: fence/reap failed attempt before synthesizing failure
    Parent->>Core: cog_agent_apply_update(FAILED with INDETERMINATE outcome)
    Parent->>Store: cog_store_load_ex(REPLAY,report)
    Store-->>Parent: STARTED becomes INDETERMINATE
    alt Existing attempt may have effects
      Parent->>Parent: report failure; no automatic child/tool replay
    else Safe new placement explicitly admitted
      Parent->>Orchestrator: cog_orchestrator_spawn(replacement core)
    end
    Note over Parent,Orchestrator: Core replacement is distinct from replaying a child task
```

## Header coverage

| Trace step | Exact declaration / member | Declaring header |
|---|---|---|
| Health / affected sessions | `cog_orchestrator_health`; `cog_orchestrator_heartbeat`; `cog_orchestrator_sessions`; `COG_HEALTH_DEAD` | [libraries/cog-orchestrator/include/cog/orchestrator.h](../../libraries/cog-orchestrator/include/cog/orchestrator.h) |
| Replacement process | `cog_orchestrator_config_t.auto_replace`; `cog_orchestrator_spawn` | [libraries/cog-orchestrator/include/cog/orchestrator.h](../../libraries/cog-orchestrator/include/cog/orchestrator.h) |
| Disconnect notification | `COG_EVENT_IPC_DISCONNECTED`; `cog_event_ipc_t` | [libraries/cog-core/include/cog/event.h](../../libraries/cog-core/include/cog/event.h) |
| Portable lifecycle envelope | `cog_agent_update_encode`; `cog_agent_update_decode` | [libraries/cog-core/include/cog/agent.h](../../libraries/cog-core/include/cog/agent.h) |
| Atomic attempt ingestion | `cog_agent_apply_update`; `cog_agent_update_t.owner_peer`; `cog_agent_update_t.execution_epoch`; `cog_agent_update_t.sequence`; `cog_agent_update_t.status`; `cog_agent_update_t.outcome`; `cog_agent_update_t.data`; `cog_agent_update_t.data_len` | [libraries/cog-core/include/cog/agent.h](../../libraries/cog-core/include/cog/agent.h) |
| Stable notification delivery / release | `cog_agent_copy_update`; `cog_agent_ack_update`; `cog_agent_release` | [libraries/cog-core/include/cog/agent.h](../../libraries/cog-core/include/cog/agent.h) |
| Read-only child state | `cog_agent_status`; `cog_agent_is_cancelled`; `cog_agent_status_t` | [libraries/cog-core/include/cog/agent.h](../../libraries/cog-core/include/cog/agent.h) |
| Durable crash report | `cog_store_load_ex`; `cog_store_load_report_t.indeterminate_tools`; `cog_store_load_report_t.replay_safe` | [libraries/cog-core/include/cog/session_store.h](../../libraries/cog-core/include/cog/session_store.h) |
| No effect replay | `COG_TOOL_EXECUTION_STARTED`; `COG_TOOL_EXECUTION_INDETERMINATE`; `cog_session_tool_state` | [libraries/cog-core/include/cog/session.h](../../libraries/cog-core/include/cog/session.h) |
| Nonblocking owned-process lifecycle | `cog_orchestrator_service`; `cog_orchestrator_request_shutdown`; `cog_orchestrator_config_t.service_quantum`; `cog_orchestrator_config_t.max_sessions` | [libraries/cog-orchestrator/include/cog/orchestrator.h](../../libraries/cog-orchestrator/include/cog/orchestrator.h) |

## Failure boundaries

- Orchestrator spawn/stop admit nonblocking intent; readiness, heartbeat, timeout and reap progress through `cog_orchestrator_service`. UNKNOWN peers receive no session work. The legacy blocking shutdown helper is excluded from responsive hooks; use request_shutdown/service and free only after all owned children are reaped. Auto-replacement creates idle capacity, never restarts an unresolved task.

- An owned auxiliary process may be replaced after crash; that is not authorization to replay its task or tool effects.
- STARTED means the side effect may or may not have occurred. Normal load converts it to INDETERMINATE and ordinary replay is refused.
- Losing a peer invalidates current routing; stale status/results from an earlier attempt cannot mutate a replacement attempt.
- `cog_agent_status` is a query, not a "mark failed" setter. Preserve the distinction between observed process health and durable child execution outcome.

## Gap assessment

Fencing and reaping establish which attempt stopped. Neither proves whether an already admitted external effect happened.

CTest: `scenario-test_07_aux_crash`.
