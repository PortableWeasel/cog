#ifndef COG_CLI_SESSION_CONFIG_H
#define COG_CLI_SESSION_CONFIG_H
#include "settings_command.h"
#include <cog/project.h>

enum { SESSION_SELECTION_BYTES = 2048 };
typedef struct cli_session_selection {
    char preset[65], provider[65], model[65], prompt[65];
    char agents[16 * 68 + 2]; /* compact JSON array of validated definition keys */
    uint64_t revision;
} cli_session_selection_t;
cog_result_t cli_selection_parse(const char *json, size_t bytes, cli_session_selection_t *selection, bool complete);
cog_result_t cli_selection_json(const cli_session_selection_t *selection, char *json, size_t capacity);
cog_result_t cli_selection_from_profile(cli_session_selection_t *selection, const cog_cli_saved_selection_t *saved);
cog_result_t cli_selection_load(const cli_session_selection_t *selection, cog_cli_options_t *options, cog_cli_saved_selection_t *saved);
cog_result_t cli_selection_read(int dir, cog_project_t *project, const char *id, cli_session_selection_t *selection);
typedef struct cli_selection_guard {
    cog_project_t *project;
    const cog_project_session_t *binding;
    cli_session_selection_t expected;
} cli_selection_guard_t;
cog_result_t cli_selection_check_guard(void *context);
cog_result_t cli_selection_stage(int dir, const cli_session_selection_t *s, const cog_instruction_snapshot_t *snapshot, bool deferred);
cog_result_t cli_selection_deferred(cog_project_t *project, const char *store, uint64_t revision,
                                    const cog_runtime_config_t *config, cog_instruction_snapshot_t **snapshot);
int cli_selection_dir(const char *store);
cog_result_t cli_selection_listen(int dir, int *listener);
typedef cog_result_t (*cli_selection_apply_fn)(void *, const cli_session_selection_t *);
void cli_selection_serve(int dir, int listener, int *peer, uint64_t incarnation, cli_session_selection_t *active,
                         cli_selection_apply_fn apply, void *context);
cog_result_t cli_selection_save(int dir, const cli_session_selection_t *selection);
int cog_cli_session_config(int argc, char **argv);
#endif
