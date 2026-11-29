#ifndef COG_CLI_SETTINGS_COMMAND_H
#define COG_CLI_SETTINGS_COMMAND_H
#include <cog/settings.h>
#include <cog_cli/cli.h>
/** Resolve a committed profile without looking up secrets. Storage outlives options. */
cog_result_t cog_cli_load_profile(const char *name, cog_cli_options_t *options,
    cog_settings_profile_t *profile);
/** Run an offline settings subcommand. argv begins after the config prefix. */
int cog_cli_settings_command(int argc, char **argv);
#endif
