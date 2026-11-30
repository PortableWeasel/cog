# Embed Cog

## Develop a UI against the public runtime

Link `cog::runtime` and include `<cog/runtime.h>` and `<cog/mock_provider.h>`.
Use the regular `cog_runtime_config_t` with a fixture model and endpoint. For
a text-only fixture, use `cog_store_null_backend` and leave the tool table empty.

```c
static const cog_provider_delta_t events[] = {
    {.kind = COG_PROVIDER_DELTA_TEXT, .data = "## Preview\n", .data_len = 11U},
    {.kind = COG_PROVIDER_DELTA_TEXT, .data = "**Done**", .data_len = 8U},
    {.kind = COG_PROVIDER_DELTA_FINISH, .finish_reason = COG_FINISH_REASON_STOP},
};
static const cog_mock_delta_script_t script = {
    .deltas = events, .count = sizeof(events) / sizeof(events[0]),
    .delay_ms = 200U, .repeat = SIZE_MAX,
};
static const cog_model_t model = {
    .id = "ui-fixture", .capabilities = COG_MODEL_CAPABILITY_STREAMING,
};
static const cog_model_table_t models = {&model, 1U};
static const cog_endpoint_t endpoint = {
    .name = "ui-fixture", .vtable = &cog_mock_delta_provider_vtable,
    .models = &models, .implementation_config = &script, .generation = 1U,
};
```

Set `config.provider.endpoint = &endpoint` and `config.provider.model_id` to
`"ui-fixture"`. Drive `cog_runtime_step` from your event loop. Render or copy the
borrowed `cog_runtime_view` before acknowledging its exact serial. Use the step's
`max_wait_ms` to bound the wait for the next tick. With a delayed script you can
interact during streaming. Use zero delay in automated checks and assert exact
snapshot contents and statuses. The initial delay starts at the first poll after
each send. After cancelling an unfinished response, the next send starts at the
next scripted response. Set `repeat` to replay the whole scenario after its end.

Add a `FINISH` with `COG_FINISH_REASON_ERROR` and a non-OK outcome after a text
delta to exercise a visible partial failure. `TOOL_BEGIN`, `TOOL_ARGUMENTS`,
`TOOL_END` and `FINISH/TOOL_CALLS` exercise the regular tool pipeline with the
host's declared tool bindings and policy. The provider returns scripted data.
The runtime still owns approval and any tool execution.

The [public-only C fixture](../tests/external-consumer/runtime-only/ui_fixture.c)
exercises pacing with explicit poll timestamps, overflow and cancellation,
snapshot acknowledgment and retention, follow-up streaming and partial failure.
Run `ctest --test-dir build -R '^runtime-public-ui-fixture$' --output-on-failure`.
The same fixture runs against a relocated install in `integration-installed-runtime-only`
when configured with `-DCOG_BUILD_CLI=OFF`.


## Install and embed

From the configured build, stage the vendored SDK and run its consumer test:

```bash
prefix="$PWD/install/stage"
cmake --install build --prefix "$prefix"
"$prefix/bin/cog-cli" --backend mock --no-store --prompt hello
ctest --test-dir build -R '^integration-installed-embedder$' --output-on-failure
```

The external fixture checks normal install/two relocations, public headers,
relative RPATH and no loader overrides/manual staging. Its CLI-only target
checks transitive orchestrator closure. The public app API is single-process;
private `src/host_runtime.h` is not installed. Installed native lifecycle,
public REAL TLS execution and MOCK UI roles have separate fixtures. The
`cli-chat-completions-history` fixture drives the installed coordinator and
controller against a local Chat Completions server. It checks which process
sent each child request, a denied edit, parent result delivery and pinned resume.
The native OpenRouter fixture exercises TLS through the in-tree coordinator. See the
[external project](../tests/external-consumer/README.md) and
accepted receipt (`tix show f016189`).

For a UI-independent embedding API, link `cog::runtime` and include
[`cog/runtime.h`](../libraries/cog-runtime/include/cog/runtime.h). Supply resolved
endpoints, original static tool bindings, explicit capacities and optional
instruction sources/snapshots. Drive `begin` / `step`, copy retained `view`
results and `ack` them before further admission. The runtime owns execution;
the host owns input and rendering. Native workers execute children while the
public runtime root remains local. The installed [scripted mock provider](#develop-a-ui-against-the-public-runtime)
gives UI developers deterministic streaming, cancellation and error fixtures.

`cog::instructions` also works independently: callers can construct catalogs
from supplied bytes or use its bounded source reader. It has no UI, provider or
network dependency. Provider templates consume neutral prompt bundles.

A CLI-disabled build exercises a separate installed runtime consumer:

```bash
cmake -S . -B build-runtime-off -DCOG_BUILD_CLI=OFF -DCOG_ENABLE_WERROR=ON
cmake --build build-runtime-off -j4
ctest --test-dir build-runtime-off -R integration-installed-runtime-only --output-on-failure
```

The fixture relocates the install, rejects CLI headers and targets, then drives
both a host-supplied provider and the public scripted mock using installed headers
and libraries.

Custom stores supply a static `cog_store_vtable_t` and caller-owned
`backend_context`, alive through all guards and `cog_store_free`. Generic free
never destroys it. Fenced stores implement the complete owner/checkpoint/
recovery callback groups. Guard-wrapper allocation precedes custom normal/
recovery acquire callbacks. For a valid guard, release INVALID_STATE alone is a
nonconsuming refusal; OK, IO, AGAIN and every other result consume both backend
handle and wrapper. Clear consumed aliases and never retry them. Existing
retain-on-error backends require explicit migration. The complete public
[fenced example](../tests/external-consumer/project/fenced_store.c) and
[guard contract](../libraries/cog-core/include/cog/session_store.h) show the
tested pattern.
