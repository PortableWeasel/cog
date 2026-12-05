# Scenario 16: Provider error propagation to user and durable state

```mermaid
sequenceDiagram
    participant Provider
    participant App
    participant Obs
    participant UI
    participant Store
    Provider-->>App: retained FINISH(outcome)
    App->>Provider: cog_provider_get_error(snapshot)
    App->>Obs: cog_obs_log(sanitized classification fields)
    App->>UI: bounded sanitized error envelope
    App->>Store: save explicit failed/incomplete turn
    alt User requests retry and replay is safe
      App->>App: apply remaining application retry budget
    else Unsafe partial output / effects / abort
      App->>App: preserve failure; no transparent replay
    end
```

## Header coverage

| Trace step | Exact declaration / member | Declaring header |
|---|---|---|
| Terminal/error snapshot | `cog_provider_next`; `cog_provider_get_error` | [libraries/cog-provider/include/cog/provider_vtable.h](../../libraries/cog-provider/include/cog/provider_vtable.h) |
| Error safety fields | `cog_provider_error_t.code`; `cog_provider_error_t.http_status`; `cog_provider_error_t.kind`; `cog_provider_error_t.message`; `cog_provider_error_t.output_accepted`; `cog_provider_error_t.replay_safe` | [libraries/cog-provider/include/cog/provider_request.h](../../libraries/cog-provider/include/cog/provider_request.h) |
| Application events | `COG_EVENT_PROVIDER_ERROR`; `COG_EVENT_ERROR`; `COG_EVENT_RETRY`; `COG_EVENT_ABORT` | [libraries/cog-core/include/cog/event.h](../../libraries/cog-core/include/cog/event.h) |
| Structured log | `cog_obs_log` | [libraries/cog-obs/include/cog/obs.h](../../libraries/cog-obs/include/cog/obs.h) |
| Severity/field types | `cog_obs_severity_t`; `cog_obs_field_kind_t`; `cog_obs_field_t`; `cog_obs_field_table_t` | [libraries/cog-obs/include/cog/obs_types.h](../../libraries/cog-obs/include/cog/obs_types.h) |
| UI transport | `cog_ipc_endpoint_send`; `cog_ipc_message_t` | [libraries/cog-ipc/include/cog/ipc.h](../../libraries/cog-ipc/include/cog/ipc.h) |
| Explicit message status | `COG_MESSAGE_FAILED`; `COG_MESSAGE_INCOMPLETE`; `cog_message_t.status` | [libraries/cog-core/include/cog/message.h](../../libraries/cog-core/include/cog/message.h) |
| Durable error state | `cog_store_save` | [libraries/cog-core/include/cog/session_store.h](../../libraries/cog-core/include/cog/session_store.h) |

## Failure boundaries

- Provider error strings are sanitized stable metadata, not raw HTTP bodies/headers, credential-bearing URLs or private source text.
- One terminal item ends a request. A fatal core service-hook error propagates separately; normal request failures arrive as terminal outcomes rather than being silently swallowed.
- UI/log/store encoding must preserve classification and explicit incomplete status without secrets. Unknown usage must not be guessed.
- User retry/abort events do not bypass replay safety, unresolved tool intent or elapsed/attempt limits. A retry after partial output is an explicit continuation decision, not hidden resend.

## Gap assessment

Structured provider diagnostics cover failure propagation. Persist accepted partial output before choosing a continuation.

CTest: `scenario-test_16_error_propagation`.

## R15: Malformed, oversized or ambiguous provider data

- Invalid UTF-8/Unicode, duplicate nested keys, JSON depth, malformed SSE data and conflicting post-finish content fail before committing the frame. Unknown required continuation fails UNSUPPORTED, not silent drop.
- Text/arguments/opaque/event retention limits are separate; a single unrepresentable item fails LIMIT. A temporarily full ring/queue pauses with retained cursors. A callback larger than TOTAL ring capacity terminates instead of pausing forever.
- No raw peer error/body or secret-bearing URL becomes persisted error metadata. Accepted earlier text remains explicitly incomplete; successful earlier effects remain in their ledger and cannot retry.

- Fuzz split boundaries and all zero/size_t-overflow constructor capacities. Constructor OOM returns NULL/no wire effects; dependency runtime OOM becomes terminal error unless the whole driver fails.
- next caller OVERFLOW is recoverable and changes only required capacity; cannot be confused with internal LIMIT or protocol error.

The installed-command fixture `cli-turn-diagnostics` checks an empty partial
assistant after an HTTP rejection, graceful shutdown/restart, and an explicitly
continued request with one rate-limit backoff. The restored view has the same
typed failure and node identity. The next completed node has the separate
estimate and actual usage. The fixture checks the number of provider calls.
