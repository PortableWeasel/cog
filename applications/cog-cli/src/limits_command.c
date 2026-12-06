/** @file limits_command.c @brief Read-only JSON report of the saved CLI profile's numeric limits. */
#include "settings_command.h"
#include "../../../libraries/cog-runtime/src/options_internal.h"
#include "cli_prefix.h"
#include <yyjson.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static const char *discovery_status(bool offline, cog_result_t rc)
{
    if (offline) return "offline";
    switch (rc) {
    case COG_OK: return "live";
    case COG_ERROR_NOT_FOUND: return "not-found";
    case COG_ERROR_PROTOCOL: return "malformed";
    case COG_ERROR_DENIED: return "denied";
    case COG_ERROR_TIMEOUT: return "timeout";
    case COG_ERROR_UNSUPPORTED: return "unsupported";
    case COG_ERROR_LIMIT: return "limit";
    default: return "unavailable";
    }
}

static bool json_number(yyjson_mut_doc *doc, yyjson_mut_val *obj, const char *key,
    cog_limit_number_t value)
{
    return value.present ? yyjson_mut_obj_add_uint(doc, obj, key, value.value)
                         : yyjson_mut_obj_add_null(doc, obj, key);
}

static bool json_str(yyjson_mut_doc *doc, yyjson_mut_val *obj, const char *key, const char *value)
{
    return value ? yyjson_mut_obj_add_str(doc, obj, key, value) : yyjson_mut_obj_add_null(doc, obj, key);
}

static bool json_modalities(yyjson_mut_doc *doc, yyjson_mut_val *object, uint32_t flags, bool output)
{
    const char *key = output ? "output_modalities" : "input_modalities";
    if (!(flags & (output ? COG_MODEL_OUTPUT_KNOWN : COG_MODEL_INPUT_KNOWN)))
        return yyjson_mut_obj_add_null(doc, object, key);
    yyjson_mut_val *array = yyjson_mut_obj_add_arr(doc, object, key);
    if (!array) return false;
    static const char *const names[] = {"text", "image", "audio", "video"};
    for (size_t i = 0; i < sizeof(names)/sizeof(names[0]); ++i)
        if ((flags & cog_model_modality_capability(names[i], strlen(names[i]), output)) &&
            !yyjson_mut_arr_add_str(doc, array, names[i])) return false;
    return true;
}

static bool json_row(yyjson_mut_doc *doc, yyjson_mut_val *limits, const cog_limit_row_t *r)
{
    yyjson_mut_val *row = yyjson_mut_obj_add_obj(doc, limits, r->key);
    if (!row || !json_str(doc, row, "unit", r->unit) || !json_number(doc, row, "requested", r->requested) ||
        !json_str(doc, row, "requested_source", r->requested_source) || !json_number(doc, row, "runtime", r->runtime) ||
        !json_number(doc, row, "effective", r->effective) || !json_str(doc, row, "source", r->source))
        return false;
    yyjson_mut_val *inputs = yyjson_mut_obj_add_obj(doc, row, "inputs");
    if (!inputs) return false;
    for (int i = 0; i < COG_LIMIT_SOURCE_COUNT; ++i)
        if (!json_number(doc, inputs, cog_limit_source_name((cog_limit_source_t)i), r->inputs[i])) return false;
    return true;
}

