# Scenario 18: Structured observability and trace collection

```mermaid
sequenceDiagram
    participant App
    participant Obs
    participant Sink
    App->>Obs: cog_obs_trace_begin(span,id)
    App->>Obs: cog_obs_log(severity,message,typed fields)
    App->>Obs: cog_obs_diag_publish(snapshot)
    Obs->>Sink: configured borrowed sink callbacks
    App->>Obs: cog_obs_trace_end(id,status)
    Obs->>Sink: cog_obs_span_record_t
    alt Destination buffer too short
      App->>Obs: cog_obs_log_to / cog_obs_diag_format
      Obs-->>App: OVERFLOW with required length; no partial success
    end
```

## Header coverage

| Trace step | Exact declaration / member | Declaring header |
|---|---|---|
| Explicit context and sinks | `cog_obs_new`; `cog_obs_config_t`; `cog_obs_sink_table_t`; `cog_obs_trace_sink_fn` | [libraries/cog-obs/include/cog/obs.h](../../libraries/cog-obs/include/cog/obs.h) |
| Typed structured fields | `cog_obs_field_desc_t`; `cog_obs_field_table_t`; `cog_obs_field_t`; `cog_obs_severity_t` | [libraries/cog-obs/include/cog/obs_types.h](../../libraries/cog-obs/include/cog/obs_types.h) |
| Generic logging and formatted copy | `cog_obs_log`; `cog_obs_log_to` | [libraries/cog-obs/include/cog/obs.h](../../libraries/cog-obs/include/cog/obs.h) |
| Trace nesting | `cog_obs_trace_begin`; `cog_obs_trace_end`; `cog_obs_trace_current`; `cog_obs_trace_depth` | [libraries/cog-obs/include/cog/obs.h](../../libraries/cog-obs/include/cog/obs.h) |
| Trace output record | `cog_obs_span_record_t`; `cog_obs_span_id_t` | [libraries/cog-obs/include/cog/obs_types.h](../../libraries/cog-obs/include/cog/obs_types.h) |
| Diagnostic snapshots | `cog_obs_diag_publish`; `cog_obs_diag_at`; `cog_obs_diag_count`; `cog_obs_diag_format`; `cog_obs_conn_snapshot_t` | [libraries/cog-obs/include/cog/obs.h](../../libraries/cog-obs/include/cog/obs.h) |
| Reported usage / metrics source | `cog_usage_t.tokens_known`; `cog_usage_t.cost_known` | [libraries/cog-core/include/cog/message.h](../../libraries/cog-core/include/cog/message.h) |
| Session timing/cost | `cog_session_set_timing`; `cog_session_set_cost`; `cog_session_cumulative_timing`; `cog_session_cumulative_cost` | [libraries/cog-core/include/cog/session.h](../../libraries/cog-core/include/cog/session.h) |

## Failure boundaries

- Field descriptors and sink tables are static read-only data. Each obs context owns its scratch/span/diagnostic capacities; there is no global/thread-local ambient trace stack.
- Span end follows reverse nesting order; sink/format/type/capacity failures remain errors, not swallowed telemetry loss.
- Provider/tool timing and reported usage are explicit typed fields, not nonexistent special log helpers. Unknown token/cost metadata remains unavailable.
- Sinks are application-owned. File creation/JSON trace-file encoding is not an implicit Cog side effect. Sanitize before callbacks or persistence; diagnostic output must not dump raw secret-bearing session state.
- Callbacks execute on the caller's owner thread and must cooperate with bounded service; no extra transport worker thread is implied.

## Gap assessment

Structured records and spans carry timing and status. Unknown usage remains unknown.

CTest: `scenario-test_18_observability`.
