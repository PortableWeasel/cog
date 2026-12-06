/**
 * @file project.h
 * @brief Local project workspace, session discovery and committed history for frontends.
 *
 * Link cog::runtime. All paths and IDs are NUL-terminated. Capacities include
 * the terminator. Input text is borrowed for the call. Output records are
 * self-contained copies. One thread owns each handle; independent handles and
 * processes may address the same project. See docs/PROJECT-WORKSPACES.md.
 */
#ifndef COG_PROJECT_H
#define COG_PROJECT_H
#include <cog/session_store.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define COG_PROJECT_FORMAT_VERSION 1U
#define COG_PROJECT_ID_CAP 129U
#define COG_PROJECT_SESSION_ID_MAX 127U
#define COG_PROJECT_NAME_CAP 256U
#define COG_PROJECT_PATH_CAP 4096U

typedef struct cog_project cog_project_t;
typedef enum cog_project_path_kind {
    COG_PROJECT_METADATA_PATH,
    COG_PROJECT_FOLDER_PATH
} cog_project_path_kind_t;

/** @brief The host approves this absolute normalized metadata or execution path.
 * Called before creating/opening metadata and before registering or resolving a
 * folder. Return COG_OK to admit. Other results propagate. Browsing past
 * folder identity never calls this callback for the saved code directory.
 * @param context Host-owned state, valid through cog_project_close.
 * @param kind Metadata and execution scopes may have independent host roots.
 * @param path Borrowed for this call; never reenter the project from here.
 */
typedef cog_result_t (*cog_project_admit_fn)(void *context, cog_project_path_kind_t kind,
                                             const char *path);

typedef struct cog_project_info {
    unsigned int version;
    char id[COG_PROJECT_ID_CAP];
    char path[COG_PROJECT_PATH_CAP]; /**< Absolute metadata directory. */
    char default_folder[COG_PROJECT_ID_CAP]; /**< Empty when unset. */
    char default_profile[COG_PROJECT_NAME_CAP]; /**< Committed settings key, empty when unset. */
} cog_project_info_t;

typedef struct cog_project_folder {
    char id[COG_PROJECT_ID_CAP];
    char name[COG_PROJECT_NAME_CAP]; /**< Display label. */
    char path[COG_PROJECT_PATH_CAP]; /**< Manifest spelling, absolute or relative to project.path. */
} cog_project_folder_t;

/** @brief Open a manifest, optionally initializing an absent one atomically.
 * @param out Owned handle on success, NULL on failure. Release with close.
 * @param path Absolute metadata directory, or NULL for the XDG global project.
 * @param create Permit initialization. Existing invalid manifests always fail.
 * @param global_seed Optional existing absolute code directory for a pristine
 * global project. With path NULL and create true, atomically install this
 * admitted directory as the first default folder when no folder has ever been
 * registered. Other modes require NULL.
 * @param admit Required host path policy.
 * @param context Borrowed callback data.
 */
cog_result_t cog_project_open(cog_project_t **out, const char *path, bool create,
                              const char *global_seed, cog_project_admit_fn admit, void *context);
/** @brief Release the handle. NULL is accepted. */
void cog_project_close(cog_project_t *project);
/** @brief Read the latest manifest identity, location and defaults. */
cog_result_t cog_project_info(cog_project_t *project, cog_project_info_t *out);

/** @brief List snapshot records in ID order. All three list APIs in this
 * header return OK and the required count on a NULL/0 size query. NULL
 * rows with positive capacity returns NULL_PTR. A short non-NULL array returns OVERFLOW,
 * sets count to the required number and writes no rows. Other failures set
 * count to zero. Each retry reads a fresh snapshot.
 * @param project Open project. @param rows Caller array.
 * @param capacity Number of slots. @param count Required or returned slots.
 */
cog_result_t cog_project_folder_list(cog_project_t *project, cog_project_folder_t *rows,
                                     size_t capacity, size_t *count);
/** @brief Add an existing host-admitted directory. Duplicate IDs fail with
 * INVALID_STATE. Writes lock, reload and atomically replace the manifest. */
cog_result_t cog_project_folder_add(cog_project_t *project, const cog_project_folder_t *folder);
/** @brief Retire a folder ID permanently, clearing its default and preserving sessions. */
cog_result_t cog_project_folder_remove(cog_project_t *project, const char *id);
/** @brief Atomically replace both defaults. NULL clears the corresponding
 * field. A selected folder ID must be registered. */
cog_result_t cog_project_set_defaults(cog_project_t *project, const char *folder_id,
                                      const char *profile);
/** @brief Resolve and admit an existing registered folder. A NULL ID selects
 * the default. Return NOT_FOUND for an absent selection or directory.
 * @param cwd Absolute tool root and CWD on success. @param capacity Bytes.
 */
