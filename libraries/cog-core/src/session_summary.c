/** @file session_summary.c @brief Durable immutable summaries using the context codec. */
#include "session_internal.h"
#include <cog/session_summary.h>
#include <string.h>

enum { HEADER_V1 = 32, HEADER_V2 = 40 };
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
cog_result_t cog_session_summary_decode(const cog_session_context_t *c, cog_session_summary_t *out)
{
    if (!c || !out || !c->namespace_id) return COG_ERROR_NULL_PTR;
    if (strcmp(c->namespace_id, COG_SUMMARY_NAMESPACE)) return COG_ERROR_NOT_FOUND;
    if (c->format != 1U && c->format != 2U) return COG_ERROR_UNSUPPORTED;
    size_t header = c->format == 1U ? HEADER_V1 : HEADER_V2;
    if (!c->data || c->data_bytes <= header + 1U ||
        c->data_bytes > header + COG_SUMMARY_TEXT_BYTES + COG_SUMMARY_REFERENCE_BYTES + 1U)
        return COG_ERROR_PROTOCOL;
    const unsigned char *p = c->data;
    size_t bytes = c->data_bytes - header - 1U;
    uint64_t refs = c->format == 1U ? 0 : unpack(p + 32U);
    if (refs >= bytes || refs > COG_SUMMARY_REFERENCE_BYTES || bytes - refs > COG_SUMMARY_TEXT_BYTES)
        return COG_ERROR_PROTOCOL;
    const char *text = (const char *)p + header;
    uint64_t prev = unpack(p), first = unpack(p + 8U), last = unpack(p + 16U), count = unpack(p + 24U);
    cog_message_t msg = {.role = COG_MESSAGE_ROLE_ASSISTANT, .content = text, .content_len = bytes};
    if (!first || last < first || !count || count > last - first + 1U || prev >= c->context_id ||
        text[bytes] || memchr(text, 0, bytes) || cog_message_validate(&msg) != COG_OK)
        return COG_ERROR_PROTOCOL;
    *out = (cog_session_summary_t){c->context_id, prev, first, last, count, text, bytes, (size_t)refs};
    return COG_OK;
}
cog_result_t cog_session_summary_view(const cog_session_t *s, const cog_session_node_t *tip,
                                      cog_session_summary_t *out)
{
    if (!s || !out) return COG_ERROR_NULL_PTR;
    if (tip && tip->session != s) return COG_ERROR_INVALID_ARG;
    if (!tip) tip = s->active;
    for (size_t i = s->context_count; i > 0; --i) {
        cog_session_summary_t value;
        cog_result_t rc = cog_session_summary_decode(&s->contexts[i-1U], &value);
        if (rc == COG_ERROR_NOT_FOUND) continue;
        if (rc != COG_OK) return rc;
        const cog_session_node_t *end = ancestor(tip, value.last_node_id);
        if (!end) continue;
        if (!ancestor(end, value.first_node_id)) return COG_ERROR_PROTOCOL;
        *out = value;
        return COG_OK;
    }
    return COG_ERROR_NOT_FOUND;
}
cog_result_t cog_session_summary_add(cog_session_t *s, const cog_session_summary_t *summary)
{
    if (!s || !summary || !summary->text) return COG_ERROR_NULL_PTR;
    if (summary->reference_bytes >= summary->text_bytes || summary->reference_bytes > COG_SUMMARY_REFERENCE_BYTES ||
        summary->text_bytes - summary->reference_bytes > COG_SUMMARY_TEXT_BYTES || !summary->message_count)
        return COG_ERROR_LIMIT;
    const cog_session_node_t *end = ancestor(s->active, summary->last_node_id);
    if (!end || !ancestor(end, summary->first_node_id) || s->context_high_water == UINT64_MAX ||
        summary->message_count > summary->last_node_id - summary->first_node_id + 1U)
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
    unsigned char buf[HEADER_V2 + COG_SUMMARY_TEXT_BYTES + COG_SUMMARY_REFERENCE_BYTES + 1U];
    pack(buf, summary->previous_id); pack(buf + 8U, summary->first_node_id);
    pack(buf + 16U, summary->last_node_id); pack(buf + 24U, summary->message_count);
    pack(buf + 32U, summary->reference_bytes);
    memcpy(buf + HEADER_V2, summary->text, summary->text_bytes);
    buf[HEADER_V2 + summary->text_bytes] = 0;
    cog_session_context_t record = {s->context_high_water + 1U, COG_SUMMARY_NAMESPACE, 2U,
                                    buf, HEADER_V2 + summary->text_bytes + 1U};
    return cog_session_context_add(s, &record);
}
