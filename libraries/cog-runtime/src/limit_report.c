/** @file limit_report.c @brief Numeric policy and capacity provenance for a saved CLI launch. */
#include "cli_capacity.h"
#include "cli_process_limit.h"
#include "options_internal.h"
#include <stdlib.h>
#include <string.h>

typedef struct policy_field {
    uint32_t bit;
    size_t offset;
    const char *unit;
} policy_field_t;
#define POLICY(bit, member, unit) {COG_CLI_OPT_##bit, offsetof(cog_settings_limits_t, member), unit}
static const policy_field_t policies[] = {
    POLICY(OUTPUT_TOKENS, max_output_tokens, "tokens"), POLICY(TOOL_ROUNDS, max_tool_rounds, "rounds"),
    POLICY(TURN_MS, max_turn_ms, "ms"), POLICY(TOOL_MS, max_tool_ms, "ms"),
    POLICY(TOOL_OUTPUT, max_tool_output_bytes, "bytes"), POLICY(CONTEXT, max_context_bytes, "bytes"),
    POLICY(RETRIES, max_retries, "retries"), POLICY(RETRY_MS, max_retry_elapsed_ms, "ms")
};
#undef POLICY

const char *cog_limit_source_name(cog_limit_source_t source)
{
    static const char *const names[COG_LIMIT_SOURCE_COUNT] = {
        "builtin", "config", "environment", "defaults", "model", "provider", "offering",
        "profile", "invocation", "served", "runtime", "relay", "host"
    };
    return (unsigned)source < COG_LIMIT_SOURCE_COUNT ? names[source] : NULL;
}

static const cli_field_t *cli_field(uint32_t bit)
{
    for (size_t i = 0; i < cog_cli_field_count; ++i)
        if (cog_cli_fields[i].bit == bit) return &cog_cli_fields[i];
    return NULL;
}

static uint64_t read_number(const void *record, size_t offset, cli_field_kind_t kind)
{
    const char *address = (const char *)record + offset;
    if (kind == CLI_SIZE) {
        size_t value;
        memcpy(&value, address, sizeof(value));
        return value;
    }
    uint32_t value;
    memcpy(&value, address, sizeof(value));
    return value;
}

cog_result_t cli_report_limit_option(const char *flag, const char *value, cog_settings_limits_t *out)
{
    for (size_t i = 0; i < sizeof(policies)/sizeof(*policies); ++i) {
        const policy_field_t *p = &policies[i];
        const cli_field_t *f = cli_field(p->bit);
        if (!f || strcmp(f->flag, flag)) continue;
        cog_cli_options_t option = {0};
        cog_result_t rc = cog_cli_field_set(&option, f, value);
        if (rc != COG_OK) return rc;
        memcpy((char *)out + p->offset, (const char *)&option + f->offset,
               f->kind == CLI_SIZE ? sizeof(size_t) : sizeof(uint32_t));
        if (f->zero) out->retries_set = true;
        return COG_OK;
    }
    return COG_ERROR_INVALID_ARG;
}

static cog_limit_number_t number(uint64_t value)
{
    return (cog_limit_number_t){true, value};
}

static cog_limit_number_t capacity(uint64_t value)
{
    return (cog_limit_number_t){value != 0U, value};
}

static cog_limit_number_t policy_input(const cog_settings_limits_t *limits,
    const policy_field_t *p, const cli_field_t *f)
{
    if (!limits) return capacity(0);
    uint64_t value = read_number(limits, p->offset, f->kind);
    return f->zero && limits->retries_set ? number(value) : capacity(value);
}

static cog_limit_row_t *add_row(cog_limit_report_t *report, const char *key, const char *unit)
{
    cog_limit_row_t *row = &report->rows[report->count++];
    row->key = key;
    row->unit = unit;
    return row;
}

