/** @file settings.h
 * @brief Persistent, schema-checked editing of named Cog settings.
 */
#ifndef COG_SETTINGS_H
#define COG_SETTINGS_H
#include <cog/config.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct cog_settings cog_settings_t;
/** @brief Validate the endpoint scheme and authority for a named API contract. */
bool cog_settings_contract_url_valid(const char *contract, const char *url);
/** @brief Validate an HTTPS base URL. */
bool cog_settings_base_url_valid(const char *url);
/** @brief Visit a borrowed path and value during a synchronous enumeration. */
typedef cog_result_t (*cog_settings_visit_fn)(void *user, const char *path, const char *value);

/** @brief Open one editor against an existing private settings directory.
 * @param[out] out Owned editor, paired with cog_settings_close.
 * @param directory Directory containing settings.conf and editor drafts.
 * @param editor Single ASCII alphanumeric, underscore or hyphen name.
 * The handle holds an exclusive directory writer lock until close. Use one
 * short-lived handle per operation. The default empty store has revision zero.
 */
cog_result_t cog_settings_open(cog_settings_t **out, const char *directory, const char *editor);
/** @brief Release storage and the lock. Successful edits are already staged. */
void cog_settings_close(cog_settings_t *settings);
/** @brief Read one committed file revision into a caller-owned tree.
 * @param directory Existing settings directory. Ignores editor drafts.
 * @param[out] out Independent tree; free with cog_config_tree_free. NULL on error.
 * Reading uses atomic file replacement and holds no editor lock.
 */
cog_result_t cog_settings_load_committed(const char *directory, cog_config_tree_t **out);
/** @brief Stage one declared scalar. Unknown fields fail before draft creation. */
cog_result_t cog_settings_set(cog_settings_t *settings, const char *path, const char *value);
/** @brief Stage removal of a leaf or an entire named subtree. */
cog_result_t cog_settings_delete(cog_settings_t *settings, const char *path);
/** @brief Read a candidate leaf. The borrow lasts until mutation or close. */
cog_result_t cog_settings_get(cog_settings_t *settings, const char *path, const char **value);
/** @brief Enumerate candidate leaves below path (empty for root). */
cog_result_t cog_settings_show(cog_settings_t *settings, const char *path, cog_settings_visit_fn visit, void *user);
/** @brief Visit changed leaves relative to the editor base; NULL value denotes deletion. */
cog_result_t cog_settings_changes(cog_settings_t *settings, cog_settings_visit_fn visit, void *user);
/** @brief Enumerate children. Collections yield staged names, records yield declared fields, and reference fields yield valid target names. */
cog_result_t cog_settings_list(cog_settings_t *settings, const char *path, cog_settings_visit_fn visit, void *user);
/** @brief Validate required fields and references, then replace the committed revision.
 * Revision 1 OpenAI Chat Completions settings accept HTTP and HTTPS base URLs.
 * OpenRouter settings require HTTPS. Commit performs offline validation.
 * Stale drafts return AGAIN; invalid drafts remain repairable. INDETERMINATE
 * requires reopening after a rename whose durability could not be established.
 */
cog_result_t cog_settings_commit(cog_settings_t *settings);
/** @brief Return the offending field after commit validation fails, or an empty string.
 * @param settings Open editor. The field name is borrowed until the next commit or close.
 */
const char *cog_settings_invalid_field(const cog_settings_t *settings);
/** @brief Discard the named draft and restore the latest committed view. */
cog_result_t cog_settings_revert(cog_settings_t *settings);
#ifdef __cplusplus
}
#endif
#endif
