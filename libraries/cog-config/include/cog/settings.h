/** @file settings.h
 * @brief Persistent, schema-checked editing of named Cog settings.
 */
#ifndef COG_SETTINGS_H
#define COG_SETTINGS_H
#include <cog/config.h>
#include <cog/model_capabilities.h>
#include <stdint.h>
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
 * @param directory Directory containing settings.json or legacy settings.conf and editor drafts.
 * @param editor Single ASCII alphanumeric, underscore or hyphen name.
 * The handle holds an exclusive directory writer lock until close. Use one
 * short-lived handle per operation. The default empty store has revision zero.
 */
cog_result_t cog_settings_open(cog_settings_t **out, const char *directory, const char *editor);
/** @brief Open an editor or return COG_ERROR_AGAIN immediately when another writer holds the lock. */
cog_result_t cog_settings_try_open(cog_settings_t **out, const char *directory, const char *editor);
/** @brief Release storage and the lock. Successful edits are already staged. */
void cog_settings_close(cog_settings_t *settings);
/** @brief Read one committed file revision into a caller-owned tree.
 * @param directory Existing settings directory. Ignores editor drafts.
 * @param[out] out Independent tree; free with cog_config_tree_free. NULL on error.
 * Version 1 reads typed settings.json. Legacy settings.conf is read if that
 * file is absent. Dotted tree values use the same encoding as settings_get.
 * Reading uses atomic file replacement and holds no editor lock.
 */
cog_result_t cog_settings_load_committed(const char *directory, cog_config_tree_t **out);

/** Maximum bytes (including NUL) in one resolved settings value. */
#define COG_SETTINGS_VALUE_CAPACITY 4096U
/** Maximum bytes (including NUL) in one named settings record identifier. */
#define COG_SETTINGS_NAME_CAPACITY 65U

/** @brief Per-field execution defaults resolved from provider, selected model
 * alias, then profile. A zero field is absent except when retries_set is true.
 * Token counts and byte reservations have independent units.
 */
typedef struct cog_settings_limits {
    uint32_t max_output_tokens;
    uint32_t max_tool_rounds;
    uint32_t max_turn_ms;
    uint32_t max_tool_ms;
    size_t max_context_bytes;
    size_t max_tool_output_bytes;
    uint32_t max_retries;
    bool retries_set;
    uint32_t max_retry_elapsed_ms;
} cog_settings_limits_t;

/** Maximum number of ordered agent entries in a resolved profile. */
#define COG_SETTINGS_PROFILE_AGENTS_MAX 16U

/** @brief Tool-call capability of the effective model. */
typedef enum cog_settings_tool_calls {
    COG_SETTINGS_TOOL_CALLS_UNSPECIFIED = 0,
    COG_SETTINGS_TOOL_CALLS_NONE,
    COG_SETTINGS_TOOL_CALLS_SINGLE,
    COG_SETTINGS_TOOL_CALLS_PARALLEL
} cog_settings_tool_calls_t;

/** @brief One ordered agent entry from a version 1 profile. */
typedef struct cog_settings_profile_agent {
    char name[COG_SETTINGS_NAME_CAPACITY];
    char instructions_file[COG_SETTINGS_VALUE_CAPACITY];
    char tools[COG_SETTINGS_VALUE_CAPACITY]; /**< JSON array, or empty when omitted. */
} cog_settings_profile_agent_t;

/** @brief Owned-by-value selection from a single committed settings revision.
 * Empty optional fields are absent. Instruction and CA paths retain their
 * stored spelling. A system prompt path is relative to the settings directory.
 * Only the credential reference is copied.
 */
typedef struct cog_settings_profile {
    char profile_name[COG_SETTINGS_NAME_CAPACITY];
    char provider_name[COG_SETTINGS_NAME_CAPACITY];
    char api_name[COG_SETTINGS_NAME_CAPACITY];
    char contract[COG_SETTINGS_VALUE_CAPACITY];
    char model[COG_SETTINGS_VALUE_CAPACITY];
    char base_url[COG_SETTINGS_VALUE_CAPACITY];
    char credential_ref[COG_SETTINGS_VALUE_CAPACITY];
    char ca_bundle[COG_SETTINGS_VALUE_CAPACITY];
    char system_prompt_file[COG_SETTINGS_VALUE_CAPACITY];
    bool parallel_tool_calls_set;
    bool parallel_tool_calls;
    cog_settings_limits_t limits;
    uint32_t schema_version; /**< Zero for legacy settings. */
    uint32_t context_window_tokens;
    uint32_t max_model_output_tokens;
    cog_settings_tool_calls_t tool_calls;
    char workspace[COG_SETTINGS_VALUE_CAPACITY];
    char store_directory[COG_SETTINGS_VALUE_CAPACITY];
    char store_mode[16];
    char tool_policy[16];
    uint32_t job_timeout_ms;
    uint32_t job_max_retained;
    size_t job_output_bytes;
    bool job_timeout_set;
    uint16_t model_modalities; /**< Resolved COG_MODEL_MODALITY_FLAGS for this exact offering. */
    size_t agent_count;
    cog_settings_profile_agent_t agents[COG_SETTINGS_PROFILE_AGENTS_MAX];
} cog_settings_profile_t;

