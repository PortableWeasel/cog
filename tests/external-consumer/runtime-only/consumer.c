/* Installed runtime-only consumer: no CLI or private Cog headers. */
#include <cog/runtime.h>
#include <cog/runtime_instructions.h>
#include <cog/provider_vtable.h>
#include <cog/chat_completions.h>
#include <cog/settings.h>
#include <cog/workspace.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "runtime:%d: %s\n", __LINE__, #c); exit(1); } } while (0)
typedef struct external_provider {
    cog_provider_t base;
    const cog_endpoint_t *endpoint;
    bool live, active, text_pending, clock_set, retained, hold_finish;
    const char *expected_prompt;
    uint64_t now, sequence;
    size_t connects, sends, preflights;
    cog_provider_request_t accepted;
    cog_message_t accepted_message;
    char model[32], text[64];
    cog_provider_error_t error;
} external_provider_t;
_Static_assert(offsetof(external_provider_t, base) == 0U, "public first-member base");
typedef struct external_provider_config { external_provider_t *instance; } external_provider_config_t;
static const cog_provider_vtable_t provider_ops;
static cog_result_t external_connect(const cog_endpoint_t *endpoint, cog_provider_t **out)
{
    const external_provider_config_t *binding = endpoint->implementation_config;
    external_provider_t *p = binding != NULL ? binding->instance : NULL;
    if (p == NULL || p->live) return COG_ERROR_INVALID_STATE;
    ++p->connects; p->base.vtable = &provider_ops; p->endpoint = endpoint; p->live = true;
    *out = &p->base; return COG_OK;
}
static cog_result_t external_disconnect(cog_provider_t *base)
{ external_provider_t *p = (external_provider_t *)base; p->live = false; p->active = false; return COG_OK; }
static cog_result_t external_preflight(cog_provider_t *base, const cog_provider_request_t *r,
                                       cog_provider_preflight_stage_t stage)
{
    external_provider_t *p = (external_provider_t *)base; ++p->preflights;
    if (p->active) return COG_ERROR_INVALID_STATE;
    if (cog_endpoint_model_lookup(p->endpoint, r->model_id, NULL) != COG_OK)
        return COG_ERROR_NOT_FOUND;
    if (r->configuration_generation != p->endpoint->generation) return COG_ERROR_INVALID_ARG;
    if (stage == COG_PROVIDER_PREFLIGHT_PENDING_TOOLS || r->tools_json != NULL)
        return COG_ERROR_UNSUPPORTED;
    if (r->message_count == 0U) return COG_OK;
    if (p->expected_prompt) {
        if (r->messages[0].role != COG_MESSAGE_ROLE_SYSTEM ||
            !r->messages[0].content || !strstr(r->messages[0].content, p->expected_prompt))
            return COG_ERROR_PROTOCOL;
        return COG_OK;
    }
    if (r->message_count > 1U) return COG_ERROR_UNSUPPORTED;
    const cog_message_t *m = &r->messages[0];
    if (m->role != COG_MESSAGE_ROLE_USER || m->name != NULL || m->opaque_count != 0U ||
        m->tool_call_count != 0U || m->usage.currency != NULL) return COG_ERROR_UNSUPPORTED;
    return strlen(r->model_id) >= sizeof(p->model) || m->content_len >= sizeof(p->text) ? COG_ERROR_LIMIT : COG_OK;
}
static cog_result_t external_send(cog_provider_t *base, const cog_provider_request_t *r)
{
    external_provider_t *p = (external_provider_t *)base;
    cog_result_t rc = external_preflight(base, r, COG_PROVIDER_PREFLIGHT_COMPLETE);
    if (rc != COG_OK) return rc;
    if (!r->message_count || strlen(r->model_id) >= sizeof(p->model)) return COG_ERROR_LIMIT;
    const cog_message_t *message = &r->messages[r->message_count - 1U];
    if (message->role != COG_MESSAGE_ROLE_USER || message->content_len >= sizeof(p->text))
        return COG_ERROR_INVALID_ARG;
    strcpy(p->model, r->model_id);
    if (message->content_len != 0U) memcpy(p->text, message->content, message->content_len);
    p->text[message->content_len] = '\0';
    p->accepted = *r; p->accepted.model_id = p->model;
    p->accepted_message = *message; p->accepted_message.content = p->text;
    p->accepted_message.tool_calls = NULL; p->accepted_message.opaque = NULL;
    p->accepted.messages = &p->accepted_message;
    ++p->sends; p->active = p->text_pending = true; p->sequence = 0U; p->retained = false;
    p->error = (cog_provider_error_t){0}; return COG_OK;
}
static cog_result_t external_poll(cog_provider_t *base, uint64_t now, uint64_t *deadline)
{
    external_provider_t *p = (external_provider_t *)base;
    if (p->clock_set && now < p->now) return COG_ERROR_INVALID_ARG;
    p->clock_set = true; p->now = now; *deadline = UINT64_MAX; return COG_OK;
}
static cog_result_t external_cancel(cog_provider_t *base)
{
    external_provider_t *p = (external_provider_t *)base;
    if (p->active) {
        p->hold_finish = false;
        if (!p->retained) p->text_pending = false;
        p->error = (cog_provider_error_t){.code = COG_ERROR_ABORTED,
        .message = "external cancelled", .kind = COG_PROVIDER_ERROR_CANCELLED,
        .output_accepted = p->sequence != 0U || p->retained,
        .replay_safe = p->sequence == 0U && !p->retained};
    }
    return COG_OK;
}
static cog_result_t external_next(cog_provider_t *base, cog_provider_delta_t *out,
                                  void *storage, size_t capacity, size_t *required)
{
    external_provider_t *p = (external_provider_t *)base;
    if (!p->active) return COG_ERROR_INVALID_STATE;
    if (p->text_pending) {
        p->retained = true; *required = sizeof("embedded");
        if (capacity < *required) return COG_ERROR_OVERFLOW;
        memcpy(storage, "embedded", *required);
        *out = (cog_provider_delta_t){.kind = COG_PROVIDER_DELTA_TEXT,
            .sequence = ++p->sequence, .data = storage, .data_len = 8U};
        p->text_pending = p->retained = false; return COG_OK;
    }
    if (p->hold_finish) return COG_ERROR_AGAIN;
    *required = 0U;
    *out = (cog_provider_delta_t){.kind = COG_PROVIDER_DELTA_FINISH, .sequence = ++p->sequence,
        .outcome = p->error.code, .finish_reason = p->error.code == COG_OK ? COG_FINISH_REASON_STOP : COG_FINISH_REASON_CANCELLED};
    p->active = false; return COG_OK;
}
static cog_result_t external_receive(cog_provider_t *base, cog_provider_response_t *out)
{
    external_provider_t *p = (external_provider_t *)base;
    if (!p->active) return COG_ERROR_INVALID_STATE;
    if (p->error.code != COG_OK) {
        out->content_len = 0U; out->is_complete = true;
        out->finish_reason = COG_FINISH_REASON_CANCELLED; p->active = false; return p->error.code;
    }
    out->content_len = 8U;
    if (out->content_capacity < sizeof("embedded")) return COG_ERROR_OVERFLOW;
    memcpy(out->content, "embedded", sizeof("embedded")); out->is_complete = true;
    out->finish_reason = COG_FINISH_REASON_STOP; p->active = false; return COG_OK;
}
static cog_result_t external_error(const cog_provider_t *base, cog_provider_error_t *out)
{
    const external_provider_t *p = (const external_provider_t *)base;
    if (p->error.code == COG_OK) return COG_ERROR_NOT_FOUND;
    *out = p->error; return COG_OK;
}
static const cog_provider_vtable_t provider_ops = {external_connect, external_disconnect,
    external_send, external_receive, external_poll, external_cancel, external_next, external_error, external_preflight};

