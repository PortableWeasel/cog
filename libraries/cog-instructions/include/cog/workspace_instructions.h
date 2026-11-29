#ifndef COG_WORKSPACE_INSTRUCTIONS_H
#define COG_WORKSPACE_INSTRUCTIONS_H
#include <cog/instructions.h>
#ifdef __cplusplus
extern "C" {
#endif

/** Host-selected startup discovery under selection.workspace_root_id.
 * Scan paths are relative to the authorized root. NULL disables the scan.
 * Missing scan directories are optional. Missing files after listing fail.
 * Include initial AGENTS.md from the root through selection.scope. */
typedef struct cog_workspace_instructions {
    const cog_instruction_source_config_t *reader;
    const char *agent_directory;
    const char *skill_directory;
    const cog_instruction_source_t *base_sources;
    size_t base_count;
    uint64_t catalog_generation;
} cog_workspace_instructions_t;

/** Synchronous constructor. All inputs are borrowed for the call except the
 * static tool descriptors retained by the snapshot. Returns reader, catalog
 * or snapshot errors and leaves *out NULL on failure. */
cog_result_t cog_workspace_instruction_snapshot_new(cog_instruction_snapshot_t **out,
    const cog_workspace_instructions_t *workspace, const cog_instruction_limits_t *limits,
    const cog_instruction_selection_t *selection);
#ifdef __cplusplus
}
#endif
#endif