static cog_result_t policy_row(cog_limit_row_t *row, const policy_field_t *p,
    const cli_field_t *f, const cog_cli_options_t *builtin, const cog_cli_options_t *file,
    uint32_t file_mask, bool versioned, const cog_settings_limit_layers_t *layers,
    const cog_settings_limits_t *invocation)
{
    const cog_settings_limits_t *saved_layers[] = {&layers->defaults, &layers->provider,
        &layers->offering, &layers->profile};
    const cog_limit_source_t origins[] = {COG_LIMIT_DEFAULTS, COG_LIMIT_PROVIDER,
        COG_LIMIT_OFFERING, COG_LIMIT_PROFILE};
    cog_limit_source_t saved = COG_LIMIT_BUILTIN;
    for (size_t i = 0; i < sizeof(origins)/sizeof(*origins); ++i) {
        cog_limit_number_t input = policy_input(saved_layers[i], p, f);
        row->inputs[origins[i]] = input;
        if (input.present) saved = origins[i];
    }
    row->inputs[COG_LIMIT_BUILTIN] = number(read_number(builtin, f->offset, f->kind));
    row->inputs[COG_LIMIT_INVOCATION] = policy_input(invocation, p, f);
    bool has_file = (file_mask & f->bit) != 0U;
    if (has_file) row->inputs[COG_LIMIT_CONFIG] = number(read_number(file, f->offset, f->kind));
    const char *env = getenv(f->environment);
    cog_limit_source_t source = cli_limit_precedence(row->inputs[COG_LIMIT_INVOCATION].present,
        saved != COG_LIMIT_BUILTIN, versioned, env != NULL, has_file);
    if (env) {
        cog_cli_options_t options = {0};
        cog_result_t rc = cog_cli_field_set(&options, f, env);
        if (rc == COG_OK) row->inputs[COG_LIMIT_ENVIRONMENT] =
            number(read_number(&options, f->offset, f->kind));
        else if (source == COG_LIMIT_ENVIRONMENT) return rc;
    }
    if (source == COG_LIMIT_PROFILE) source = saved;
    row->source = row->requested_source = cog_limit_source_name(source);
    row->runtime = row->effective = row->requested = row->inputs[source];
    return COG_OK;
}

static void constrain(cog_limit_row_t *row, cog_limit_number_t ceiling, const char *source)
{
    if (ceiling.present && (!row->effective.present || ceiling.value < row->effective.value)) {
        row->effective = ceiling;
        row->source = source;
    }
}

static cog_limit_row_t *model_row(cog_limit_report_t *report, const char *key,
    uint64_t model, uint64_t offering, uint64_t served)
{
    cog_limit_row_t *row = add_row(report, key, "tokens");
    row->inputs[COG_LIMIT_MODEL] = capacity(model);
    row->inputs[COG_LIMIT_OFFERING] = capacity(offering);
    row->inputs[COG_LIMIT_SERVED] = capacity(served);
    cog_limit_source_t configured = offering ? COG_LIMIT_OFFERING : COG_LIMIT_MODEL;
    row->runtime = row->effective = row->inputs[configured];
    if (row->runtime.present) row->source = cog_limit_source_name(configured);
    constrain(row, row->inputs[COG_LIMIT_SERVED], "served");
    return row;
}

static cog_limit_row_t *ceiling_row(cog_limit_report_t *report, const char *key, const char *unit,
    cog_limit_source_t source, uint64_t ceiling)
{
    cog_limit_row_t *row = add_row(report, key, unit);
    row->inputs[source] = row->effective = source == COG_LIMIT_RUNTIME ? number(ceiling) : capacity(ceiling);
    if (source == COG_LIMIT_RUNTIME) row->runtime = row->effective;
    if (row->effective.present) row->source = cog_limit_source_name(source);
    return row;
}