static void check_settings_snapshot(const char *directory, const cog_settings_agent_t *agent)
{
    cog_runtime_settings_sources_t sources = {.directory = directory,
        .system_prompt_file = agent->profile.system_prompt_file,
        .agent_file = agent->instructions_file, .catalog_generation = 5U,
        .reader_limits = {1U, 256U, 4096U, 8192U, 1U, 8U, 16U, 1024U}};
    const cog_instruction_limits_t limits = {4U, 4U, 256U, 4096U, 1024U,
        32768U, 8U, 8U, 4U, 4U};
    cog_prompt_tool_binding_t tools[] = {
        {.descriptor = &cog_workspace_tools.tools[0], .policy = COG_PROMPT_TOOL_ALLOW},
        {.descriptor = &cog_workspace_tools.tools[2], .policy = COG_PROMPT_TOOL_ALLOW}
    };
    const cog_instruction_selection_t selection = {.snapshot_id = 1U,
        .workspace_root_id = "workspace", .scope = "", .agent_name = "reviewer",
        .model_id = agent->profile.model, .template_id = "chat", .template_revision = 1U,
        .max_context_bytes = 8192U, .max_output_tokens = 100U, .max_tool_rounds = 4U,
        .bindings = tools, .binding_count = sizeof(tools) / sizeof(tools[0]),
        .provider_connection = agent->profile.provider_name};
    cog_instruction_snapshot_t *snapshot = NULL;
    CHECK(cog_runtime_settings_snapshot_new(&snapshot, &sources, &limits, &selection) == COG_OK);
    cog_instruction_manifest_t manifest;
    CHECK(cog_instruction_snapshot_view(snapshot, &manifest) == COG_OK);
    CHECK(manifest.catalog_generation == 5U && strcmp(manifest.agent_name, "reviewer") == 0);
    CHECK(strcmp(manifest.provider_connection, "local") == 0);
    CHECK(manifest.source_count == 2U && manifest.fragment_count == 3U);
    CHECK(strcmp(manifest.fragments[0].text, "Operator policy.\n") == 0);
    CHECK(strcmp(manifest.fragments[1].text, "Review the input.\n") == 0);
    CHECK(manifest.tool_count == 1U && strcmp(manifest.tools[0].name, "read_file") == 0);
    cog_instruction_snapshot_free(snapshot);
    tools[0].policy = COG_PROMPT_TOOL_DENY;
    CHECK(cog_runtime_settings_snapshot_new(&snapshot, &sources, &limits, &selection) == COG_ERROR_DENIED);
    CHECK(snapshot == NULL);
    sources.system_prompt_file = "prompts/link.md";
    CHECK(cog_runtime_settings_snapshot_new(&snapshot, &sources, &limits, &selection) == COG_ERROR_DENIED);
    CHECK(snapshot == NULL);
}

