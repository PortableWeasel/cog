/* Render an explicitly requested range only after validating its receipt,
 * requested part and exact byte count. Replayed receipts emit no second page. */
static cog_result_t render_media_range(cog_cli_host_client_t *c, const cli_client_request_t *r,
    cli_wire_reader_t *rd)
{
    const unsigned char *magic = cli_wire_take(rd, 4U);
    uint64_t node = cli_wire_get(rd, 8U);
    size_t index = (size_t)cli_wire_get(rd, 2U), count = (size_t)cli_wire_get(rd, 2U);
    unsigned kind = (unsigned)cli_wire_get(rd, 1U);
    uint64_t bytes = cli_wire_get(rd, 8U), offset = cli_wire_get(rd, 4U);
    size_t id_len, mime_len;
    const char *id = cli_wire_read_string(rd, &id_len), *mime = cli_wire_read_string(rd, &mime_len);
    if (!rd->valid || memcmp(magic, "CGM1", 4U) || node != r->media_node || index != r->range.part ||
        index >= count || kind > COG_PART_VIDEO || offset != r->range.offset || offset > bytes) return COG_ERROR_PROTOCOL;
    if (kind == COG_PART_TEXT ? (id_len || mime_len) : (id_len != 32U || !mime_len || mime_len > 63U))
        return COG_ERROR_PROTOCOL;
    size_t returned = rd->length - rd->used;
    if (returned != (bytes-offset < r->range.limit ? bytes-offset : r->range.limit)) return COG_ERROR_PROTOCOL;
    static const char *const kinds[] = {"text","image","audio","video"};
    c->render_length = 0;
    if (!format(c, "{\"type\":\"media-part\",\"input\":\"%" PRIu64 "\",\"node\":\"%" PRIu64
        "\",\"part\":%zu,\"count\":%zu,\"kind\":\"%s\",\"bytes\":%" PRIu64 ",\"offset\":%" PRIu64,
        r->input_serial, node, index, count, kinds[kind], bytes, offset)) return COG_ERROR_LIMIT;
    if (kind != COG_PART_TEXT && (!format(c, ",\"asset\":") || !quoted(c,id,id_len) ||
        !format(c, ",\"mime\":") || !quoted(c,mime,mime_len))) return COG_ERROR_LIMIT;
    if (!format(c, ",\"hex\":\"") || c->render_capacity-c->render_length < 2U*returned+4U) return COG_ERROR_LIMIT;
    static const char hex[] = "0123456789abcdef";
    for (size_t i = rd->used; i < rd->length; ++i) {
        c->render[c->render_length++] = hex[rd->bytes[i] >> 4U];
        c->render[c->render_length++] = hex[rd->bytes[i] & 15U];
    }
    if (!format(c, "\"}\n")) return COG_ERROR_LIMIT;
    return output(c, c->render, c->render_length);
}