cog_result_t cog_limit_report_build(const cog_settings_profile_t *profile,
    const cog_settings_limit_layers_t *layers, const cog_settings_limits_t *invocation,
    const char *config_path, const cog_model_catalog_limits_t *served,
    const cog_limit_relay_t *relay, cog_limit_report_t *out)
{
    if (!profile || !layers || !out) return COG_ERROR_NULL_PTR;
    cog_limit_report_t report = {0};
    cog_cli_options_t builtin, file = {0};
    cog_cli_options_defaults(&builtin);
    uint32_t file_mask = 0;
    cog_result_t rc = cli_configuration_file_numbers(config_path, &file, &file_mask);
    if (rc != COG_OK) return rc;
    uint64_t bytes = 0;
    cog_limit_row_t *output = NULL, *turn = NULL, *tool = NULL, *retry = NULL;
    for (size_t i = 0; i < sizeof(policies)/sizeof(*policies); ++i) {
        const policy_field_t *p = &policies[i];
        const cli_field_t *f = cli_field(p->bit);
        if (!f) return COG_ERROR_INVALID_STATE;
        cog_limit_row_t *row = add_row(&report, f->flag + 2, p->unit);
        rc = policy_row(row, p, f, &builtin, &file, file_mask, profile->schema_version != 0U,
                        layers, invocation);
        if (rc != COG_OK) return rc;
        if (p->bit == COG_CLI_OPT_TURN_MS) turn = row;
        if (p->bit == COG_CLI_OPT_TOOL_MS) tool = row;
        if (p->bit == COG_CLI_OPT_RETRY_MS) retry = row;
        if (p->bit == COG_CLI_OPT_TOOL_OUTPUT && row->effective.value > SIZE_MAX - 512U)
            return COG_ERROR_LIMIT;
        if (p->bit == COG_CLI_OPT_CONTEXT) bytes = row->effective.value;
        if (p->bit == COG_CLI_OPT_OUTPUT_TOKENS) output = row;
    }
    if (bytes > (SIZE_MAX - 65536U)/32U || !output) return COG_ERROR_LIMIT;
    if (!turn || !tool || !retry) return COG_ERROR_INVALID_STATE;
    /* A turn deadline covers tools and retry backoff. The remaining turn
       time at actual dispatch can be shorter than these profile ceilings. */
    constrain(tool, turn->effective, "turn-deadline");
    constrain(retry, turn->effective, "turn-deadline");
    model_row(&report, "context-window-tokens", layers->model_context_tokens,
              layers->offering_context_tokens, served ? served->context_tokens : 0U);
    model_row(&report, "model-output-ceiling-tokens", layers->model_output_tokens,
              layers->offering_output_tokens, served ? served->output_tokens : 0U);
    if (profile->schema_version) {
        output->inputs[COG_LIMIT_MODEL] = capacity(layers->model_output_tokens);
        output->inputs[COG_LIMIT_OFFERING] = capacity(layers->offering_output_tokens);
    }
    constrain(output, capacity(profile->max_model_output_tokens),
              layers->offering_output_tokens ? "offering" : "model");
    /* Startup also bounds a request by the configured total window, even if
       the endpoint has never advertised an independent generation ceiling. */
    constrain(output, capacity(profile->context_window_tokens),
              layers->offering_context_tokens ? "offering-context-window" : "model-context-window");
    output->runtime = output->effective;
    output->inputs[COG_LIMIT_SERVED] = capacity(served ? served->output_tokens : 0U);
    constrain(output, output->inputs[COG_LIMIT_SERVED], "served");
    constrain(output, capacity(served ? served->context_tokens : 0U), "served-context-window");
    cog_limit_row_t *provider = ceiling_row(&report, "provider-request-bytes", "bytes",
                                            COG_LIMIT_RUNTIME, cli_provider_request_bytes((size_t)bytes) - 1U);
    size_t body_limit = 0;
    rc = cli_process_request_body_limit(&body_limit);
    if (rc != COG_OK) return rc;
    provider->inputs[COG_LIMIT_HOST] = capacity(body_limit);
    constrain(provider, provider->inputs[COG_LIMIT_HOST], "host");
    provider->runtime = provider->effective;
    ceiling_row(&report, "host-max-request-bytes", "bytes", COG_LIMIT_HOST, body_limit);
    provider->inputs[COG_LIMIT_RELAY] = capacity(relay ? relay->request_bytes : 0U);
    constrain(provider, provider->inputs[COG_LIMIT_RELAY], "relay");
    ceiling_row(&report, "transport-request-bytes", "bytes", COG_LIMIT_RUNTIME, cli_transport_request_bytes((size_t)bytes));
    ceiling_row(&report, "relay-max-request-bytes", "bytes", COG_LIMIT_RELAY,
                relay ? relay->request_bytes : 0U);
    ceiling_row(&report, "relay-timeout-ms", "ms", COG_LIMIT_RELAY, relay ? relay->timeout_ms : 0U);
    ceiling_row(&report, "provider-frame-bytes", "bytes", COG_LIMIT_RUNTIME, bytes - 1U);
    ceiling_row(&report, "session-node-limit", "nodes", COG_LIMIT_RUNTIME, CLI_NODES);
    ceiling_row(&report, "tool-argument-bytes", "bytes", COG_LIMIT_RUNTIME, CLI_ARGUMENT_BYTES - 1U);
    ceiling_row(&report, "transport-connect-timeout-ms", "ms", COG_LIMIT_RUNTIME, COG_NET_DEFAULT_CONNECT_MS);
    ceiling_row(&report, "transport-stall-timeout-ms", "ms", COG_LIMIT_RUNTIME, COG_NET_DEFAULT_STALL_MS);
    *out = report;
    return COG_OK;
}