static void check_settings(const char *directory)
{
    cog_settings_profile_t profile = {0};
    CHECK(cog_settings_resolve_profile(directory, NULL, NULL, &profile) == COG_OK);
    CHECK(strcmp(profile.profile_name, "dev") == 0);
    CHECK(strcmp(profile.provider_name, "local") == 0 && strcmp(profile.api_name, "local") == 0);
    CHECK(strcmp(profile.contract, "openai.chat-completions") == 0);
    CHECK(strcmp(profile.base_url, "http://127.0.0.1:8080/v1") == 0);
    CHECK(strcmp(profile.credential_ref, "env:COG_FIXTURE_SECRET") == 0);
    CHECK(strcmp(profile.system_prompt_file, "prompts/operator.md") == 0);
    CHECK(strcmp(profile.model, "operator/v1") == 0);
    CHECK(profile.limits.max_context_bytes == 8192U && profile.limits.max_tool_rounds == 4U);
    CHECK(profile.limits.max_tool_ms == 1000U && profile.limits.max_tool_output_bytes == 4096U);
    CHECK(profile.limits.max_output_tokens == 111U && profile.limits.max_turn_ms == 5000U);
    CHECK(profile.limits.retries_set && profile.limits.max_retries == 0U);
    CHECK(profile.limits.max_retry_elapsed_ms == 250U);
    CHECK(profile.parallel_tool_calls_set && !profile.parallel_tool_calls);
    CHECK(cog_settings_resolve_profile(directory, "dev", "operator/v2", &profile) == COG_OK);
    CHECK(profile.limits.max_output_tokens == 222U && profile.limits.max_tool_ms == 0U);
    CHECK(strcmp(profile.model, "operator/v2") == 0 && !profile.parallel_tool_calls_set);
    CHECK(cog_settings_resolve_profile(directory, "future", NULL, &profile) == COG_ERROR_UNSUPPORTED);
    CHECK(strcmp(profile.model, "operator/v2") == 0);
    cog_settings_agent_t agent = {0};
    CHECK(cog_settings_resolve_agent(directory, "reviewer", NULL, NULL, &agent) == COG_OK);
    CHECK(strcmp(agent.instructions_file, "agents/reviewer.md") == 0);
    CHECK(strcmp(agent.profile.model, "operator/v1") == 0);
    CHECK(cog_settings_resolve_agent(directory, "reviewer", "future", NULL, &agent) == COG_ERROR_UNSUPPORTED);
    CHECK(strcmp(agent.profile.model, "operator/v1") == 0);
    CHECK(cog_settings_resolve_agent(directory, "missing", NULL, NULL, &agent) == COG_ERROR_NOT_FOUND);
    check_settings_snapshot(directory, &agent);
}

