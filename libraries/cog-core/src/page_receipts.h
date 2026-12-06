/** @file page_receipts.h @brief Internal sequence map carried by each sealed checkpoint. */
#ifndef COG_PAGE_RECEIPTS_H
#define COG_PAGE_RECEIPTS_H
#include "session_internal.h"
#include <cog/session_pages.h>
typedef struct page_receipts {
    const unsigned char *ids;
    size_t count;
    uint64_t high, user;
} page_receipts_t;
cog_result_t page_receipts_read(const cog_session_context_t *contexts, size_t count, size_t rows, page_receipts_t *out);
bool page_event_content_equal(const cog_turn_event_t *a, const cog_turn_event_t *b);
uint64_t page_receipt_at(const page_receipts_t *map, size_t index);
cog_result_t page_receipts_install(const cog_session_snapshot_t *source, const cog_session_t *live,
                                   cog_session_snapshot_t *next, cog_session_context_t **records, unsigned char **bytes);
cog_result_t page_receipt_admit(cog_session_t *s, uint64_t branch, const cog_turn_event_t *e,
                                uint64_t *sequence, bool history_checked, bool restoring);
#endif
