#ifndef COG_CLI_SETTINGS_COMMAND_H
#define COG_CLI_SETTINGS_COMMAND_H
#include <cog_cli/cli.h>
typedef struct cog_cli_saved_profile {
    char model[4096], url[4096], credential[4096], ca_bundle[4096];
} cog_cli_saved_profile_t;
/** Resolve a committed profile without looking up secrets. Storage outlives options. */
cog_result_t cog_cli_load_profile(const char *name, cog_cli_options_t *options,
                                  cog_cli_saved_profile_t *storage);
/** Run an offline settings subcommand. argv begins after the config prefix. */
int cog_cli_settings_command(int argc, char **argv);
#endif
