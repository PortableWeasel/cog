# Scenario 12: Provider rate limit → bounded backoff → queue

```mermaid
sequenceDiagram
    participant App
    participant Core
    participant Provider
    App->>Provider: cog_provider_send(request)
    Provider-->>App: HTTP 429 error metadata and one terminal delta
    App->>App: inspect replay_safe + attempt/elapsed budgets
    alt Safe and budget available
      App->>App: schedule retry_after deadline
      Core->>App: service timers and cancellation despite queued work
      App->>Provider: send new attempt after terminal consumed
    else Unsafe/exhausted/cancelled
      App->>App: end explicitly, no resend
    end
```

## Header coverage

| Trace step | Exact declaration / member | Declaring header |
|---|---|---|
| Provider error snapshot | `cog_provider_get_error`; `cog_provider_next` | [libraries/cog-provider/include/cog/provider_vtable.h](../../libraries/cog-provider/include/cog/provider_vtable.h) |
| Retry safety / status | `cog_provider_error_t.http_status`; `cog_provider_error_t.retryable`; `cog_provider_error_t.retry_after_ms`; `cog_provider_error_t.replay_safe`; `cog_provider_error_t.output_accepted` | [libraries/cog-provider/include/cog/provider_request.h](../../libraries/cog-provider/include/cog/provider_request.h) |
| HTTP separate from transport failure | `cog_net_response_t.http_status`; `cog_net_response_t.outcome`; `cog_net_response_t.retry_after_known`; `cog_net_response_t.retry_after_ms` | [libraries/cog-net/include/cog/net.h](../../libraries/cog-net/include/cog/net.h) |
| No net retry layer | `cog_net_config_t.max_retries`; `cog_net_config_t.retry_backoff_ms` | [libraries/cog-net/include/cog/net.h](../../libraries/cog-net/include/cog/net.h) |
| Finite application budget | `cog_cli_options_t.max_retries`; `cog_cli_options_t.max_retry_elapsed_ms`; `cog_cli_options_t.max_turn_ms` | [applications/cog-cli/include/cog_cli/cli.h](../../applications/cog-cli/include/cog_cli/cli.h) |
| Due-deadline service | `cog_service_fn`; `cog_idle_fn`; `cog_core_config_t.service_interval` | [libraries/cog-core/include/cog/core.h](../../libraries/cog-core/include/cog/core.h) |
| Queue notifications | `COG_EVENT_PROVIDER_ERROR`; `COG_EVENT_QUEUE_MSG`; `COG_EVENT_MSG_QUEUED` | [libraries/cog-core/include/cog/event.h](../../libraries/cog-core/include/cog/event.h) |

## Failure boundaries

- HTTP 429 is a valid HTTP response, not automatically a DNS/TLS failure. Only sanitized classification/header-derived retry metadata crosses the provider error boundary.
- Net retries are disabled. The application permits at most its one configured additional attempt by default, within both elapsed retry and total-turn deadlines.
- Parse/validate Retry-After and cap waits by remaining budget; never sleep inside a handler or let a backoff timer starve behind queued events.
- Cancel during backoff removes retry admission. Accepted output or any executed tool blocks automatic request replay even if the error is marked retryable.

## Gap assessment

Provider retry metadata and the application deadline cover rate limiting. Retry requires both remaining time and replay-safe history.

CTest: `scenario-test_12_rate_limit`.

## R06: 429, finite application backoff and exhaustion

- HTTP 429 is not a transport failure; provider classifies sanitized error and parsed retry delay. retryable by itself is insufficient: app independently rejects replay after accepted output or any tool effects.
- Net max_retries and retry_backoff_ms are zero. Default max_retries=1 means two total attempts, not one at every layer. Explicit zero is representable and stops after first failure.
- Deadline=min(backoff,remaining retry elapsed,remaining turn). Service continues cancel/timer/IPC work under an always-nonempty event queue; no blocking sleep.

- Repeated 429 reaches a final error within both attempt and elapsed bounds. Invalid Retry-After uses bounded app policy, never an unbounded delay.
- Cancellation during backoff prevents another send. Fatal hook error propagates; AGAIN is normal no progress.