/** @brief Copy the named committed connection into the provider fields of out.
 * Profile-specific fields are empty. Output is unchanged on failure.
 */
cog_result_t cog_settings_resolve_provider(const char *directory, const char *name,
    cog_settings_profile_t *out);

/** @brief Resolve a profile without reading instruction files or credentials.
 * @param directory Settings directory, read once. Editor drafts are ignored.
 * @param name Profile name, or NULL to use the committed default profile.
 * @param model_override Offered local model ID for version 1, or a service ID
 * or provider-local alias for legacy settings. NULL permits the profile
 * selection and applicable version 1 agent preferences.
 * Model token ceilings are returned separately from configured limits.
 * @param[out] out Caller-provided value. Unchanged on failure.
 * @return OK, NOT_FOUND for an absent record, UNSUPPORTED for an unavailable
 * API revision or offering option, INVALID_ARG for malformed settings,
 * or the underlying I/O, memory or capacity error.
 */
cog_result_t cog_settings_resolve_profile(const char *directory, const char *name,
    const char *model_override, cog_settings_profile_t *out);

/** Local definition keys corresponding to the resolved v1 service outputs. */
typedef struct cog_settings_selection_keys {
    char model[COG_SETTINGS_NAME_CAPACITY];
    char prompt[COG_SETTINGS_NAME_CAPACITY];
} cog_settings_selection_keys_t;

/** Optional local overrides of a committed v1 profile. NULL fields inherit.
 * An empty prompt removes it. agents is an ordered JSON array of IDs. */
typedef struct cog_settings_overrides {
    const char *provider, *model, *prompt, *agents;
} cog_settings_overrides_t;

/** Resolve a private session/child selection without writing an editor draft
 * or changing the defaults. Output is unchanged on failure. */
cog_result_t cog_settings_resolve_selection(const char *directory, const char *name,
    const cog_settings_overrides_t *overrides, cog_settings_profile_t *out, cog_settings_selection_keys_t *keys);

/** @brief Numeric inputs captured from the same committed revision as the selected profile.
 * Zero token capacities denote absent metadata. Defaults/profile apply to v1 policies.
 * Legacy provider and offering policies retain their own slots. model names the
 * selected local alias (or direct service selection on legacy stores). */
typedef struct cog_settings_limit_layers {
    char model[COG_SETTINGS_VALUE_CAPACITY];
    cog_settings_limits_t defaults, provider, offering, profile;
    uint32_t model_context_tokens, model_output_tokens;
    uint32_t offering_context_tokens, offering_output_tokens;
} cog_settings_limit_layers_t;

/** @brief Resolve a profile and its individual limit layers in one committed read.
 * Uses the same selection and error contract as cog_settings_resolve_profile.
 * Both caller-owned outputs remain unchanged on failure. */
cog_result_t cog_settings_resolve_profile_limits(const char *directory, const char *name,
    const char *model_override, cog_settings_profile_t *out, cog_settings_limit_layers_t *layers);

/** @brief Committed agent source and the profile selected for that source. */
typedef struct cog_settings_agent {
    char instructions_file[COG_SETTINGS_VALUE_CAPACITY]; /**< Relative to settings directory. */
    cog_settings_profile_t profile;
    char tools[COG_SETTINGS_VALUE_CAPACITY]; /**< JSON array, or empty when omitted. */
} cog_settings_agent_t;

/** @brief Resolve a named agent and its profile from the same file revision.
 * @param directory Settings directory, read once. Editor drafts are ignored.
 * @param name Agent record name.
 * @param profile_override Explicit profile, or NULL to use the default profile
 * and the first offered model in the named agent's preferences. Legacy settings
 * instead select the first preferred profile before falling back to the default.
 * @param model_override Optional service ID or alias as for resolve_profile.
 * @param[out] out Caller-provided value. Unchanged on failure.
 * No instruction, CA or credential file is accessed.
 */
cog_result_t cog_settings_resolve_agent(const char *directory, const char *name,
    const char *profile_override, const char *model_override, cog_settings_agent_t *out);
/** Resolve an agent and return its local model and prompt definition keys. */
cog_result_t cog_settings_resolve_agent_selection(const char *directory, const char *name,
    const char *profile_override, const char *model_override, cog_settings_agent_t *out, cog_settings_selection_keys_t *keys);

