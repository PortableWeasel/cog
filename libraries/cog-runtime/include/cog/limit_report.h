/** @file limit_report.h @brief Effective limits of a resolved CLI profile. */
#ifndef COG_LIMIT_REPORT_H
#define COG_LIMIT_REPORT_H
#include <cog/model_catalog.h>
#include <cog/settings.h>
#ifdef __cplusplus
extern "C" {
#endif
/** @brief One value, in the unit named by its row. Unknown values are absent. */
typedef struct cog_limit_number { bool present; uint64_t value; } cog_limit_number_t;
typedef enum cog_limit_source {
    COG_LIMIT_BUILTIN, COG_LIMIT_CONFIG, COG_LIMIT_ENVIRONMENT, COG_LIMIT_DEFAULTS,
    COG_LIMIT_MODEL, COG_LIMIT_PROVIDER, COG_LIMIT_OFFERING, COG_LIMIT_PROFILE,
    COG_LIMIT_INVOCATION, COG_LIMIT_SERVED, COG_LIMIT_RUNTIME,
    COG_LIMIT_RELAY, COG_LIMIT_HOST, COG_LIMIT_SOURCE_COUNT
} cog_limit_source_t;
/** @brief Each row retains the requested policy, actual runtime budget and effective
 * ceiling including known served metadata. A missing source is NULL. Names and
 * units are static string constants. Inputs use the same unit as the row. */
typedef struct cog_limit_row {
    const char *key, *unit, *requested_source, *source;
    cog_limit_number_t requested, runtime, effective, inputs[COG_LIMIT_SOURCE_COUNT];
} cog_limit_row_t;
typedef struct cog_limit_report { size_t count; cog_limit_row_t rows[20]; } cog_limit_report_t;
/** @brief Operator-supplied bounds on the selected external route. Zero means unknown. */
typedef struct cog_limit_relay { uint64_t request_bytes, timeout_ms; } cog_limit_relay_t;
/** @brief Name a provenance column (NULL if source is out of range). */
const char *cog_limit_source_name(cog_limit_source_t source);
/** @brief Resolve the numeric limits used by the saved-profile CLI.
 * Pass the paired outputs of cog_settings_resolve_profile_limits, optional
 * invocation policy, optional CLI config-file path, and optional fresh catalog
 * data for that exact service ID. CLI limit environment variables and the process HTTP body ceiling
 * COG_MAX_REQUEST_BYTES are honored.
 * Pass relay bounds only for the route serving this selection.
 * provider-request-bytes and tool-argument-bytes measure payload limits after
 * accounting for their trailing NUL. transport-request-bytes covers the entire
 * saved root transport reservation, including method, URL and request headers.
 * DNS/connect and response-stall timeouts have distinct scopes. These values do
 * not estimate remaining room in a particular prompt or running turn.
 * The output remains unchanged on failure. */
cog_result_t cog_limit_report_build(const cog_settings_profile_t *profile,
    const cog_settings_limit_layers_t *layers, const cog_settings_limits_t *invocation,
    const char *config_path, const cog_model_catalog_limits_t *served,
    const cog_limit_relay_t *relay, cog_limit_report_t *out);
#ifdef __cplusplus
}
#endif
#endif
