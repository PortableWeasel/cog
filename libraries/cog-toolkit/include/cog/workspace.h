/**
 * @file workspace.h
 * @brief Bounded workspace and process tool composition for a coding client.
 *
 * Threading: one workspace and its execution handles have one owner thread.
 * Constructors own root directory descriptors and configured storage; no global
 * cwd changes. All paths are relative to the opened root. Reject absolute paths,
 * .., embedded NUL and symlinks in every component; descriptor-relative no-follow
 * traversal prevents check/use races. Root/path refusal occurs before effects.
 * The trusted host may enable reviewed proposals with COG_AGENT_PROPOSALS=1.
 * In this mode edit_file rejects instruction and controller paths. Shells read
 * the selected workspace and system tools, write only to a per-workspace TMPDIR under
 * the private COG_AGENT_SHELL_SCRATCH tmpfs, and have no socket access. The host must keep its
 * settings, session state and approval services outside the workspace and
 * scratch. Missing Linux confinement fails closed. Other sessions retain the
 * caller's ordinary command permissions.
 */
#ifndef COG_WORKSPACE_H
#define COG_WORKSPACE_H
#include <cog/result.h>
#include <cog/tool.h>
#include <stdbool.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif

/** Check a host-owned existing directory against system paths exposed to a
 * confined shell. Absolute canonical paths are required. False for NULL,
 * invalid, inaccessible, or overlapping paths, including ancestors of trusted
 * runtimes. Callers must separately check that workspace, settings, store and
 * scratch trees are mutually disjoint and have no aliases in the deployed
 * mount topology. */
bool cog_workspace_policy_path_allowed(const char *absolute);

typedef struct cog_workspace cog_workspace_t;
/** @brief Explicit workspace constructor limits; zero bounds are invalid. */
typedef struct cog_workspace_config {
    const char *root; /**< Copied path to directory opened once at construction. */
    size_t max_file_bytes; /**< File read/edit size bound. */
    size_t max_search_entries; /**< Traversal/search work bound. */
    size_t service_quantum; /**< Maximum traversal/file units per poll. */
    const char *const *environment; /**< Copied NAME=value entries; NULL/count 0
       selects PATH=/usr/bin:/bin and LC_ALL=C.UTF-8, no inherited credentials. */
    size_t environment_count;
    bool enable_commands; /**< Default false; per-call ALLOW still required. */
    /** Optional directory relative to root, or an absolute path within root. Open with descriptor-relative
     * traversal at construction. File paths and command cwd then resolve
     * relative to this directory for this workspace instance. */
    const char *working_directory;
} cog_workspace_config_t;
/** @brief Resolve a session directory under the host-selected root.
 * Opens both directories with the same no-follow traversal used by tools.
 * Accepts a relative path or an absolute path beneath root. Pass "." for the root. Copies the absolute path including its terminator
 * to output on success. Returns IO for a missing or inaccessible directory,
 * INVALID_ARG for a malformed selection and OVERFLOW for insufficient space.
 * No process cwd change, tool creation, permission grant or retained borrow.
 */
cog_result_t cog_workspace_resolve_directory(const char *root, const char *selected,
    char *output, size_t capacity);

/**
 * @brief Open workspace root and reserve bounded traversal/edit workspaces.
 * @param[out] out Owned workspace; NULL on failure.
 * @param[in] config Explicit nonzero bounds and root.
 * @return COG_OK; NULL_PTR; INVALID_ARG; NOMEM; IO for inaccessible root;
 * UNSUPPORTED if safe no-follow descriptor traversal is unavailable.
 * @note No file changes/process execution. Owner thread. Free after every
 * borrowing execution is prepared/terminal and released.
 */
cog_result_t cog_workspace_new(cog_workspace_t **out,
                               const cog_workspace_config_t *config);
/**
 * @brief Read the immutable command capability before advertising process tools.
 * @param[in] workspace Live workspace owned by this thread.
 * @param[out] enabled Receives the constructor's enable_commands setting.
 * @return COG_OK; NULL_PTR for a missing argument. No allocation or effects.
 */
cog_result_t cog_workspace_commands_enabled(const cog_workspace_t *workspace, bool *enabled);
/**
 * @brief Release workspace reservation and root descriptors.
 * @param[in,out] workspace NULL is COG_OK.
 * @return COG_OK; INVALID_STATE if any execution still borrows it. IO on private
 * scratch cleanup failure after consumption; the host may remove leftovers.
 * @note Owner thread, no child abandonment or hidden wait.
 */
cog_result_t cog_workspace_free(cog_workspace_t *workspace);
/**
 * @brief Static asynchronous read/search/edit/command descriptors with schemas.
 *
 * Names: read_file(path), search(pattern,path), edit_file(path,old,new),
 * run_command(command,cwd). JSON arguments are strict objects with no additional
 * properties; cwd defaults to root, edit requires exactly one match and atomic
 * replacement in the same directory. Inputs and capture are bounded by explicit
 * workspace/execution config. Search is literal and traversal bounded. Command
 * uses /bin/sh -c, inherits a sanitized explicit environment and root-relative
 * working directory, owns its process group, and follows timeout/cancel/reap
 * contracts. No shell is launched when commands disabled or policy denied.
 * user in cog_tool_async_config_t MUST point to a live cog_workspace_t.
 * Each result reports truncation, exit status and possible effects explicitly.
 * The application may choose descriptors from this static table; no registration.
 */
extern const cog_tool_table_t cog_workspace_tools;
/** @brief Exact opt-in asynchronous command descriptor for background jobs.
 * Name start_background; identical command/cwd schema and environment, root,
 * process-group and descendant ownership rules as run_command. The runtime
 * wraps this descriptor in guarded job admission. Its output and exit facts
 * remain the execution's terminal result. Standalone blocking paths refuse it.
 *
 * Linux V1 creates the helper and its CLOEXEC pidfd atomically (CLONE_PIDFD).
 * Reserve the control/output/report channels before helper creation; no fallible
 * parent acquisition may remain after a successful spawn. The helper cannot
 * start a command without an established control channel. Lack of atomic
 * pidfd support returns UNSUPPORTED without creating a helper; no numeric-PID
 * fallback. Report UNSUPPORTED/IO as a verified no-effect failure of this
 * descriptor's start. The numeric PID is diagnostic only. Cancellation
 * sends TERM/KILL controls to the helper supervising its owned process group.
 * Parent never signals a detached group using a stored numeric PID. Reap the
 * exact helper once using its pidfd (waitid P_PIDFD), drain bounded output
 * and report channels, and close the
 * pidfd before publishing terminal status. No PID/fd enters model or store data.
 */
extern const cog_tool_t cog_workspace_start_background_tool;
#ifdef __cplusplus
}
#endif
#endif /* COG_WORKSPACE_H */