cog_result_t cog_project_folder_resolve(cog_project_t *project, const char *id,
                                        char *cwd, size_t capacity);

/** @brief Immutable binding saved beside the per-session store. */
typedef struct cog_project_session {
    char workspace_id[COG_PROJECT_ID_CAP];
    char session_id[COG_PROJECT_ID_CAP];
    char folder_id[COG_PROJECT_ID_CAP];
    char folder_name[COG_PROJECT_NAME_CAP]; /**< At NEW, retained after removal. */
    char cwd[COG_PROJECT_PATH_CAP]; /**< Absolute admitted directory at NEW. */
    uint64_t cwd_device; /**< Device of admitted directory, compare with fstat before fchdir. */
    uint64_t cwd_inode; /**< Inode of the same directory at NEW. */
    char store[COG_PROJECT_PATH_CAP]; /**< Absolute store in the current metadata tree. */
} cog_project_session_t;

/** @brief Resolve and bind a NEW launch or check an existing RESUME binding.
 * @param project Open project. @param session_id Portable durable ID. NULL on
 * NEW generates a fresh ID returned in out->session_id. RESUME requires an ID.
 * @param folder_id NULL selects the NEW default or the RESUME original.
 * @param resume True requires the saved folder ID, canonical CWD and directory identity.
 * @param out Copied binding. Does not grant store ownership. The caller must
 * next use ordinary runtime NEW/RESUME admission. Retrying identical preparation
 * after an interruption is safe. A conflicting binding fails before launch.
 */
cog_result_t cog_project_session_prepare(cog_project_t *project, const char *session_id,
                                         const char *folder_id, bool resume,
                                         cog_project_session_t *out);

typedef enum cog_project_endpoint_state {
    COG_PROJECT_ENDPOINT_STALE,
    COG_PROJECT_ENDPOINT_LIVE
} cog_project_endpoint_state_t;
typedef struct cog_project_endpoint {
    cog_project_session_t session;
    char profile[COG_PROJECT_NAME_CAP];
    char transport[COG_PROJECT_NAME_CAP]; /**< "unix" in v1. */
    char address[COG_PROJECT_PATH_CAP]; /**< Actual bound UI socket path. */
    int64_t pid; /**< Display only. */
    uint64_t incarnation; /**< Nonzero, unique for each server start. */
    cog_project_endpoint_state_t state;
} cog_project_endpoint_t;

/** @brief Choose a private Unix listener path that fits sockaddr_un.sun_path.
 * @param project Open project. @param session_id Bound session.
 * @param worker True selects the separate worker listener.
 * @param path Caller buffer. @param capacity Bytes. The server still has to bind.
 */
cog_result_t cog_project_socket_path(cog_project_t *project, const char *session_id,
                                     bool worker, char *path, size_t capacity);
/** @brief Publish the calling process's bound UI listener after durable
 * admission. Record kernel process/socket identity and the supplied incarnation.
 * The calling process must be in the bound CWD and own the listening Unix
 * socket. A still-live competing registration returns INVALID_STATE.
 * @param session_id Bound session. @param profile Effective profile name.
 * @param address Actual absolute bound socket. @param incarnation Nonzero token.
 */
cog_result_t cog_project_endpoint_publish(cog_project_t *project, const char *session_id,
                                          const char *profile, const char *address,
                                          uint64_t incarnation);
/** @brief Conditional removal by the publisher. An older incarnation cannot
 * remove its replacement's registration. A mismatched publisher or token
 * returns DENIED. An already absent registration succeeds. */
cog_result_t cog_project_endpoint_retire(cog_project_t *project, const char *session_id,
                                         uint64_t incarnation);
/** @brief List this project's registrations in session ID order, rechecking
 * peer and process incarnation on every call. Stale rows confer no authority. */
cog_result_t cog_project_endpoint_list(cog_project_t *project, cog_project_endpoint_t *rows,
                                       size_t capacity, size_t *count);

typedef enum cog_project_history_state {
    COG_PROJECT_HISTORY_CURRENT,
    COG_PROJECT_HISTORY_UNAVAILABLE
} cog_project_history_state_t;
typedef struct cog_project_history_entry {
    cog_project_session_t session;
    uint64_t generation; /**< Last successfully inspected published checkpoint. */
    cog_project_history_state_t state; /**< Availability of the durable store. */
} cog_project_history_entry_t;

/** @brief Refresh a rebuildable index using bounded committed store reads.
 * @param max_sessions Positive maximum session bindings to inspect. Exceeding
 * the bound returns LIMIT and preserves the previous index. Uncommitted sessions
 * produce no row. Temporary source failures retain the last observed generation.
 */
