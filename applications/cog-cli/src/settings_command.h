#ifndef COG_CLI_SETTINGS_COMMAND_H
#define COG_CLI_SETTINGS_COMMAND_H
#include "child_profile.h"
#include <cog/settings.h>
#include <cog/model_catalog.h>
#include <cog_cli/cli.h>
/** Committed standalone selection. Storage outlives the options which borrow it. */
typedef struct cog_cli_saved_selection {
    char directory[COG_SETTINGS_VALUE_CAPACITY];
    char agent_file[COG_SETTINGS_VALUE_CAPACITY];
    bool explicit_profile_model;
    uint64_t session_revision;
    bool replace_session;
    cog_settings_selection_keys_t keys;
    cog_settings_profile_t profile;
} cog_cli_saved_selection_t;
/** Resolve a committed named profile or agent without looking up secrets. */
cog_result_t cog_cli_load_selection(const char *profile, const char *agent,
    cog_cli_options_t *options, cog_cli_saved_selection_t *selection);
cog_result_t cog_cli_load_overrides(const char *name, const char *agent, const cog_settings_overrides_t *overrides,
    cog_cli_options_t *options, cog_cli_saved_selection_t *selection);
/** Load v1 defaults, optionally resolving its default profile. Legacy stores
 * and an absent committed file leave previously supplied options unchanged. */
cog_result_t cog_cli_load_defaults(cog_cli_options_t *options, cog_cli_saved_selection_t *selection,
    bool select_profile);
/** Pin a named child connection, credential, trust path and restricted instructions at grant. */
cog_result_t cog_cli_load_child_profile(const char *name, uint64_t generation,
    const cog_cli_configuration_t *parent, const cog_cli_child_profile_t *ceiling,
    const cog_instruction_snapshot_t *inherited, cog_cli_configuration_t **out,
    cog_instruction_snapshot_t **instructions, char *ca, size_t capacity);
/** Fetch a committed connection's catalog. NULL selection prints all model IDs. */
cog_result_t cog_cli_fetch_catalog(const char *directory, const cog_settings_profile_t *connection,
    const char *selected, cog_model_catalog_limits_t *limits, uint32_t *modalities);
cog_result_t cog_cli_limits_command(const char *directory, int argc, char **argv);
/** Run a settings subcommand. argv begins after the config prefix. */
int cog_cli_settings_command(int argc, char **argv);
#endif
