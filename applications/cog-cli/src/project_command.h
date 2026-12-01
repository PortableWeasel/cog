#ifndef COG_CLI_PROJECT_COMMAND_H
#define COG_CLI_PROJECT_COMMAND_H

#include "host_options.h"
#include <cog/project.h>

typedef struct cog_cli_project_launch {
    cog_project_t *project;
    cog_project_info_t info;
    cog_project_session_t binding;
} cog_cli_project_launch_t;

/* Select a project before applying saved profile defaults. The records stay
 * alive until the host finishes with the options and their borrowed strings. */
cog_result_t cog_cli_project_select(cog_cli_project_launch_t *launch, cog_cli_host_options_t *host);
cog_result_t cog_cli_project_enter(cog_cli_project_launch_t *launch, cog_cli_host_options_t *host,
                                   cog_cli_options_t *options);
int cog_cli_project_command(int argc, char **argv);
#endif
