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

## Grouped settings edits

```mermaid
sequenceDiagram
    participant Frontend
    participant Editor as Cog settings editor
    participant Draft as Named draft file
    Frontend->>Editor: cog_settings_open
    Frontend->>Editor: cog_settings_set_many(filled assignments)
    Editor->>Editor: Check paths and scalars, copy candidate, apply assignments
    alt Invalid assignment, insufficient capacity, or write failure before replacement
        Editor-->>Frontend: Return error, retain prior candidate and draft
    else Complete candidate serialized and synced
        Editor->>Draft: Atomically replace named draft
        alt Directory sync fails
            Editor-->>Frontend: INDETERMINATE, close and reopen
        else Directory sync succeeds
            Editor-->>Frontend: OK, all assignments visible in draft
        end
    end
    Frontend->>Editor: Later commit or revert
```

The frontend omits blank fields. [Settings](../../libraries/cog-config/include/cog/settings.h)
declares `cog_settings_open`, `cog_settings_set_many`, `cog_settings_invalid_field`,
`cog_settings_changes`, `cog_settings_commit`, and `cog_settings_revert`. Cog
owns the directory lock and all persistence. Validation of record completeness,
references and typed values stays at commit. A different editor keeps reading
the committed revision until that commit succeeds.

The first durable draft effect is replacement of the named draft. An invalid
assignment, insufficient capacity or regular-file sync failure leaves both the
open candidate and the disk draft usable. An uncertain directory sync after
replacement invalidates the editor. Reopening observes a whole draft and
allows the frontend to decide whether another stage is needed.

This adds a settings-editor path upstream of scenario 08. The 20 core
scenarios keep their current transaction, runtime and provider interfaces.
Contract coverage is in `unit-settings-durability`, which exercises both
file sync boundaries and compares reopened draft and committed values.


## Version 1 profile launch

```mermaid
sequenceDiagram
    participant CLI
    participant Settings
    participant Runtime
    participant Provider
    CLI->>Settings: resolve a committed default or named profile
    Settings-->>CLI: provider, effective model, ordered sources, defaults
    CLI->>Runtime: prepare bounded instruction snapshot and host bindings
    alt Selected source fails
        Runtime-->>CLI: fail preparation
    else All selected sources read
        CLI->>Runtime: start one immutable generation
        Runtime->>Provider: send service ID, output budget and ordered instructions
    end
```

| Trace step | Public contract |
|---|---|
| Resolve one committed selection | [`cog_settings_resolve_profile`](../../libraries/cog-config/include/cog/settings.h) |
| Compose ordered agent bodies | [`cog_runtime_settings_snapshot_new`](../../libraries/cog-runtime/include/cog/runtime_instructions.h) |
| Apply model limits and protocol | [`cog_model_t`](../../libraries/cog-provider/include/cog/endpoint.h), [`cog_chat_completions_config_t`](../../libraries/cog-provider/include/cog/chat_completions.h) |

Edited drafts never select a connection for an ordinary launch. An unknown
model or an unreadable selected source stops preparation before wire I/O.
Barring tool calls on a model or omitting an agent grant suppresses those
declarations and prevents the corresponding workspace effects. Launch sources
are bounded by the existing snapshot and provider limits. Cog caps output
against the model's configured token ceilings. Provider-side tokenization
determines how much of the remaining context budget a request consumes.

CTest: `cli-chat-completions-history` captures typed profile launches with
default and explicit model selection, ordered fragments, unauthenticated
HTTP and HTTPS, scoped tool grants and failure before send.

The installed `cli-config-commands` fixture selects two offerings of one local
model and switches profiles against a loopback catalog. It compares the
requested policy, runtime and serving ceilings, changes an explicit launch
cap, and verifies that an offline, unavailable or malformed catalog leaves
unreported capacities unknown. It exercises both schema generations and checks
that previewing limits preserves the editor's draft.