static cog_result_t settings_snapshot(cog_instruction_snapshot_t **out, const char *directory,
    const cog_settings_profile_t *profile, const cog_runtime_config_t *config, uint64_t id)
{
    const cog_runtime_settings_sources_t sources = {.directory = directory,
        .system_prompt_file = profile->system_prompt_file, .catalog_generation = id,
        .reader_limits = {1U, 256U, 4096U, 8192U, 1U, 8U, 16U, 1024U}};
    const cog_provider_prompt_template_t *format = config->provider.prompt_template;
    const cog_instruction_selection_t selection = {.snapshot_id = id,
        .workspace_root_id = "workspace", .scope = "", .model_id = profile->model,
        .provider_connection = profile->provider_name,
        .template_id = format->id, .template_revision = format->revision,
        .max_context_bytes = config->limits.max_context_bytes,
        .max_output_tokens = config->limits.max_output_tokens,
        .max_tool_rounds = config->limits.max_tool_rounds};
    return cog_runtime_settings_snapshot_new(out, &sources, &config->instruction_limits, &selection);
}

static cog_runtime_step_t step_runtime(cog_runtime_t *runtime)
{
    cog_runtime_step_t step;
    cog_result_t rc = cog_runtime_step(runtime, &step);
    CHECK(rc == COG_OK || rc == COG_ERROR_AGAIN);
    return step;
}

static void drain_runtime(cog_runtime_t **runtime)
{
    CHECK(cog_runtime_shutdown(*runtime) == COG_OK);
    bool done = false;
    for (size_t i = 0U; i < 10000U && !done; ++i)
        done = step_runtime(*runtime).done;
    CHECK(done);
    CHECK(cog_runtime_close(runtime, COG_OK) == COG_OK && *runtime == NULL);
}

