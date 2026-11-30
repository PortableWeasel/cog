# Scenario 19: Connection diagnostics and event stream

```mermaid
sequenceDiagram
    participant App
    participant Net
    participant Bridge
    participant Obs
    App->>Net: request -> successful ID publication
    Net->>Bridge: observer(ctx,OPEN numeric value)
    Note over Bridge: reserve numeric entry + callback timestamp + pinned scope
    App->>Bridge: owner drain after operation returns
    Bridge->>Obs: conn_event_emit + diag_publish (copied sanitized row)
    App->>Net: service
    Net->>Bridge: actual CONNECTED, coalesced PROGRESS
    Note over Net,Bridge: no payload/URL/header/opaque pointers
    alt response inactivity timeout
      Net->>Bridge: STALLED then FAILED/TIMEOUT
    else fixed wire terminal
      Net->>Bridge: final PROGRESS then CLOSED/FAILED once
    end
    App->>Bridge: owner drain queued values after service returns
    App->>Net: observer_status after provider/net operations
    App->>Bridge: check separate drain/app error before admission
    alt application actually admits another attempt
      App->>Net: new request -> fresh OPEN identity
      App->>Bridge: owner drain OPEN then RETRY (same captured timestamp)
    end
    App->>Net: cancel/release owned requests before free
    Bridge->>Obs: clear/reuse bounded terminal rows
```

## Header coverage

| Trace step | Exact declaration / member | Declaring header |
|---|---|---|
| Numeric source and callback | `cog_net_config_t.observer`; `observer_user`; `cog_net_observer_fn`; `cog_net_observation_t` | [net.h](../../libraries/cog-net/include/cog/net.h) |
| Actual lifecycle / failure status | `cog_net_request`; `cog_net_service`; `cog_net_cancel`; `cog_net_request_release`; `cog_net_observer_status` | [net.h](../../libraries/cog-net/include/cog/net.h) |
| Configured event callback | `cog_obs_config_t.conn_event_sink`; `cog_obs_config_t.conn_event_user`; `cog_obs_conn_event_sink_fn` | [libraries/cog-obs/include/cog/obs.h](../../libraries/cog-obs/include/cog/obs.h) |
| Emit immutable event | `cog_obs_conn_event_emit`; `cog_obs_conn_event_t` | [libraries/cog-obs/include/cog/obs.h](../../libraries/cog-obs/include/cog/obs.h) |
| Lifecycle kinds | `COG_OBS_CONN_EVENT_OPEN`; `COG_OBS_CONN_EVENT_CONNECTED`; `COG_OBS_CONN_EVENT_PROGRESS`; `COG_OBS_CONN_EVENT_STALLED`; `COG_OBS_CONN_EVENT_RETRY`; `COG_OBS_CONN_EVENT_CLOSED`; `COG_OBS_CONN_EVENT_FAILED` | [libraries/cog-obs/include/cog/obs.h](../../libraries/cog-obs/include/cog/obs.h) |
| Identity and counters | `cog_obs_conn_event_t.conn_id`; `cog_obs_conn_event_t.session_id`; `cog_obs_conn_event_t.endpoint`; `cog_obs_conn_event_t.provider`; `cog_obs_conn_event_t.model`; `cog_obs_conn_event_t.bytes_in_delta`; `cog_obs_conn_event_t.bytes_out_delta`; `cog_obs_conn_event_t.bytes_in_total`; `cog_obs_conn_event_t.bytes_out_total`; `cog_obs_conn_event_t.retry_attempt`; `cog_obs_conn_event_t.http_status` | [libraries/cog-obs/include/cog/obs.h](../../libraries/cog-obs/include/cog/obs.h) |
| Query snapshots | `cog_obs_diag_publish`; `cog_obs_diag_clear`; `cog_obs_diag_count_state` | [libraries/cog-obs/include/cog/obs.h](../../libraries/cog-obs/include/cog/obs.h) |
| HTTP/transport distinction | `cog_net_response_t.http_status`; `cog_net_response_t.outcome`; `cog_net_response_t.error_kind` | [libraries/cog-net/include/cog/net.h](../../libraries/cog-net/include/cog/net.h) |

## Failure boundaries

- One connection/request identity anchors counters; deltas and totals must agree. New admitted attempts carry explicit retry identity rather than silently reusing accepted stream effects.
- Event pointers and string data are borrowed for the callback. Observers copy anything retained and cap table/retention size.
- Sinks run on the owner/calling thread; they must not block core service. No GUI implementation or transport worker thread is required by this diagnostic contract.
- A 429 has an HTTP status with transport outcome OK; DNS/TLS/connect failures carry separate transport classification. Sanitize endpoint labels rather than expose credential query/userinfo.
- Emitting RETRY records an application-admitted attempt; it does not mean cog-net autonomously retries.

## Gap assessment

Connection events cover transport observations. A frontend owns its presentation and cannot infer retry authority from an event.

CTest: `scenario-test_19_connection_events`.
