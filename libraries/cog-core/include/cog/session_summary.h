/** @file session_summary.h
 * @brief Branch-scoped summaries of completed exchanges. The original nodes
 * remain inspectable. A summary is conversation data, never an instruction.
 */
#ifndef COG_SESSION_SUMMARY_H
#define COG_SESSION_SUMMARY_H
#include <cog/session.h>
#ifdef __cplusplus
extern "C" {
#endif
#define COG_SUMMARY_NAMESPACE "cog.compaction"
#define COG_SUMMARY_TEXT_BYTES 2048U
#define COG_SUMMARY_REFERENCE_BYTES 512U
typedef struct cog_session_summary {
    uint64_t summary_id, previous_id, first_node_id, last_node_id, message_count;
    const char *text; /**< Borrowed until session reset/free. */
    size_t text_bytes; /**< Combined semantic text and exact reference suffix. */
    size_t reference_bytes; /**< Last bytes of text, generated from verified durable tool artifacts. */
} cog_session_summary_t;
/** @brief Decode one immutable context record. NOT_FOUND denotes a different namespace. */
cog_result_t cog_session_summary_decode(const cog_session_context_t *record, cog_session_summary_t *out);
/** @brief Find the newest coverage ending on tip's ancestor path; NULL selects
 * the active leaf. NOT_FOUND leaves out unchanged. Sibling summaries never apply.
 */
cog_result_t cog_session_summary_view(const cog_session_t *session, const cog_session_node_t *tip,
                                      cog_session_summary_t *out);
/** @brief Append an immutable summary context. Caller supplies cumulative folded
 * message count, first and last original IDs and previous applicable summary ID.
 * No store IO. Save the session checkpoint before dispatching its outgoing view.
 */
cog_result_t cog_session_summary_add(cog_session_t *session, const cog_session_summary_t *summary);
#ifdef __cplusplus
}
#endif
#endif