static void check_paired_reload(const char *directory)
{
    cog_settings_profile_t old_profile, future_profile;
    CHECK(cog_settings_resolve_profile(directory, "dev", NULL, &old_profile) == COG_OK);
    external_provider_t old = {.expected_prompt = "Operator policy.", .hold_finish = true};
    external_provider_t next = {.expected_prompt = "Replacement policy."};
    const external_provider_config_t old_binding = {&old}, next_binding = {&next};
    const cog_model_t old_model = {.id = old_profile.model, .capabilities = COG_MODEL_CAPABILITY_STREAMING};
    const cog_model_table_t old_models = {&old_model, 1U};
    const cog_endpoint_t old_endpoint = {.name = old_profile.provider_name, .vtable = &provider_ops,
        .models = &old_models, .implementation_config = &old_binding, .generation = 1U};
    cog_provider_prompt_template_t format = cog_chat_completions_prompt_template;
    format.provider = &provider_ops;
    cog_runtime_config_t config = {.session_id = "settings-reload",
        .instruction_mode = COG_RUNTIME_INSTRUCTIONS_PINNED, .workspace_root_id = "workspace",
        .store = {.base_dir = directory, .require_owner = true},
        .session = {.max_nodes = 32U, .max_payload_bytes = 262144U, .max_tool_calls_per_message = 4U,
            .max_contexts = 4U, .max_context_bindings = 8U, .max_context_bytes = 65536U},
        .limits = {4096U, 4U, 1048576U, 65536U, 4096U, 16384U, 64U, 1U,
            128U, 4U, 10000U, 1000U, 0U, 1000U},
        .instruction_limits = {4U, 4U, 256U, 4096U, 1024U, 32768U, 8U, 8U, 4U, 4U},
        .provider = {.endpoint = &old_endpoint, .model_id = old_profile.model,
            .prompt_template = &format, .compiler_limits = {33U, 8U, 8U, 32U, 65536U, 262144U, 65536U}}};
    cog_instruction_snapshot_t *first = NULL, *replacement = NULL;
    CHECK(settings_snapshot(&first, directory, &old_profile, &config, 1U) == COG_OK);
    config.instructions = first;
    cog_runtime_t *runtime = NULL;
    CHECK(cog_runtime_new(&runtime, &config) == COG_OK);
    CHECK(cog_runtime_begin(runtime) == COG_OK);
    cog_runtime_view_t view;
    CHECK(cog_runtime_view(runtime, &view) == COG_OK && view.active_generation == 1U);
    CHECK(cog_runtime_ack(runtime, view.serial) == COG_OK);
    CHECK(cog_runtime_submit(runtime, "old turn", 8U, false) == COG_OK);
    bool partial = false;
    for (size_t i = 0U; i < 10000U && !partial; ++i) {
        CHECK(!step_runtime(runtime).done);
        cog_result_t rc = cog_runtime_view(runtime, &view);
        if (rc == COG_ERROR_AGAIN) continue;
        CHECK(rc == COG_OK);
        for (size_t j = 0U; j < view.item_count; ++j)
            partial |= view.items[j].role == COG_MESSAGE_ROLE_ASSISTANT && view.items[j].text_bytes == 8U;
        CHECK(cog_runtime_ack(runtime, view.serial) == COG_OK);
    }
    CHECK(partial && old.active && old.sends == 1U && strcmp(old.model, "operator/v1") == 0);

    cog_settings_t *editor = NULL;
    CHECK(cog_settings_open(&editor, directory, "reload-test") == COG_OK);
    CHECK(cog_settings_delete(editor, "profiles.future") == COG_OK);
    CHECK(cog_settings_delete(editor, "providers.future") == COG_OK);
    CHECK(cog_settings_delete(editor, "apis.future") == COG_OK);
    CHECK(cog_settings_set(editor, "agents.reviewer.preferred-profiles", "dev") == COG_OK);
    CHECK(cog_settings_set(editor, "profiles.dev.model", "replacement") == COG_OK);
    CHECK(cog_settings_set(editor, "profiles.dev.system-prompt", "absent") == COG_OK);
    CHECK(cog_settings_commit(editor) == COG_OK);
    CHECK(cog_settings_resolve_profile(directory, "dev", NULL, &future_profile) == COG_OK);
    CHECK(settings_snapshot(&replacement, directory, &future_profile, &config, 2U) == COG_ERROR_NOT_FOUND);
    CHECK(!replacement && old.active && next.connects == 0U);
    CHECK(cog_settings_set(editor, "profiles.dev.system-prompt", "replacement") == COG_OK);
    CHECK(cog_settings_commit(editor) == COG_OK);
    cog_settings_close(editor);
    CHECK(cog_settings_resolve_profile(directory, "dev", NULL, &future_profile) == COG_OK);
    CHECK(settings_snapshot(&replacement, directory, &future_profile, &config, 2U) == COG_OK);
    const cog_model_t next_model = {.id = future_profile.model, .capabilities = COG_MODEL_CAPABILITY_STREAMING};
    const cog_model_table_t next_models = {&next_model, 1U};
    const cog_endpoint_t next_endpoint = {.name = future_profile.provider_name, .vtable = &provider_ops,
        .models = &next_models, .implementation_config = &next_binding, .generation = 2U};
    cog_runtime_provider_config_t published = config.provider;
    published.endpoint = &next_endpoint;
    published.model_id = future_profile.model;
    CHECK(cog_runtime_reload(runtime, &published, first) == COG_ERROR_UNSUPPORTED);
    CHECK(old.active && next.connects == 0U);
    CHECK(cog_runtime_reload(runtime, &published, replacement) == COG_OK);
    CHECK(old.active && next.sends == 0U);
    old.hold_finish = false;
    bool paired = false;
    for (size_t i = 0U; i < 10000U && !paired; ++i) {
        CHECK(!step_runtime(runtime).done);
        cog_result_t rc = cog_runtime_view(runtime, &view);
        if (rc == COG_ERROR_AGAIN) continue;
        CHECK(rc == COG_OK);
        CHECK(view.active_generation == view.instruction_snapshot_id);
        paired = view.active_generation == 2U;
        CHECK(cog_runtime_ack(runtime, view.serial) == COG_OK);
    }
    CHECK(paired && !old.live && next.sends == 0U);
    CHECK(cog_runtime_submit(runtime, "new turn", 8U, false) == COG_OK);
    for (size_t i = 0U; i < 10000U && next.sends == 0U; ++i) {
        CHECK(!step_runtime(runtime).done);
        cog_result_t rc = cog_runtime_view(runtime, &view);
        if (rc == COG_OK) CHECK(cog_runtime_ack(runtime, view.serial) == COG_OK);
        else CHECK(rc == COG_ERROR_AGAIN);
    }
    CHECK(next.sends == 1U && strcmp(next.model, "operator/v2") == 0);
    bool idle = false;
    for (size_t i = 0U; i < 10000U && !idle; ++i) {
        const cog_runtime_step_t step = step_runtime(runtime);
        CHECK(!step.done);
        cog_result_t rc = cog_runtime_view(runtime, &view);
        if (rc == COG_OK) CHECK(cog_runtime_ack(runtime, view.serial) == COG_OK);
        else CHECK(rc == COG_ERROR_AGAIN);
        idle = step.input_ready && !next.active;
    }
    CHECK(idle);
    drain_runtime(&runtime);
    char prompt_path[4096];
    int bytes = snprintf(prompt_path, sizeof(prompt_path), "%s/%s", directory, future_profile.system_prompt_file);
    CHECK(bytes > 0 && (size_t)bytes < sizeof(prompt_path));
    CHECK(remove(prompt_path) == 0);
    config.mode = COG_RUNTIME_RESUME;
    config.instructions = NULL;
    config.provider = published;
    cog_result_t reopened = cog_runtime_new(&runtime, &config);
    if (reopened != COG_OK) fprintf(stderr, "settings resume returned %d\n", (int)reopened);
    CHECK(reopened == COG_OK);
    CHECK(cog_runtime_begin(runtime) == COG_OK);
    CHECK(cog_runtime_view(runtime, &view) == COG_OK);
    CHECK(view.active_generation == 2U && view.instruction_snapshot_id == 2U);
    CHECK(cog_runtime_ack(runtime, view.serial) == COG_OK);
    drain_runtime(&runtime);
    cog_instruction_snapshot_free(replacement);
    cog_instruction_snapshot_free(first);
}

