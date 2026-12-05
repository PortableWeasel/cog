#ifndef COG_SETTINGS_V1_PRIVATE_H
#define COG_SETTINGS_V1_PRIVATE_H

#include <cog/settings.h>
#include <stdio.h>

enum { KEY_CAP = 512, VALUE_CAP = COG_SETTINGS_VALUE_CAPACITY, CHILD_CAP = 512 };

enum settings_value_kind { SET_OBJECT, SET_TEXT, SET_UINT, SET_ID, SET_ARRAY };

struct settings_field {
    const char *pattern;
    enum settings_value_kind kind;
    bool required;
    const char *reference;
};

#define EXECUTION_LIMITS(X) \
    X("max-output-tokens", max_output_tokens, false, false, UINT32_MAX) \
    X("max-tool-rounds", max_tool_rounds, false, false, UINT32_MAX) \
    X("max-turn-ms", max_turn_ms, false, false, UINT32_MAX) \
    X("max-tool-ms", max_tool_ms, false, false, UINT32_MAX) \
    X("max-tool-output-bytes", max_tool_output_bytes, true, false, SIZE_MAX - 512U) \
    X("max-context-bytes", max_context_bytes, true, false, (SIZE_MAX - 65536U) / 32U) \
    X("max-retries", max_retries, false, true, UINT32_MAX) \
    X("max-retry-elapsed-ms", max_retry_elapsed_ms, false, false, UINT32_MAX)

bool cog_settings_v1_id(const char *s, size_t length);
bool cog_settings_v1_tree(const cog_config_txn_t *txn);
const struct settings_field *cog_settings_v1_field(const char *path);
const char *cog_settings_v1_match(const char *pattern, const char *path);
cog_result_t cog_settings_v1_stage_value(cog_config_txn_t *txn, const char *path, const char *value);
cog_result_t cog_settings_v1_load(int directory, cog_config_txn_t *txn, char invalid[KEY_CAP]);
cog_result_t cog_settings_v1_write(FILE *file, const cog_config_txn_t *txn);
cog_result_t cog_settings_v1_validate(const cog_config_txn_t *txn, char invalid[KEY_CAP]);
cog_result_t cog_settings_v1_quote(FILE *file, const char *path, const char *value);
cog_result_t cog_settings_v1_unquote(const char *input, char output[VALUE_CAP]);
cog_result_t cog_settings_v1_list(const cog_config_txn_t *txn, const char *path,
    cog_settings_visit_fn visit, void *user);
cog_result_t cog_settings_v1_model(const cog_config_txn_t *txn, const char *provider, const char *model,
    cog_settings_profile_t *out, cog_settings_limit_layers_t *layers);
cog_result_t cog_settings_v1_number(const char *value, uintmax_t minimum, uintmax_t maximum,
    uintmax_t *out);
bool cog_settings_v1_relative_path(const char *path);

#endif
