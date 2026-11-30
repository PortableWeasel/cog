# Scenario 02: Network stall → detection → recovery → resume

```mermaid
sequenceDiagram
    participant Core
    participant App
    participant Provider
    participant Net
    Core->>App: fair service(now)
    App->>Provider: cog_provider_poll(now,deadline)
    Provider->>Net: bounded transport service / retained delivery
    Net-->>Provider: timeout or HTTP/transport terminal outcome
    Provider-->>App: FINISH(error), sanitized error metadata
    alt No accepted output and replay_safe and finite budget remains
      App->>App: schedule retry deadline, no sleeping handler
      Core->>App: service due deadline despite queued events
      App->>Provider: cog_provider_send(new attempt)
    else Accepted partial output or exhausted budget
      App->>App: preserve incomplete turn, require explicit continuation
    end
```

## Header coverage

| Trace step | Exact declaration / member | Declaring header |
|---|---|---|
| Transport timer / failure | `cog_net_service`; `cog_net_response_t.outcome`; `cog_net_response_t.error_kind`; `cog_net_response_t.retry_after_known` | [libraries/cog-net/include/cog/net.h](../../libraries/cog-net/include/cog/net.h) |
| Provider progress / failure | `cog_provider_poll`; `cog_provider_next`; `cog_provider_get_error` | [libraries/cog-provider/include/cog/provider_vtable.h](../../libraries/cog-provider/include/cog/provider_vtable.h) |
| Retry admission | `cog_provider_error_t.retryable`; `cog_provider_error_t.output_accepted`; `cog_provider_error_t.replay_safe`; `cog_provider_error_t.retry_after_ms` | [libraries/cog-provider/include/cog/provider_request.h](../../libraries/cog-provider/include/cog/provider_request.h) |
| Fair timers | `cog_service_fn`; `cog_core_config_t.service_interval`; `cog_core_run` | [libraries/cog-core/include/cog/core.h](../../libraries/cog-core/include/cog/core.h) |
| UI diagnostics events | `COG_EVENT_NETWORK_STALL`; `COG_EVENT_NETWORK_RECOVERED`; `COG_EVENT_PROVIDER_ERROR` | [libraries/cog-core/include/cog/event.h](../../libraries/cog-core/include/cog/event.h) |
| Incomplete saved message | `COG_MESSAGE_INCOMPLETE`; `cog_message_t.status` | [libraries/cog-core/include/cog/message.h](../../libraries/cog-core/include/cog/message.h) |
| Only application retry budget | `cog_cli_options_t.max_retries`; `cog_cli_options_t.max_retry_elapsed_ms`; `cog_cli_options_t.max_turn_ms` | [applications/cog-cli/include/cog_cli/cli.h](../../applications/cog-cli/include/cog_cli/cli.h) |

## Failure boundaries

- Net `max_retries` and `retry_backoff_ms` must be zero. A transport restart is not a safe stream resume and cannot silently resend accepted output.
- The application owns one total attempt/elapsed budget. `retryable` is insufficient without `replay_safe`, no accepted output/effects, and time remaining.
- A retry is a new request with a deadline, not blocking sleep inside a handler. Timer, IPC and cancellation service continue even while events remain queued.
- After partial visible output, preserve the incomplete assistant and report failure. Recovery notifications do not imply an executed tool or streamed turn is replayed.

## Gap assessment

The transport reports stall and error facts. The application owns retry deadlines and decides whether replay is safe.

CTest: `scenario-test_02_network_recovery`.

## R07: Accepted partial output followed by network loss

- An accepted text delta is enough to disable transparent retry even if no durable complete assistant exists yet. Header output_accepted must not be interpreted as only already-rendered text.
- Keep exactly one incomplete assistant aggregate; unfinished tool fragments never become executable. Ordinary copy_history refuses unsafe incomplete paths.
- A new explicit continuation must acknowledge the incomplete turn; it cannot silently reconstruct an earlier request or rerun old tools.

- Network loss while next destination is too small must retain the earlier selected text sequence before the error FINISH. Retry copying the same delta, then observe terminal failure once.
- Cancel after a terminal completion is already queued does not create a second FINISH. Save failure reports incomplete state and blocks automatic next request.
