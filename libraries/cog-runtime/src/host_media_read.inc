/* A read selects one committed part in the authenticated root's rendered view.
 * The catalog follows the owner across a native handoff. Clients cannot select
 * a filesystem path, another session, or an unpublished upload by asset ID. */
static cog_result_t host_media_part(cog_cli_host_runtime_t *r, const cog_cli_command_t *cmd,
    const cog_node_data_t *node, cli_wire_writer_t *w)
{
    const cog_message_t *message = node->message;
    size_t count = message ? message->part_count : 0U;
    cog_message_part_t legacy = {.kind = COG_PART_TEXT, .text = node->content, .text_len = node->content_len};
    if (!count && !legacy.text_len) return COG_ERROR_NOT_FOUND;
    const cog_message_part_t *parts = count ? message->parts : &legacy;
    if (!count) count = 1U;
    if (count > UINT16_MAX || cmd->range.part >= count) return COG_ERROR_NOT_FOUND;
    const cog_message_part_t *part = &parts[cmd->range.part];
    const bool text = part->kind == COG_PART_TEXT;
    const uint64_t total = text ? part->text_len : part->byte_size;
    const size_t offset = cmd->range.offset;
    if (offset > total) return COG_ERROR_INVALID_ARG;
    const char *mime = text ? "" : part->mime_type;
    const char *id = text ? "" : part->asset_id;
    const size_t mime_len = strlen(mime), id_len = strlen(id);
    if (mime_len > 63U || id_len > 32U) return COG_ERROR_PROTOCOL;
    cli_wire_bytes(w, "CGM1", 4U);
    cli_wire_put(w, cmd->node_id, 8U); cli_wire_put(w, cmd->range.part, 2U);
    cli_wire_put(w, count, 2U); cli_wire_put(w, (unsigned)part->kind, 1U);
    cli_wire_put(w, total, 8U); cli_wire_put(w, offset, 4U);
    cli_wire_string(w, id, id_len); cli_wire_string(w, mime, mime_len);
    size_t size = cmd->range.limit;
    if (total - offset < size) size = (size_t)(total - offset);
    if (text) cli_wire_bytes(w, part->text + offset, size);
    else if (size) {
        size_t got, stored;
        cog_result_t rc = cog_store_media_read(r->catalog, r->primary_session, id,
            offset, w->bytes + w->used, size, &got, &stored);
        if (rc != COG_OK) return rc;
        if (got != size || stored != total) return COG_ERROR_IO;
        w->used += got;
    }
    return COG_OK;
}

static cog_result_t host_media_read(cog_cli_host_runtime_t *r, const cog_cli_projection_view_t *view,
    const cog_cli_command_t *cmd, cli_command_record_t *record)
{
    size_t index = 0;
    while (index < view->display.item_count && view->display.items[index].node_id != cmd->node_id) ++index;
    if (index == view->display.item_count) return COG_ERROR_NOT_FOUND;
    cog_cli_app_t *primary = r->executors[r->primary_slot].app;
    cog_session_t *saved = NULL;
    cog_store_load_report_t report;
    cog_result_t rc = primary ? COG_OK : cog_store_history_load(r->catalog, r->primary_session, &saved, &report);
    cog_session_snapshot_t snapshot;
    if (rc == COG_OK) rc = cog_session_snapshot_view(primary ? primary->session : saved, &snapshot);
    unsigned char body[COG_CLI_MEDIA_REPLY_BYTES];
    cli_wire_writer_t w = {body, 0, true};
    cli_wire_put(&w, 0U, 4U); cli_wire_put(&w, 2U, 1U);
    cli_wire_put(&w, 0U, 8U); cli_wire_put(&w, 0U, 8U);
    if (rc == COG_OK) {
        rc = COG_ERROR_NOT_FOUND;
        for (size_t i = 0; i < snapshot.node_count; ++i) {
            if (snapshot.nodes[i].node_id != cmd->node_id) continue;
            rc = host_media_part(r, cmd, &snapshot.nodes[i], &w);
            break;
        }
    }
    cog_session_free(saved);
    if (rc == COG_OK) rc = host_result_frame(r, COG_CLI_LANE_COMMAND, record->request_wire,
        body, w.used, &record->reply, &record->result_wire);
    return rc;
}
