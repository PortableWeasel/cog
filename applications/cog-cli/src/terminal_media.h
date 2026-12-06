/** @file terminal_media.h @brief Standalone terminal media composition. */
#ifndef COG_CLI_TERMINAL_MEDIA_H
#define COG_CLI_TERMINAL_MEDIA_H
#include <cog_cli/cli.h>
cog_result_t cli_terminal_media_command(cog_cli_app_t *app, const char *line, bool *handled);
bool cli_terminal_has_media_draft(const cog_cli_app_t *app);
cog_result_t cli_terminal_media_submit(cog_cli_app_t *app, const char *text, size_t bytes);
cog_result_t cli_terminal_media_print(cog_cli_app_t *app, const cog_session_node_t *node, bool include_text);
#endif
