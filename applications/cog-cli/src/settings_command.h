#ifndef COG_CLI_SETTINGS_COMMAND_H
#define COG_CLI_SETTINGS_COMMAND_H
#include <cog/settings.h>
#include <cog_cli/cli.h>
/** Committed standalone selection. Storage outlives the options which borrow it. */
typedef struct cog_cli_saved_selection {
    char directory[COG_SETTINGS_VALUE_CAPACITY];
    char agent_file[COG_SETTINGS_VALUE_CAPACITY];
    cog_settings_profile_t profile;
} cog_cli_saved_selection_t;
/** Resolve a committed named profile or agent without looking up secrets. */
cog_result_t cog_cli_load_selection(const char *profile, const char *agent,
    cog_cli_options_t *options, cog_cli_saved_selection_t *selection);
/** Run an offline settings subcommand. argv begins after the config prefix. */
int cog_cli_settings_command(int argc, char **argv);
#endif