int main(int argc, char **argv) {
    CHECK(argc == 2);
    check_settings(argv[1]);
    check_paired_reload(argv[1]);
    external_provider_t state = {0};
    const external_provider_config_t binding = {&state};
    static const cog_model_t model = {.id="external", .name="external", .capabilities=COG_MODEL_CAPABILITY_STREAMING};
    static const cog_model_table_t models = {&model, 1U};
    const cog_endpoint_t endpoint = {.name="external", .vtable=&provider_ops,
        .models=&models, .implementation_config=&binding, .generation=17U};
    cog_runtime_config_t c = {0};
    c.mode=COG_RUNTIME_NEW; c.instruction_mode=COG_RUNTIME_INSTRUCTIONS_DISABLED;
    c.session_id="installed-runtime"; c.store.backend=&cog_store_null_backend;
    c.session.max_nodes=32U; c.session.max_payload_bytes=262144U;
    c.session.max_tool_calls_per_message=4U;
    c.provider.endpoint=&endpoint; c.provider.model_id="external";
    c.limits=(cog_runtime_limits_t){.max_input_bytes=4096U,.max_queued_inputs=4U,
        .max_view_bytes=1048576U,.max_context_bytes=65536U,.max_tool_output_bytes=4096U,
        .max_instruction_bytes=65536U,.max_events=64U,.max_dispatch_per_step=1U,
        .max_output_tokens=128U,.max_tool_rounds=4U,.max_turn_ms=10000U,
        .max_tool_ms=1000U,.max_retry_elapsed_ms=1000U};
    cog_runtime_t *r=NULL;
    CHECK(cog_runtime_new(&r,&c)==COG_OK);
    CHECK(cog_runtime_begin(r)==COG_OK);
    bool submitted=false, seen=false, stopping=false, done=false;
    for(size_t i=0U;i<10000U && !done;i++) {
        cog_runtime_view_t view;
        cog_result_t rc=cog_runtime_view(r,&view);
        if(rc==COG_OK) {
            for(size_t j=0U;j<view.item_count;j++)
                if(view.items[j].role==COG_MESSAGE_ROLE_ASSISTANT && view.items[j].text_bytes==8U &&
                    memcmp(view.items[j].text,"embedded",8U)==0) seen=true;
            CHECK(cog_runtime_ack(r,view.serial)==COG_OK);
            if(!submitted) { CHECK(cog_runtime_submit(r,"hello",5U,false)==COG_OK); submitted=true; }
        } else CHECK(rc==COG_ERROR_AGAIN);
        if(seen && !stopping) { CHECK(cog_runtime_shutdown(r)==COG_OK); stopping=true; }
        cog_runtime_step_t step;
        rc=cog_runtime_step(r,&step);
        CHECK(rc==COG_OK || rc==COG_ERROR_AGAIN); done=step.done;
    }
    CHECK(done && submitted && seen && state.sends==1U);
    CHECK(cog_runtime_close(&r,COG_OK)==COG_OK && r==NULL && !state.live);
    return 0;
}
