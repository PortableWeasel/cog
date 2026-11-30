# Scenario 04: Cold start → init → first event

```mermaid
sequenceDiagram
    participant Host
    participant Net
    participant Provider
    participant Core
    Host->>Host: explicit dependency global initialization
    Host->>Net: cog_net_new(acknowledged c-ares profile)
    alt Unsupported resolver or memory profile
      Net-->>Host: UNSUPPORTED, no context / no request
    else Admitted
      Host->>Provider: cog_provider_connect(endpoint,provider)
      Note over Provider: External implementation embeds public cog_provider_t first
      Host->>Core: cog_core_new(session,static tables,service hook)
      Host->>Core: cog_core_enqueue(first event)
      Host->>Core: cog_core_run()
    end
```

## Header coverage

| Trace step | Exact declaration / member | Declaring header |
|---|---|---|
| Config and explicit transaction | `cog_config_tree_new`; `cog_config_begin`; `cog_config_set`; `cog_config_commit` | [libraries/cog-config/include/cog/config.h](../../libraries/cog-config/include/cog/config.h) |
| Observability constructor | `cog_obs_new`; `cog_obs_config_t` | [libraries/cog-obs/include/cog/obs.h](../../libraries/cog-obs/include/cog/obs.h) |
| Transport admission | `cog_net_new`; `cog_net_config_t.host_runtime_initialized`; `cog_net_config_t.dependency_memory`; `cog_net_config_t.dependency_memory_limit` | [libraries/cog-net/include/cog/net.h](../../libraries/cog-net/include/cog/net.h) |
| External provider construction | `cog_provider_t.vtable`; `cog_provider_vtable_t`; `cog_provider_connect` | [libraries/cog-provider/include/cog/provider_vtable.h](../../libraries/cog-provider/include/cog/provider_vtable.h) |
| OpenRouter composition | `cog_openrouter_config_t.net`; `cog_openrouter_provider_vtable` | [libraries/cog-provider/include/cog/openrouter.h](../../libraries/cog-provider/include/cog/openrouter.h) |
| Immutable endpoint configuration | `cog_endpoint_t.implementation_config`; `cog_endpoint_t.generation`; `cog_endpoint_t.api_key` | [libraries/cog-provider/include/cog/endpoint.h](../../libraries/cog-provider/include/cog/endpoint.h) |
| Session and core constructors | `cog_session_new`; `cog_session_config_t` | [libraries/cog-core/include/cog/session.h](../../libraries/cog-core/include/cog/session.h) |
| Static loop composition | `cog_core_new`; `cog_core_config_t`; `cog_core_enqueue`; `cog_core_run` | [libraries/cog-core/include/cog/core.h](../../libraries/cog-core/include/cog/core.h) |
| Optional IPC listener | `cog_ipc_endpoint_new`; `cog_ipc_endpoint_listen` | [libraries/cog-ipc/include/cog/ipc.h](../../libraries/cog-ipc/include/cog/ipc.h) |
| Bounded nonblocking frame service | `cog_ipc_endpoint_new_ex`; `cog_ipc_endpoint_config_t.max_frame_bytes`; `cog_ipc_endpoint_config_t.receive_frames`; `cog_ipc_endpoint_config_t.send_frames`; `cog_ipc_endpoint_config_t.service_quantum`; `cog_ipc_endpoint_service` | [libraries/cog-ipc/include/cog/ipc.h](../../libraries/cog-ipc/include/cog/ipc.h) |

## Failure boundaries

- Every endpoint has constructor-reserved frame queues and bounded nonblocking service. A peer that sends a partial length prefix or stalls halfway through payload retains its own cursor and cannot block unrelated peers. Send OK copies one frame exactly once; retry only AGAIN, which accepted nothing. Receive OVERFLOW reports required bytes and retains the same complete frame across service calls.
- Host initialization is explicit and precedes net/provider construction. There are no implicit constructors, global Cog reference counters or hidden provider selection.
- Net admission requires proven ENABLE_ARES=ON/ENABLE_THREADED_RESOLVER=OFF, runtime ASYNCHDNS, nonempty ares metadata and c-ares-only DNS_SERVERS support. Unknown, threaded and hybrid profiles fail rather than fallback.
- Caller acknowledges DYNAMIC dependency allocations; any nonzero dependency total-memory cap is UNSUPPORTED. Constructors own and release handles but do not establish a total byte ceiling.
- Provider connect reserves state without a network request. An external provider uses only the public first-member base/vtable contract, never a private layout include.
- Construct all dependencies before core, unwind failures in reverse ownership order, and transfer an IPC endpoint only on successful core construction.

## Gap assessment

Explicit constructors cover startup. The host owns dependency initialization and must unwind partially constructed contexts in reverse order.

CTest: `scenario-test_04_cold_start`.

## R01: Configuration, credential resolution and startup

- Explicit max_retries=0 and tool_policy=ASK are real values when their presence bits are set. Parse-filled defaults with no bit cannot override environment/config. Present empty/invalid values fail rather than exposing a lower-priority value.
- REAL without --store resolves a durable file store under absolute XDG_STATE_HOME or HOME. Explicit no-store is text-only; even ALLOW cannot execute. Failed store/credential setup cannot switch to mock.
- base_url is distinct from endpoint_name. Resolved credential bytes are never argv, sessions, fixtures or logs. Constructor failure unwinds copies and clears secret memory.

- Matrix: CLI retries=0 vs env retries=2 => 0; absent CLI bit => env 2; absent env => config; explicit ASK vs env ALLOW => ASK; explicit no-store vs configured durable => disabled.
- Finite zero output/tool/context bounds fail LIMIT; unknown presence bits and simultaneous --store/--no-store fail INVALID_ARG. Callback OVERFLOW reports required capacity without writes; constructor may reserve/retry before publishing app. NOMEM/IO/NOT_FOUND leaves *app=NULL.

## R18: Install, external provider, independent net contexts and cleanup

- External provider embeds cog_provider_t FIRST and uses only installed public headers. All nine static callbacks are required; no src/provider_internal.h dependency or guessed memory prefix.
- Host validates actual shipped c-ares-only provenance (ENABLE_ARES=ON/ENABLE_THREADED_RESOLVER=OFF), runtime ASYNCHDNS/ares and DNS_SERVERS probe. Threaded/hybrid/unknown builds fail UNSUPPORTED. No QUICK_EXIT abandoned thread workaround.
- Two net contexts have independent slots, IDs, rings and cleanup. Freeing A cannot invalidate B, and never calls dependency-global cleanup. Shared context providers use id-local peek/ack, not accidental global draining.
- DYNAMIC explicitly permits third-party handle-owned service-time allocation; no total memory bound is promised. Nonzero dependency_memory_limit is UNSUPPORTED.

- Mixed/reverse public-header standalone C11/C++17 compilation and out-of-tree static-vtable consumer must pass. Installed provider target must export the new net usage requirements; core retains only forward dependencies.
- Allocation/backend failure unwinds local handles without cleaning the host runtime. Maintained shipped dependency build repeats the controlled DNS cancellation suite; research versions are not permanent version approval.
