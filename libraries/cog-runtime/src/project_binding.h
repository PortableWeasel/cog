#ifndef COG_PROJECT_BINDING_H
#define COG_PROJECT_BINDING_H
#include "project_internal.h"

/* Open an owner-only child relative to a trusted directory. The caller owns
 * the returned fd. Missing existing children return NOT_FOUND. */
cog_result_t project_child_dir(int parent, const char *name, bool create, int *out);

/* Caller holds the project lock. Read immutable origin metadata even when the
 * code folder and store are unavailable. The path in out->store is derived
 * from this open project. Missing sessions/<id>/binding.json returns NOT_FOUND. */
cog_result_t project_binding_read_locked(cog_project_t *project, const char *id,
                                         cog_project_session_t *out);
#endif
