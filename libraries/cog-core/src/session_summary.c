/** @file session_summary.c @brief Durable immutable summaries using the context codec. */
#include "session_internal.h"
#include <cog/session_summary.h>
#include <string.h>

enum { HEADER = 32 };
static uint64_t unpack(const unsigned char *p)
{
    uint64_t n = 0;
    for (unsigned i = 0; i < 8; ++i) n = (n << 8) | p[i];
    return n;
}
static void pack(unsigned char *p, uint64_t n)
{
    for (unsigned i = 8; i; --i) { p[i-1U] = (unsigned char)n; n >>= 8; }
}
static const cog_session_node_t *ancestor(const cog_session_node_t *tip, uint64_t id)
{
    while (tip && tip->data.node_id > id) tip = tip->parent;
    return tip && tip->data.node_id == id ? tip : NULL;
}
cog_result_t cog_session_summary_view(const cog_session_t *s, const cog_session_node_t *tip,
                                      cog_session_summary_t *out)
{
    if (!s || !out) return COG_ERROR_NULL_PTR;
    if (tip && tip->session != s) return COG_ERROR_INVALID_ARG;
    if (!tip) tip = s->active;
    for (size_t i = s->context_count; i > 0; --i) {
        const cog_session_context_t *c = &s->contexts[i-1U];
        if (strcmp(c->namespace_id, COG_SUMMARY_NAMESPACE)) continue;
        if (c->format != 1U) return COG_ERROR_UNSUPPORTED;
        if (c->data_bytes <= HEADER + 1U || c->data_bytes > HEADER + COG_SUMMARY_TEXT_BYTES + 1U)
            return COG_ERROR_PROTOCOL;
        const unsigned char *p = c->data;
        const uint64_t last = unpack(p + 16U);
        const cog_session_node_t *end = ancestor(tip, last);
        if (!end) continue;
        const uint64_t first = unpack(p + 8U), count = unpack(p + 24U), prev = unpack(p);
        size_t bytes = c->data_bytes - HEADER - 1U;
        const char *text = (const char *)p + HEADER;
        if (!count || !ancestor(end, first) || prev >= c->context_id || text[bytes] || memchr(text, 0, bytes))
            return COG_ERROR_PROTOCOL;
        *out = (cog_session_summary_t){c->context_id, prev, first, last, count, text, bytes};
        return COG_OK;
    }
    return COG_ERROR_NOT_FOUND;
}
cog_result_t cog_session_summary_add(cog_session_t *s, const cog_session_summary_t *summary)
{
    if (!s || !summary || !summary->text) return COG_ERROR_NULL_PTR;
    if (!summary->text_bytes || summary->text_bytes > COG_SUMMARY_TEXT_BYTES || !summary->message_count)
        return COG_ERROR_LIMIT;
    const cog_session_node_t *end = ancestor(s->active, summary->last_node_id);
    if (!end || !ancestor(end, summary->first_node_id) || s->context_high_water == UINT64_MAX)
        return COG_ERROR_INVALID_ARG;
    cog_session_summary_t old;
    cog_result_t rc = cog_session_summary_view(s, s->active, &old);
    if (rc != COG_OK && rc != COG_ERROR_NOT_FOUND) return rc;
    if ((rc == COG_OK && (old.summary_id != summary->previous_id ||
         old.first_node_id != summary->first_node_id || old.last_node_id >= summary->last_node_id ||
         old.message_count >= summary->message_count)) || (rc == COG_ERROR_NOT_FOUND && summary->previous_id))
        return COG_ERROR_INVALID_ARG;
    cog_message_t msg = {.role = COG_MESSAGE_ROLE_ASSISTANT, .content = summary->text,
                         .content_len = summary->text_bytes};
    rc = cog_message_validate(&msg);
    if (rc != COG_OK || memchr(summary->text, 0, summary->text_bytes)) return COG_ERROR_INVALID_ARG;
    unsigned char buf[HEADER + COG_SUMMARY_TEXT_BYTES + 1U];
    pack(buf, summary->previous_id); pack(buf + 8U, summary->first_node_id);
    pack(buf + 16U, summary->last_node_id); pack(buf + 24U, summary->message_count);
    memcpy(buf + HEADER, summary->text, summary->text_bytes);
    buf[HEADER + summary->text_bytes] = 0;
    cog_session_context_t record = {s->context_high_water + 1U, COG_SUMMARY_NAMESPACE, 1U,
                                    buf, HEADER + summary->text_bytes + 1U};
    return cog_session_context_add(s, &record);
}
