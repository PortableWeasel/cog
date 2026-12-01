/* Compile-only while the contract tickets implement the public symbols. */
#include <cog/project.h>

_Static_assert(COG_PROJECT_FORMAT_VERSION == 1U, "manifest schema");
_Static_assert(sizeof(((cog_project_session_t *)0)->session_id) > COG_PROJECT_SESSION_ID_MAX,
               "session id fits with terminator");
_Static_assert(_Generic(&cog_project_open,
                        cog_result_t (*)(cog_project_t **, const char *, bool, const char *,
                                         cog_project_admit_fn, void *): 1, default: 0),
               "host controls admission on open");
_Static_assert(_Generic(&cog_project_session_prepare,
                        cog_result_t (*)(cog_project_t *, const char *, const char *,
                                         bool, cog_project_session_t *): 1, default: 0),
               "embedder can prepare exact new or resume binding");
_Static_assert(_Generic(&cog_project_endpoint_list,
                        cog_result_t (*)(cog_project_t *, cog_project_endpoint_t *,
                                         size_t, size_t *): 1, default: 0),
               "caller supplies bounded observation storage");
_Static_assert(_Generic(&cog_project_history_load,
                        cog_result_t (*)(cog_project_t *, const char *, cog_session_t **,
                                         cog_store_load_report_t *): 1, default: 0),
               "frontend receives an owned committed session and generation report");
