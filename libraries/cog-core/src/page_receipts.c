/** @file page_receipts.c @brief Preserve admission identities across resident page rotations. */
#include "page_receipts.h"
#include <stdlib.h>
#include <string.h>
bool page_event_content_equal(const cog_turn_event_t *a, const cog_turn_event_t *b)
{
    if (a->part_count != b->part_count || a->requested_outputs != b->requested_outputs ||
        a->text_bytes != b->text_bytes || (a->text_bytes && memcmp(a->text, b->text, a->text_bytes)))
        return false;
    for (size_t i = 0; i < a->part_count; ++i) {
        const cog_message_part_t *x = &a->parts[i], *y = &b->parts[i];
        if (x->kind != y->kind || x->byte_size != y->byte_size || x->text_len != y->text_len) return false;
        if (x->kind == COG_PART_TEXT) {
            if (memcmp(x->text, y->text, x->text_len)) return false;
        } else if (strcmp(x->mime_type, y->mime_type) || strcmp(x->asset_id, y->asset_id)) return false;
    }
    return true;
}
static uint64_t read64(const unsigned char *p)
{
    uint64_t n = 0;
    for (unsigned i = 0; i < 8; ++i) n = (n << 8) | p[i];
    return n;
}
static void write64(unsigned char *p, uint64_t n)
{
    for (unsigned i = 8; i; --i) { p[i-1U] = (unsigned char)n; n >>= 8; }
}
cog_result_t page_receipts_read(const cog_session_context_t *contexts, size_t count, size_t rows, page_receipts_t *out)
{
    page_receipts_t map = {0};
    for (size_t i = 0; i < count; ++i) {
        const cog_session_context_t *c = &contexts[i];
        if (strcmp(c->namespace_id, COG_PAGE_RECEIPT_NAMESPACE)) continue;
        if (map.ids || c->format != 1 || !c->data || c->data_bytes < 16 || c->data_bytes % 8U)
            return COG_ERROR_PROTOCOL;
        map = (page_receipts_t){c->data + 16, (c->data_bytes-16U)/8U, read64(c->data), read64(c->data+8)};
        if (map.count > rows || rows-map.count > UINT64_MAX-map.high) return COG_ERROR_PROTOCOL;
        uint64_t last = 0;
        for (size_t j = 0; j < map.count; ++j) {
            uint64_t id = read64(map.ids + j*8U);
            if (id <= last || id > map.high) return COG_ERROR_PROTOCOL;
            last = id;
        }
    }
    *out = map;
    return COG_OK;
}
uint64_t page_receipt_at(const page_receipts_t *map, size_t index)
{
    return index < map->count ? read64(map->ids + index*8U) : map->high + (index-map->count) + 1U;
}
cog_result_t cog_session_turn_receipt_limits(const cog_session_t *s, uint64_t *high, uint64_t *user)
{
    if (!s || !high || !user) return COG_ERROR_NULL_PTR;
    page_receipts_t map;
    cog_result_t rc = page_receipts_read(s->contexts, s->context_count, s->turn_event_count, &map);
    if (rc != COG_OK) return rc;
    *high = map.high + (s->turn_event_count - map.count);
    *user = map.user;
    for (size_t i = 0; i < s->turn_event_count; ++i)
        if (s->turn_events[i].event.kind == COG_TURN_USER && s->turn_events[i].event.ordinal > *user)
            *user = s->turn_events[i].event.ordinal;
    return COG_OK;
}
cog_result_t page_receipts_install(const cog_session_snapshot_t *source, const cog_session_t *live,
                                   cog_session_snapshot_t *next, cog_session_context_t **records, unsigned char **bytes)
{
    if (!live->max_turn_events) return COG_OK;
    uint64_t high, user;
    cog_result_t rc = cog_session_turn_receipt_limits(live, &high, &user);
    if (rc != COG_OK || !high) return rc;
    if (next->turn_event_count > (SIZE_MAX-16U)/8U || next->context_high_water == UINT64_MAX ||
        next->context_count >= SIZE_MAX/sizeof(**records)) return COG_ERROR_LIMIT;
    size_t size = 16U + next->turn_event_count*8U;
    *records = calloc(next->context_count+1U, sizeof(**records));
    *bytes = malloc(size);
    if (!*records || !*bytes) return COG_ERROR_NOMEM;
    page_receipts_t map;
    rc = page_receipts_read(source->contexts, source->context_count, source->turn_event_count, &map);
    if (rc != COG_OK) return rc;
    write64(*bytes, high); write64(*bytes+8, user);
    size_t from = 0;
    for (size_t i = 0; i < next->turn_event_count; ++i) {
        const uint64_t node = next->turn_events[i].node_id;
        while (from < source->turn_event_count && source->turn_events[from].node_id != node) ++from;
        if (!node || from == source->turn_event_count) return COG_ERROR_PROTOCOL;
        write64(*bytes+16U+i*8U, page_receipt_at(&map, from++));
    }
    size_t n = 0;
    for (size_t i = 0; i < next->context_count; ++i)
        if (strcmp(next->contexts[i].namespace_id, COG_PAGE_RECEIPT_NAMESPACE))
            (*records)[n++] = next->contexts[i];
    (*records)[n++] = (cog_session_context_t){++next->context_high_water,COG_PAGE_RECEIPT_NAMESPACE,1,*bytes,size};
    next->contexts = *records;
    next->context_count = n;
    return COG_OK;
}
