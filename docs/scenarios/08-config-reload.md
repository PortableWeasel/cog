# Scenario 08: Hot config reload with in-flight generation isolation

```mermaid
sequenceDiagram
    participant App
    participant Config
    participant ProviderOld
    participant ProviderNew
    App->>Config: cog_config_begin(txn)
    App->>Config: cog_config_set(candidate values)
    App->>Config: cog_config_get(candidate values)
    App->>ProviderNew: prepare generation and cog_provider_connect without network
    alt Candidate construction fails
      App->>Config: cog_config_rollback(txn)
      App->>ProviderOld: continue using old immutable generation
    else Complete replacement prepared
      App->>Config: cog_config_commit(txn)
      alt Validator rejects or commit fails
        App->>ProviderNew: disconnect and discard prepared generation
        App->>ProviderOld: continue unchanged
      else Commit succeeds
        App->>App: publish prepared replacement for future turns
      end
      ProviderOld-->>App: existing turn finishes with old secret/model/config
      App->>ProviderOld: disconnect before releasing old generation
    end
```

## Header coverage

| Trace step | Exact declaration / member | Declaring header |
|---|---|---|
| Candidate transaction | `cog_config_begin`; `cog_config_set`; `cog_config_commit`; `cog_config_rollback`; `cog_config_register_validator` | [libraries/cog-config/include/cog/config.h](../../libraries/cog-config/include/cog/config.h) |
| Read validated values | `cog_config_get`; `cog_config_list` | [libraries/cog-config/include/cog/config.h](../../libraries/cog-config/include/cog/config.h) |
| Immutable endpoint view | `cog_endpoint_t.generation`; `cog_endpoint_t.implementation_config`; `cog_endpoint_t.api_key`; `cog_endpoint_table_t` | [libraries/cog-provider/include/cog/endpoint.h](../../libraries/cog-provider/include/cog/endpoint.h) |
| Request generation / copied inputs | `cog_provider_request_t.configuration_generation` | [libraries/cog-provider/include/cog/provider_request.h](../../libraries/cog-provider/include/cog/provider_request.h) |
| Independent instance lifetime | `cog_provider_connect`; `cog_provider_send`; `cog_provider_disconnect` | [libraries/cog-provider/include/cog/provider_vtable.h](../../libraries/cog-provider/include/cog/provider_vtable.h) |
| Application notification | `COG_EVENT_CONFIG_CHANGED` | [libraries/cog-core/include/cog/event.h](../../libraries/cog-core/include/cog/event.h) |
| Explicit presence-aware startup inputs | `cog_cli_options_t.explicit_options`; `cog_cli_option_bit_t` | [applications/cog-cli/include/cog_cli/cli.h](../../applications/cog-cli/include/cog_cli/cli.h) |

## Failure boundaries

- Never mutate a static vtable or an endpoint/model/secret generation borrowed by an in-flight provider.
- Prepare and validate the complete copied endpoint/secret generation from candidate transaction values before commit. Provider connect has no wire effects. Commit failure discards that prepared instance; success publishes it without another fallible constructor step. Do not commit config first and discover afterward that the provider cannot be constructed.
- The old generation remains valid until its final provider disconnects. Secrets are resolved in memory and never copied to config logs, sessions or raw debug fields.
- CLI/environment/config/default precedence must preserve an explicitly supplied zero retry count or ASK policy; absence is not inferred from the numeric value.

## Gap assessment

The config transaction covers validation and commit. Watching files and deciding when to publish a new generation belong to the host.

CTest: `scenario-test_08_config_reload`.

## R12: Configuration reload with pinned in-flight generations

- Prepare complete copied endpoint/model/secret/provider generation before commit, with no wire effects. Construction failure rolls back candidate and keeps old running config. Commit failure discards prepared provider. After successful commit only infallible publication remains; no partially adopted generation.
- Old instance borrows old endpoint/config/credential until disconnect; no mutation/refcount/global registry. New request.configuration_generation must match selected endpoint generation.
- Already-sent request retains copied data and original generation through completion/cancel. Changing limits/policy cannot retroactively authorize old tool calls; admission uses the fixed generation and explicit decision.

- Inject config validation, secret resolution and new provider NOMEM failures: old in-flight and published state remain usable. Never clear an old credential while provider/owned transfer headers still borrow/copy it.
- Reload at retained next OVERFLOW does not replace selected delta/identity. A later new generation cannot reinterpret old opaque bytes under an incompatible namespace/format.

## Discovering models before selecting a profile


1. The config command calls `cog_settings_resolve_provider` on committed
   settings, even when the editor has staged a different URL.
2. The host resolves the connection's environment credential and calls
   `cog_model_catalog_request`. Unsupported contracts fail before submission.
   Missing credentials and HTTP 401/403 produce an authentication error.
3. A successful bounded GET is validated by `cog_model_catalog_decode`.
   The CLI prints one service ID per line. A malformed entry, exhausted
   response capacity or unreachable server yields an error and no IDs.
4. The user stages a provider-local alias and selects it with the ordinary
   profile commands. Offline listing and existing aliases work after failures.
