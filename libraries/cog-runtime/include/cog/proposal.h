/** @file proposal.h @brief Stage one reviewed settings or instruction change. */
#ifndef COG_PROPOSAL_H
#define COG_PROPOSAL_H
#include <cog/result.h>
#include <stdbool.h>
#include <stdio.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct cog_proposal_scope {
    const char *settings_directory, *workspace, *session_id;
} cog_proposal_scope_t;
/** True for a model-selectable, non-secret leaf. The settings schema also
 * validates the value, references and complete candidate before staging. */
bool cog_proposal_setting_allowed(const char *path);
/** Stage an immutable candidate in the private settings store. Scope comes
 * from authenticated runtime bindings. Kind is setting, skill or role. A
 * setting target is a dotted leaf. Markdown targets are canonical names.
 * On success id is 32 lowercase hex digits plus NUL. No source is published.
 * Settings values are limited to 4095 bytes and Markdown to 65536. */
cog_result_t cog_proposal_stage(const cog_proposal_scope_t *scope, const char *kind,
    const char *target, const char *value, char id[33]);
/** Operator only. List, show, apply or reject under the same bound scope.
 * Apply/reject require the SHA-256 token from show. Exact before and after
 * values are private operator output. Errors write no JSON document.
 * COG_ERROR_INVALID_STATE means the reviewed base changed. An interrupted
 * approval has state "indeterminate". Show includes the observed current
 * target and a recovery token. Reject dismisses it and apply returns
 * COG_ERROR_INDETERMINATE without replaying the publication. */
cog_result_t cog_proposal_review(const cog_proposal_scope_t *scope, const char *action,
    const char *id, const char *token, FILE *output);
#ifdef __cplusplus
}
#endif
#endif