static cog_result_t print_report(const cog_settings_profile_t *profile, const char *model,
    const cog_limit_report_t *report, const cog_model_catalog_limits_t *served, uint32_t modalities, const char *status)
{
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return COG_ERROR_NOMEM;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    const char *tools = NULL;
    if (profile->schema_version) {
        if (profile->tool_calls == COG_SETTINGS_TOOL_CALLS_NONE) tools = "none";
        if (profile->tool_calls == COG_SETTINGS_TOOL_CALLS_SINGLE) tools = "single";
        if (profile->tool_calls == COG_SETTINGS_TOOL_CALLS_PARALLEL) tools = "parallel";
    } else if (profile->parallel_tool_calls_set) {
        tools = profile->parallel_tool_calls ? "parallel" : "single";
    }
    bool ok = root && yyjson_mut_obj_add_uint(doc, root, "version", 1U) &&
        json_str(doc, root, "profile", profile->profile_name) && json_str(doc, root, "provider", profile->provider_name) &&
        json_str(doc, root, "model", model) && json_str(doc, root, "service_id", profile->model) &&
        json_str(doc, root, "tool_calls", tools) &&
        json_modalities(doc, root, profile->model_modalities, false) && json_modalities(doc, root, profile->model_modalities, true);
    yyjson_mut_val *discovery = yyjson_mut_obj_add_obj(doc, root, "discovery");
    time_t now = time(NULL);
    bool live = !strcmp(status, "live");
    ok = ok && discovery && json_modalities(doc, discovery, modalities, false) &&
        json_modalities(doc, discovery, modalities, true) && json_str(doc, discovery, "status", status) &&
        json_str(doc, discovery, "freshness", live ? "live" : "unknown") &&
        json_number(doc, discovery, "observed_at", (cog_limit_number_t){live && now >= 0, (uint64_t)now}) &&
        json_number(doc, discovery, "context_window_tokens",
                    (cog_limit_number_t){served->context_tokens != 0U, served->context_tokens}) &&
        json_number(doc, discovery, "max_output_tokens",
                    (cog_limit_number_t){served->output_tokens != 0U, served->output_tokens});
    yyjson_mut_val *limits = yyjson_mut_obj_add_obj(doc, root, "limits");
    ok = ok && limits;
    for (size_t i = 0; i < report->count && ok; ++i) ok = json_row(doc, limits, &report->rows[i]);
    char *json = ok ? yyjson_mut_write(doc, 0, NULL) : NULL;
    cog_result_t rc = !json ? COG_ERROR_NOMEM :
        puts(json) < 0 || fflush(stdout) ? COG_ERROR_IO : COG_OK;
    free(json);
    yyjson_mut_doc_free(doc);
    return rc;
}

static cog_result_t relay_number(const char *value, uint64_t *out)
{
    uint64_t n = 0;
    for (const char *p = value; *p; ++p) {
        if (*p < '0' || *p > '9') return COG_ERROR_INVALID_ARG;
        unsigned digit = (unsigned)(*p - '0');
        if (n > (UINT64_MAX - digit)/10U) return COG_ERROR_LIMIT;
        n = n * 10U + digit;
    }
    if (!n) return COG_ERROR_INVALID_ARG;
    *out = n;
    return COG_OK;
}

cog_result_t cog_cli_limits_command(const char *directory, int argc, char **argv)
{
    cog_settings_limits_t invocation = {0};
    cog_limit_relay_t relay = {0};
    bool offline = false;
    const char *name = NULL, *model = NULL, *config = NULL;
    for (int i = 0; i < argc; ++i) {
        const char *flag = argv[i];
        if (!strcmp(flag, "--offline")) { offline = true; continue; }
        if (++i == argc) return COG_ERROR_INVALID_ARG;
        const char *value = argv[i];
        cog_result_t rc = COG_OK;
        if (!strcmp(flag, "--profile")) name = value;
        else if (!strcmp(flag, "--model") || !strcmp(flag, "-m")) model = value;
        else if (!strcmp(flag, "--config")) config = value;
        else if (!strcmp(flag, "--relay-max-request-bytes")) rc = relay_number(value, &relay.request_bytes);
        else if (!strcmp(flag, "--relay-timeout-ms")) rc = relay_number(value, &relay.timeout_ms);
        else rc = cli_report_limit_option(flag, value, &invocation);
        if (rc != COG_OK) return rc;
    }
    cog_settings_profile_t profile;
    cog_settings_limit_layers_t layers;
    cog_result_t rc = cog_settings_resolve_profile_limits(directory, name, model, &profile, &layers);
    if (rc != COG_OK) return rc;
    cog_model_catalog_limits_t served = {0};
    uint32_t modalities = 0U;
    cog_result_t lookup = offline ? COG_ERROR_UNAVAILABLE :
        cog_cli_fetch_catalog(directory, &profile, profile.model, &served, &modalities);
    if (lookup == COG_ERROR_NOMEM) return lookup;
    if (lookup != COG_OK) served = (cog_model_catalog_limits_t){0};
    cog_limit_report_t report;
    rc = cog_limit_report_build(&profile, &layers, &invocation, config,
        lookup == COG_OK ? &served : NULL, &relay, &report);
    if (rc != COG_OK) return rc;
    return print_report(&profile, layers.model, &report, &served, modalities, discovery_status(offline, lookup));
}
