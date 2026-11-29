# Scenario 08: Hot config reload with in-flight generation isolation

Stage 14.D pass-2 retrace from public-contract baseline `29b41e8`.
This replaces the earlier schematic SVG as the normative call trace. The SVG is
retained as historical design material and is not current API coverage.

## Sequence diagram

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

## Exact public-header coverage

Names below are exact declared functions, types, enum members or struct fields;
application-only policy/envelope steps are identified explicitly rather than
presented as library calls. Each header path names the declaring public file.

| Trace step | Exact declaration / member | Declaring header |
|---|---|---|
| Candidate transaction | `cog_config_begin`; `cog_config_set`; `cog_config_commit`; `cog_config_rollback`; `cog_config_register_validator` | [libraries/cog-config/include/cog/config.h](../../libraries/cog-config/include/cog/config.h) |
| Read validated values | `cog_config_get`; `cog_config_list` | [libraries/cog-config/include/cog/config.h](../../libraries/cog-config/include/cog/config.h) |
| Immutable endpoint view | `cog_endpoint_t.generation`; `cog_endpoint_t.implementation_config`; `cog_endpoint_t.api_key`; `cog_endpoint_table_t` | [libraries/cog-provider/include/cog/endpoint.h](../../libraries/cog-provider/include/cog/endpoint.h) |
| Request generation / copied inputs | `cog_provider_request_t.configuration_generation` | [libraries/cog-provider/include/cog/provider_request.h](../../libraries/cog-provider/include/cog/provider_request.h) |
| Independent instance lifetime | `cog_provider_connect`; `cog_provider_send`; `cog_provider_disconnect` | [libraries/cog-provider/include/cog/provider_vtable.h](../../libraries/cog-provider/include/cog/provider_vtable.h) |
| Application notification | `COG_EVENT_CONFIG_CHANGED` | [libraries/cog-core/include/cog/event.h](../../libraries/cog-core/include/cog/event.h) |
| Explicit presence-aware startup inputs | `cog_cli_options_t.explicit_options`; `cog_cli_option_bit_t` | [applications/cog-cli/include/cog_cli/cli.h](../../applications/cog-cli/include/cog_cli/cli.h) |

## Ownership, errors and adversarial branches

- Never mutate a static vtable or an endpoint/model/secret generation borrowed by an in-flight provider.
- Prepare and validate the complete copied endpoint/secret generation from candidate transaction values before commit. Provider connect has no wire effects. Commit failure discards that prepared instance; success publishes it without another fallible constructor step. Do not commit config first and discover afterward that the provider cannot be constructed.
- The old generation remains valid until its final provider disconnects. Secrets are resolved in memory and never copied to config logs, sessions or raw debug fields.
- CLI/environment/config/default precedence must preserve an explicitly supplied zero retry count or ASK policy; absence is not inferred from the numeric value.

## Gap analysis and release amendment

There is no public `cog_config_reload` watcher API. File watching, generation construction and publication are application composition. The shared R-series resolves presence/default combinations and startup behavior; this trace does not invent mutable provider registration.

## Executable evidence and required follow-up

Existing baseline test: [`tests/scenarios/test_08_config_reload.c`](../../tests/scenarios/test_08_config_reload.c). It exists as historical
engine/mock application evidence. It was not rerun in this design-only pass and
does not prove the new mandatory headers, real transport or durable-tool behavior.

Future conformance requirements: Reload during active request, invalid secret/candidate rollback, independent generations, explicit zero/ASK overrides and no old-generation use-after-free.

Header tracing is complete only where the gap analysis says so. Production
implementation and executable scenario migration remain gated by pass 3 and the
independent final review; no passing runtime result is inferred from these tables.

## Pass-3 bounded configuration retrace (E07)

`cog_config_tree_new_ex` reserves aggregate node/string, transaction-identity
and validator limits through `cog_config_limits_t`
([config.h](../../libraries/cog-config/include/cog/config.h)). begin/set/register
never grow storage. Finalized transaction handles retain identity only up to the
configured ceiling; begin then returns LIMIT with no candidate. A rejected commit
may return LIMIT and finalize only its candidate if reset cannot fit; running
configuration and the already published provider generation stay unchanged.
Every config operation, including reads, stays on its owner thread. Delivery J
must test exact pool/identity limits and retain the old generation on each failure.

## Explicit bounded application reload amendment

