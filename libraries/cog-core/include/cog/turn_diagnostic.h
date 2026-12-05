/** @file turn_diagnostic.h @brief Sanitized, immutable evidence for one assistant exchange. */
#ifndef COG_TURN_DIAGNOSTIC_H
#define COG_TURN_DIAGNOSTIC_H
#include <cog/session.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef enum cog_turn_outcome {
    COG_TURN_COMPLETED = 1, COG_TURN_TOOL_CALLS, COG_TURN_TRUNCATED, COG_TURN_FILTERED,
    COG_TURN_CANCELLED, COG_TURN_TIMEOUT, COG_TURN_CONTEXT_OVERFLOW, COG_TURN_ERROR,
    COG_TURN_UNCERTAIN
} cog_turn_outcome_t;
typedef enum cog_turn_failure_category {
    COG_TURN_CAUSE_UNKNOWN, COG_TURN_CAUSE_DNS, COG_TURN_CAUSE_TLS, COG_TURN_CAUSE_CONNECT,
    COG_TURN_CAUSE_TIMEOUT, COG_TURN_CAUSE_HTTP, COG_TURN_CAUSE_PROTOCOL,
    COG_TURN_CAUSE_CAPACITY, COG_TURN_CAUSE_CANCELLED, COG_TURN_CAUSE_DEPENDENCY,
    COG_TURN_CAUSE_CONTEXT
} cog_turn_failure_category_t;
typedef struct cog_turn_failure {
    cog_turn_failure_category_t category;
    uint32_t http_status, retry_after_ms; /**< Zero when unavailable. */
    bool known, retryable, replay_safe, output_accepted;
} cog_turn_failure_t;
typedef enum cog_turn_compaction_state {
    COG_COMPACTION_NONE, COG_COMPACTION_RUNNING, COG_COMPACTION_COMPLETED, COG_COMPACTION_FAILED
} cog_turn_compaction_state_t;
typedef struct cog_turn_compaction {
    cog_turn_compaction_state_t state;
    cog_result_t code;
    uint64_t attempt, summary_id, first_node_id, last_node_id, message_count;
} cog_turn_compaction_t;
typedef struct cog_turn_diagnostic {
    cog_turn_outcome_t outcome;
    cog_result_t code;
    cog_turn_failure_t failure, last_retry;
    uint32_t retries;
    bool budget_known, tokenizer, usage_known;
    uint64_t input_tokens, body_bytes, reported_input, reported_output;
    uint32_t context_window, requested_output, allowed_output;
    uint64_t summary_id, first_node_id, last_node_id, message_count;
    cog_turn_compaction_t compaction_event;
} cog_turn_diagnostic_t;
/** @brief Render the compaction lifecycle using the same field types as diagnostics.
 * NONE renders null. required includes the terminating NUL. */
cog_result_t cog_turn_compaction_json(const cog_turn_compaction_t *event, char *out, size_t capacity,
    size_t *required);
/** @brief Append one canonical assistant message and its sanitized evidence atomically.
 * The evidence is excluded from provider replay. The session owns the copy.
 * Existing store versions carry this tagged record in the optional node response
 * field. Neither provider messages, HTTP content nor credentials are stored here. */
cog_result_t cog_session_append_diagnostic(cog_session_t *session,
    const cog_message_t *message, const cog_turn_diagnostic_t *diagnostic, cog_session_node_t **node);
/** @brief Read evidence from a live or restored node. NOT_FOUND for older nodes
 * and raw response data. PROTOCOL for malformed tagged data. Out is unchanged on failure. */
cog_result_t cog_node_turn_diagnostic(const cog_node_data_t *node, cog_turn_diagnostic_t *out);
/** @brief Read saved evidence by node ID. A persisted dispatch marker without a
 * matching assistant returns UNCERTAIN on its input node. It grants no replay. */
cog_result_t cog_snapshot_turn_diagnostic(const cog_session_snapshot_t *snapshot, uint64_t node_id,
    cog_turn_diagnostic_t *out);
/** @brief Write the JSON object shared by the browser bridge and stored history.
 * required includes NUL. An undersized buffer returns OVERFLOW. */
cog_result_t cog_turn_diagnostic_json(const cog_turn_diagnostic_t *diagnostic,
    char *out, size_t capacity, size_t *required);
#ifdef __cplusplus
}
#endif
#endif
