/** @file compaction.h @brief Runtime request projection and async summary generation. */
#ifndef COG_RUNTIME_COMPACTION_H
#define COG_RUNTIME_COMPACTION_H
#include <cog/session_summary.h>
#include <cog/provider.h>
#include <cog/turn_diagnostic.h>
#include "cli_capacity.h"
typedef enum cli_summary_state { CLI_SUMMARY_NONE, CLI_SUMMARY_RUNNING, CLI_SUMMARY_COMPLETED, CLI_SUMMARY_FAILED } cli_summary_state_t;
typedef struct cli_compaction {
    cli_summary_state_t state;
    cog_result_t error;
    uint64_t attempt;
    cog_session_summary_t used, pending;
    const cog_session_node_t *nodes[CLI_NODES]; /* Selected root-to-tip projection. */
    char text[COG_SUMMARY_TEXT_BYTES + COG_SUMMARY_REFERENCE_BYTES + 1U];
    char references[COG_SUMMARY_REFERENCE_BYTES + 1U];
    size_t length;
    bool eligible[CLI_NODES];
    uint64_t sequence;
    bool active, retried, force, reset;
} cli_compaction_t;
static inline cog_turn_compaction_t cli_compaction_event(const cli_compaction_t *c)
{
    return (cog_turn_compaction_t){(cog_turn_compaction_state_t)c->state, c->error, c->attempt,
        c->pending.summary_id, c->pending.first_node_id, c->pending.last_node_id, c->pending.message_count};
}
struct cog_cli_app;
bool cli_chat_compactable(const struct cog_cli_app *app);
void cli_summary_reserve(cog_session_config_t *config);
cog_result_t cli_summary_project(struct cog_cli_app *app, const cog_session_node_t *tip,
    size_t *count, bool minimal, cog_session_summary_t *previous, bool *can_fold);
cog_result_t cli_summary_for_check(struct cog_cli_app *app, const cog_session_node_t *tip, size_t *count, bool minimal);
cog_result_t cli_summary_page_nodes(struct cog_cli_app *app, uint64_t *ids, size_t capacity, size_t *count);
cog_result_t cli_page_idle_history(struct cog_cli_app *app);
bool cli_summary_records_pressure(const cog_session_snapshot_t *snapshot);
bool cli_summary_storage_pressure(struct cog_cli_app *app);
cog_result_t cli_summary_send(struct cog_cli_app *app, bool reset);
#endif