cog_result_t cog_project_history_refresh(cog_project_t *project, size_t max_sessions);
/** @brief List the published catalog in session ID order. See folder_list for
 * capacity semantics. Call refresh on first use, on demand and on a GUI timer. */
cog_result_t cog_project_history_list(cog_project_t *project, cog_project_history_entry_t *rows,
                                      size_t capacity, size_t *count);
/** @brief Inspect the current committed tree from its original store without
 * acquiring ownership. Returns the same report and owned session (free with
 * cog_session_free) as cog_store_history_load. On error *out is NULL.
 */
cog_result_t cog_project_history_load(cog_project_t *project, const char *session_id,
                                      cog_session_t **out, cog_store_load_report_t *report);

/** @brief Visit a borrowed committed child snapshot. Return an error to end the visit. */
typedef cog_result_t (*cog_project_child_visitor_t)(void *context, const cog_session_t *child,
                                                     const cog_store_load_report_t *report);
/** @brief Inspect direct children of a bound project session through its own store.
 * Counts at most max_sessions store entries, including the parent. Skips entries
 * without a published checkpoint or without the matching recorded parent ID.
 * Each callback receives one committed snapshot, valid until the callback returns.
 * Subsequent failures are returned even if earlier callbacks have already run.
 * No project lock or store ownership is held across the callback.
 */
cog_result_t cog_project_children_visit(cog_project_t *project, const char *parent_id,
                                        size_t max_sessions, cog_project_child_visitor_t visitor,
                                        void *context);
/** @brief Load one committed direct child of a bound project session.
 * Returns NOT_FOUND for a different parent or the root itself. On success the
 * caller owns *out. On failure *out is NULL and report is unchanged.
 */
cog_result_t cog_project_child_load(cog_project_t *project, const char *parent_id, const char *child_id,
                                    cog_session_t **out, cog_store_load_report_t *report);

/** @brief One committed session in a bound project's delegation tree.
 * The root has an empty parent ID. Times follow cog_store_history_times.
 * message_count counts distinct transcript node IDs, across branches and
 * sealed pages, including tool messages.
 */
typedef struct cog_project_history_summary {
    char id[COG_PROJECT_ID_CAP], parent[COG_PROJECT_ID_CAP];
    uint64_t generation, created_ms, updated_ms, message_count;
} cog_project_history_summary_t;
typedef cog_result_t (*cog_project_summary_visitor_t)(void *context,
    const cog_project_history_summary_t *summary);
/** @brief Visit the root and all committed sessions whose parent chain
 * reaches it. Orphans, cycles and independent sessions are excluded. List
 * at most max_sessions store entries. A concurrent head update can yield
 * AGAIN. Callback records are borrowed for the call; no lock is held.
 */
cog_result_t cog_project_history_tree_visit(cog_project_t *project, const char *root_id,
    size_t max_sessions, cog_project_summary_visitor_t visitor, void *context);
/** @brief Load an owned committed transcript after verifying the complete
 * parent chain to the bound root (up to 4096 sessions). The root itself,
 * unrelated sessions and cycles yield NOT_FOUND. As for child_load, *out
 * is NULL and report unchanged on failure.
 */
cog_result_t cog_project_descendant_load(cog_project_t *project, const char *root_id, const char *id,
                                        cog_session_t **out, cog_store_load_report_t *report);

/** Read raw retained tool output from a bound root or a verified descendant.
 * Pass NULL for child_id to read the root. Follows the page and error contract
 * of cog_store_tool_output_read; no workspace or store path is accepted. */
cog_result_t cog_project_tool_output_read(cog_project_t *project, const char *root_id,
    const char *child_id, uint64_t assistant_node, size_t call_index, size_t offset,
    void *buffer, size_t capacity, size_t *written, size_t *total);


/** @brief Read a session asset from a project-bound root or verified descendant.
 * Pass NULL for child_id to read the root. Returns static canonical MIME type,
 * total decoded byte count and requested page. Zero capacity checks metadata.
 * No caller-supplied filesystem path. Outputs change only on success. */
cog_result_t cog_project_media_read(cog_project_t *project, const char *root_id,
    const char *child_id, const char *asset_id, size_t offset, void *buffer,
    size_t capacity, size_t *written, size_t *total, const char **mime_type);

/** @brief Inspect an earlier sealed history page of a bound root or a verified descendant.
 * Pass {0} initially and the previous result cursor on each subsequent read.
 * NOT_FOUND ends the sequence. The caller owns the inspection session.
 */
cog_result_t cog_project_history_previous_page(cog_project_t *project, const char *root_id,
    const char *child_id, cog_store_checkpoint_t before, cog_session_t **out, cog_store_checkpoint_t *page);

#ifdef __cplusplus
}
#endif
#endif /* COG_PROJECT_H */
