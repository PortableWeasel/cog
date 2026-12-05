/** @file session_pages.h
 * @brief Bounded resident history and inspection of immutable prior pages.
 */
#ifndef COG_SESSION_PAGES_H
#define COG_SESSION_PAGES_H

#include <cog/session_store.h>

#ifdef __cplusplus
extern "C" {
#endif

#define COG_PAGE_RECEIPT_NAMESPACE "cog.page-receipts"
/** @brief Get the greatest allocated admission sequence and human ordinal,
 * including previously paged rows. Both are zero for a new session. */
cog_result_t cog_session_turn_receipt_limits(const cog_session_t *session, uint64_t *sequence, uint64_t *user_ordinal);
/** @brief Admit with historical duplicate detection. Identical retries return
 * the original sequence and added=false, conflicts return PROTOCOL. The caller
 * saves new admissions before acknowledging producers. Consults the fenced
 * file store for a previously paged key. NULL store is sufficient when the
 * session can establish the answer from its resident evidence. */
cog_result_t cog_store_admit_page_event(cog_store_t *store, cog_session_t *session, uint64_t branch,
    const cog_turn_event_t *event, uint64_t *sequence, bool *added);

/** @brief Archive completed exchanges from a previously summarized branch.
 * covered_nodes are sorted original IDs of whole exchanges represented by the
 * summary. The caller retains summary anchors, tools with outstanding effects,
 * active fork points and protected messages.
 * The caller owns the session exclusively and must be idle, without borrowed
 * nodes, active children, tools or queued input. The store checks its guard and
 * exact source checkpoint before publication. The live session address and all
 * issued IDs are stable. Other borrowed views are invalidated on success.
 * A failed or uncertain publication must be resolved by reopening the store.
 * This operation requires the built-in fenced file backend.
 */
cog_result_t cog_store_page_history(cog_store_t *store, cog_store_owner_guard_t *guard,
                                    cog_session_t *session, const uint64_t *covered_nodes, size_t count);

/** @brief Load the nearest earlier sealed page for inspection.
 * Set before.generation to zero to start from the current head, and pass the
 * returned generation to retrieve the preceding page. NOT_FOUND ends paging.
 * The caller owns the resulting session and releases it with cog_session_free.
 */
cog_result_t cog_store_previous_page(cog_store_t *store, const char *session_id,
                                     cog_store_checkpoint_t before, cog_session_t **out,
                                     cog_store_checkpoint_t *page);

/** @brief Make an archived node resident for an explicit fork. The caller must
 * be idle and hold the matching owner guard. Restores a historical page while
 * preserving issued ID high-water values and sealing the current page. The
 * node is only a fork target; old messages are never resubmitted.
 */
cog_result_t cog_store_restore_fork_page(cog_store_t *store, cog_store_owner_guard_t *guard,
                                         cog_session_t *session, uint64_t node_id);

#ifdef __cplusplus
}
#endif
#endif
