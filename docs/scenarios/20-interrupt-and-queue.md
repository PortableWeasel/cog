# Scenario 20: User interrupt and queued input

```mermaid
sequenceDiagram
    participant User
    participant App
    participant Core
    participant Provider
    participant Session
    User->>App: submit prompt
    App->>Provider: send then fair poll/next
    alt Immediate cancel
      User->>App: cog_cli_app_cancel()
      App->>Provider: cog_provider_cancel()
      Provider-->>App: accepted deltas then one CANCELLED terminal
      App->>Session: append explicit cancelled/incomplete assistant
      App-->>User: cancellation acknowledged after owned cleanup
    else Queue next prompt
      User->>App: cog_cli_app_queue(text,len)
      App->>Core: cog_core_queue_message(session_id,text,len)
      Provider-->>App: complete current turn
      App->>Core: cog_core_dequeue_message(buffer,capacity,length)
      App->>Provider: send next turn only after safe completion
    end
```

## Header coverage

| Trace step | Exact declaration / member | Declaring header |
|---|---|---|
| Application entry points | `cog_cli_app_submit`; `cog_cli_app_cancel`; `cog_cli_app_queue`; `cog_cli_app_stop` | [applications/cog-cli/include/cog_cli/cli.h](../../applications/cog-cli/include/cog_cli/cli.h) |
| Request cancel / retained terminal | `cog_provider_cancel`; `cog_provider_next`; `cog_provider_poll` | [libraries/cog-provider/include/cog/provider_vtable.h](../../libraries/cog-provider/include/cog/provider_vtable.h) |
| Interrupt and queue events | `COG_EVENT_USER_INPUT`; `COG_EVENT_CANCEL`; `COG_EVENT_CANCELLED`; `COG_EVENT_QUEUE_MSG`; `COG_EVENT_MSG_QUEUED`; `COG_EVENT_LLM_COMPLETE` | [libraries/cog-core/include/cog/event.h](../../libraries/cog-core/include/cog/event.h) |
| Per-session FIFO | `cog_core_queue_message`; `cog_core_dequeue_message`; `cog_core_pending_count` | [libraries/cog-core/include/cog/core.h](../../libraries/cog-core/include/cog/core.h) |
| Constructor-reserved input FIFO bounds | `cog_core_config_t.pending_session_capacity`; `cog_core_config_t.pending_messages_per_session`; `cog_core_config_t.pending_message_bytes` | [libraries/cog-core/include/cog/core.h](../../libraries/cog-core/include/cog/core.h) |
| Safe event-loop progress | `cog_core_config_t.service_interval`; `cog_core_config_t.idle_fn`; `cog_core_config_t.max_idle_wait_ms`; `cog_core_stop` | [libraries/cog-core/include/cog/core.h](../../libraries/cog-core/include/cog/core.h) |
| Preserved partial turn | `cog_message_t.status`; `COG_MESSAGE_CANCELLED`; `COG_MESSAGE_INCOMPLETE` | [libraries/cog-core/include/cog/message.h](../../libraries/cog-core/include/cog/message.h) |
| Append final status / narrow discard | `cog_session_append`; `cog_session_discard_node` | [libraries/cog-core/include/cog/session.h](../../libraries/cog-core/include/cog/session.h) |
| Durable cancellation state | `cog_store_save` | [libraries/cog-core/include/cog/session_store.h](../../libraries/cog-core/include/cog/session_store.h) |

## Failure boundaries

- Only app_stop/core_stop are signal/thread-safe; app_cancel and provider_cancel run on the owner thread. Interrupt progress remains bounded under a perpetually nonempty queue.
- Provider cancellation preserves accepted queued deltas and emits one terminal unless successful completion already won. Do not report success and cancellation for the same turn.
- Accepted visible output is recorded explicitly as cancelled/incomplete. The historical unconditional "discard partial assistant and keep no node" behavior is not the real-client durability policy; discard is limited to safe uncommitted leaves under its contract.
- Pending messages are copied, bounded, per-session FIFO. A short dequeue destination must not lose the next input or change order. Queue overflow is explicit, not silent eviction.
- A queued prompt starts after the current turn and required tool/result durability complete. Cancelled or unresolved tool intent cannot be silently bypassed by dequeuing the next message.

## Gap assessment

Cancellation retains the incomplete assistant and the pending input queue. Queued text requires an eligible continuation boundary.

CTest: `scenario-test_20_interrupt_and_queue`.

## R08: Cancellation during DNS, connect, stream and backoff

- Cancel detaches wire work without joining resolver threads or waiting for peer. Only the c-ares-only admitted profile is valid. Cancel is owner-thread; only app/core stop are signal-safe.
- Queued earlier deltas remain deliverable, followed by one FINISH/ABORTED; already queued completion wins. A full ordinary typed queue cannot suppress terminal cancellation.
- CLI CANCEL enqueue overflow is explicit; its caller can retry after dispatch. Signal-safe stop reaches the core at a fairness boundary and app_run performs owned cleanup before returning.

- DNS blackhole, TCP/TLS stall, full SSE ring and timer backoff all remain responsive to service. No retry is issued on cancel. IDs remain retained until release, so active_count=0 does not mean slot is free.
- Hook errors leave explicit owned handles; cleanup drains/cancels rather than assuming run freed them.