/** @brief Resolve only the version 1 shared defaults from one committed read.
 * profile_name is the default profile ID when defined. Legacy or absent
 * settings return NOT_FOUND. Output is unchanged on failure.
 */
cog_result_t cog_settings_resolve_defaults(const char *directory, cog_settings_profile_t *out);

/** @brief Visit each string item of a dotted JSON array, in stored order.
 * The callback receives NULL for path and borrows each item for that call.
 * Malformed input produces INVALID_ARG without invoking the callback.
 */
cog_result_t cog_settings_visit_array(const char *value, cog_settings_visit_fn visit, void *user);

/** @brief Read a prompt preview from a path beneath the settings directory.
 * Relative paths may not escape through parent segments or symbolic links.
 * Only ordinary UTF-8 regular files are read. Hidden paths and settings-store
 * internals are rejected. Capacity includes the trailing NUL. The byte
 * count excludes it. Output may be partial and length is zero on failure.
 */
cog_result_t cog_settings_read_prompt(const char *directory, const char *relative_path,
    char *output, size_t capacity, size_t *length);

/** @brief Stage one declared dotted value. Unknown fields fail before draft creation.
 * Version 1 stores strings verbatim, integers in decimal, arrays as JSON
 * string arrays, and object membership as "{}". Stage schema-version = 1 to
 * start version 1 editing. An offering marker is retained when its last
 * override is removed. Delete the offering path to withdraw it.
 */
cog_result_t cog_settings_set(cog_settings_t *settings, const char *path, const char *value);

/** @brief One path and value borrowed for the duration of a batch stage. */
typedef struct cog_settings_assignment {
    const char *path;
    const char *value;
} cog_settings_assignment_t;

/** @brief Stage declared scalar assignments in one durable draft update.
 * @param settings Open editor holding the settings-directory lock.
 * @param assignments Input list, read in order. Repeated paths use the last
 * value. The list and its strings are borrowed only during the call.
 * @param count Number of assignments. Zero is a no-op and permits a NULL list.
 * @return OK, NULL_PTR for a missing editor, list, path or value, INVALID_ARG
 * for an undeclared path or malformed scalar, INVALID_STATE for a failed editor,
 * LIMIT for insufficient transaction capacity, OVERFLOW for too many siblings
 * to traverse, IO for a pre-publication write failure, or INDETERMINATE after
 * replacement with uncertain durability.
 * Before replacement, failure leaves the prior candidate and draft usable.
 * INDETERMINATE requires closing and reopening the editor for a fresh view.
 * Record completeness, references and typed values are validated on commit.
 */
cog_result_t cog_settings_set_many(cog_settings_t *settings,
    const cog_settings_assignment_t *assignments, size_t count);
/** @brief Stage removal of a leaf or an entire named subtree.
 * The required schema-version marker cannot be removed from a version 1 draft.
 */
cog_result_t cog_settings_delete(cog_settings_t *settings, const char *path);
/** @brief Read a candidate leaf. The borrow lasts until mutation or close. */
cog_result_t cog_settings_get(cog_settings_t *settings, const char *path, const char **value);
/** @brief Enumerate candidate leaves below path (empty for root). */
cog_result_t cog_settings_show(cog_settings_t *settings, const char *path, cog_settings_visit_fn visit, void *user);
/** @brief Visit changed leaves relative to the editor base; NULL value denotes deletion. */
cog_result_t cog_settings_changes(cog_settings_t *settings, cog_settings_visit_fn visit, void *user);
/** @brief Enumerate children. Collections yield staged names, records yield declared fields, and reference fields yield valid target names. */
cog_result_t cog_settings_list(cog_settings_t *settings, const char *path, cog_settings_visit_fn visit, void *user);
/** @brief Validate the complete draft as commit would, without publishing it.
 * A validation failure identifies the dotted key through invalid_field.
 */
cog_result_t cog_settings_validate(cog_settings_t *settings);

/** @brief Validate required fields and references, then replace the committed revision.
 * Revision 1 OpenAI Chat Completions settings accept HTTP and HTTPS base URLs.
 * OpenRouter settings require HTTPS. Commit performs offline validation.
 * Stale drafts return AGAIN; invalid drafts remain repairable. INDETERMINATE
 * requires reopening after a rename whose durability could not be established.
 */
cog_result_t cog_settings_commit(cog_settings_t *settings);
/** @brief Return the offending field from batch staging or commit, or an empty string.
 * @param settings Open editor. The field name is borrowed until the next batch stage, commit or close.
 */
const char *cog_settings_invalid_field(const cog_settings_t *settings);
/** @brief Discard the named draft and restore the latest committed view. */
cog_result_t cog_settings_revert(cog_settings_t *settings);
#ifdef __cplusplus
}
#endif
#endif