The [R12 live application design](../DESIGN.md#configuration-and-reload) supplies an
explicit owner-thread app API and terminal reload command; no watcher is needed.
Candidate generation/provider construction and known-prefix preflight precede
actual config commit, followed only by infallible future publication. One old
application turn remains pinned through tools/retries/output. Safe idle activation
updates `cog_core_set_provider` and app aliases before old disconnect/secret free.
The control tree/reservations and reload attempts are finite, and unrelated
store/guard/workspace/policy/limits are not changed. This header-only follow-up
adds no conformance result to the historical snapshot test above.

## Shared settings store

Design trace for the [shared settings schema](../DESIGN.md#shared-provider-and-prompt-settings).
The persistent editing and settings-resolution interfaces require public
contracts. The tree, instruction reader, and runtime lifecycle use existing APIs.

| Flow | Expected result |
|---|---|
| One editor stages a provider, profile and prompt reference in separate invocations. A second process reads the committed settings. | The first editor sees its candidate and diff. The second process sees the previous committed revision until the first editor commits the complete valid candidate. |
| Two editors start from one revision. Editor A commits, then editor B commits. | B's stale base is detected under the writer lock. A's values remain committed. B can inspect or revert its own edits. |
| An editor deletes a provider or prompt that a profile still references. | Validation rejects the commit. The old revision remains readable and the editor can repair its candidate. Updating the references and deleting the record in one candidate can succeed. |
| Two provider connections select the same API record. An editor stages an unknown revision or deletes the referenced API record. | With the supported revision, each connection keeps its own URL and credential reference and uses the same compiled adapter. The invalid edit fails validation before credential resolution or provider traffic. |
| Two profiles use the same OpenAI base URL, credential reference and model but select Chat Completions and the proposed Responses contract through different connections. | The compiled Chat Completions profile resolves its route and template. Responses returns UNSUPPORTED before credential lookup while its adapter remains proposed. A supported profile switch rejects incompatible retained continuation before sending. |
| A write fails before rename, or the directory sync fails after rename. | Readers see a complete revision. The former preserves the old revision. The latter reports indeterminate durability and requires a fresh read before retry. |
| CLI and another embedder start from the same committed profile. | Both resolve the same adapter, model and prompt. Credential bytes are present only in their runtime host memory. Legacy CLI configuration still uses its existing precedence and validation. |
| A runtime applies a settings revision with a missing prompt file or credential, or an incompatible model/template. | Preparation fails before a provider send. The previous active generation and instruction binding remain usable. |
| A valid revision changes model and prompt during a streaming turn. | The turn finishes on the old pair. `cog_runtime_reload` publishes the matching provider and snapshot together at safe idle. A future turn uses the new pair. Resume restores the durable instruction binding even if the prompt file has changed. |
| A resumed session's committed profile now selects a different model/template, or a legacy session is opened with instructions enabled. | A mismatched pinned resume fails before send. A compatible profile restores the recorded context. Legacy history gains an initial context only through explicit adoption and its existing safety checks. |

### Noninteractive settings editor

Invoke `cog config set providers.lab.base-url https://lab.example/v1` before
configuring a model. In a fresh process, `list providers` includes lab and
`list providers.lab` includes unset fields. A misspelled field fails without
creating an instance. Commit checks required fields and cross-record references.
Repair the same draft, commit, and read the result as a different editor. A
concurrent draft based on the previous revision can still be inspected or reverted.

An editor stages an HTTP vLLM endpoint and references an API record using
`openai.chat-completions` revision 1. Commit validates the complete draft
in either edit order. Changing the same API record to the OpenRouter contract
requires an HTTPS endpoint before the next commit.

The `unit-settings-durability` fixture injects a replacement-file sync
failure before rename and a directory sync failure after rename through
`cog_settings_commit`. It reopens the committed snapshot and the named
editor after each outcome to check what readers and the retry path see.

A standalone chat and an installed embedder call
[`cog_settings_resolve_profile`](../../libraries/cog-config/include/cog/settings.h)
to select a profile, connection, and API from one committed revision. The
result carries the selected record names, credential reference and relative
prompt file path.
An unsupported API or revision returns before either frontend opens the prompt,
looks up the credential, or sends a request. Failed resolution leaves the
caller's previous selection intact.

The standalone named-agent entry point uses `cog_settings_resolve_agent` from
the same header. It selects the agent's source and provider profile in one
read. An explicit profile takes precedence over the first preferred profile,
and a role with no preferences uses `profiles.selected`. Resolution succeeds
without reading the instruction or granting a tool. Runtime construction must
then call [`cog_runtime_settings_snapshot_new`](../../libraries/cog-runtime/include/cog/runtime_instructions.h)
to load the selected sources, parse the agent, and restrict its tools under host
policy. The frontend passes that snapshot to new-session construction or
paired reload before sending a request. Missing or unsafe sources fail during
preparation. Compatible pinned resume restores the checkpoint without using
that source reader.

At the installed terminal, `--agent reviewer` selects the committed role and
its preferred profile. An explicit `--profile` can select another connection.
The constructor admits the new snapshot before the first input. Tool
declarations and admission use the same snapshot, with workspace scope checks
before a permitted file effect. The terminal drives the runtime and
acknowledges its local views. An unsolicited call outside the role's grant
produces a denied tool result. `--resume` restores the saved text, tools and
agent identity. `--adopt-legacy` explicitly requests initial context adoption.

The relocated `integration-installed-runtime-only` consumer commits a
replacement model and prompt during the old provider's streaming response.
The fixture rejects a missing source and an incompatible provider/snapshot
pair before connection, then calls `cog_runtime_reload` with a matching pair.
It observes both IDs activate together at safe idle. The next request uses
the replacement model and prompt, and compatible resume restores the new
checkpoint after the replacement prompt file is removed.

A standalone chat can resume the same instruction-free durable session using a
different saved profile. Rebuild the wire request from complete core messages,
including tool call IDs and results. Reject incompatible opaque history during
preflight. Never replay an unfinished tool or change a stored message to switch.

### Discovering models before selecting a profile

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
