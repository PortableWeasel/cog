/* A workspace observer sees original bytes before the tool's (possibly much
 * smaller) terminal capture. Keep a bounded prefix for durable retrieval and
 * a separate rolling tail so the final diagnostic survives a full quota. */
#define TOOL_PREVIEW_BYTES 4096U

static size_t live_tool_limit(const cog_cli_app_t *app)
{
    return app->opts.max_tool_output_bytes < sizeof(app->artifact_tail) ?
        app->opts.max_tool_output_bytes : sizeof(app->artifact_tail);
}

static void capture_tool_bytes(void *user, const void *buffer, size_t bytes)
{
    cog_cli_app_t *app = user;
    const unsigned char *data = buffer;
    size_t left = COG_STORE_TOOL_OUTPUT_BYTES - app->artifact_size;
    size_t keep = bytes < left ? bytes : left;
    memcpy(app->artifact_data + app->artifact_size, data, keep);
    app->artifact_size += keep;
    app->artifact_total = bytes <= SIZE_MAX - app->artifact_total ? app->artifact_total + bytes : SIZE_MAX;
    size_t cap = sizeof(app->artifact_tail);
    if (bytes >= cap) {
        memcpy(app->artifact_tail, data + bytes - cap, cap);
        app->artifact_tail_next = 0;
    } else {
        size_t first = cap - app->artifact_tail_next;
        if (first > bytes) first = bytes;
        memcpy(app->artifact_tail + app->artifact_tail_next, data, first);
        memcpy(app->artifact_tail, data + first, bytes - first);
        app->artifact_tail_next = (app->artifact_tail_next + bytes) % cap;
    }
    if (app->runtime_config.stream_tool_output && app->artifact_total > live_tool_limit(app))
        app->tool_preview_dirty = true;
}

static void copy_tool_tail(const cog_cli_app_t *app, char *destination, size_t bytes)
{
    size_t cap = sizeof(app->artifact_tail);
    size_t start = (app->artifact_tail_next + cap - bytes) % cap;
    size_t first = cap - start;
    if (first > bytes) first = bytes;
    memcpy(destination, app->artifact_tail + start, first);
    memcpy(destination + first, app->artifact_tail, bytes - first);
}

static size_t tool_preview_limit(const cog_cli_app_t *app)
{
    size_t n = app->opts.max_tool_output_bytes, calls = app->call_count ? app->call_count : 1U;
    if (n > TOOL_PREVIEW_BYTES) n = TOOL_PREVIEW_BYTES;
    size_t context = app->opts.max_context_bytes / calls / 8U;
    if (n > context) n = context;
    /* Reserve room for framing, instructions, other histories and siblings.
     * Worst-case JSON escaping consumes six bytes per input byte. The normal
     * exact rendered request admission remains authoritative for the group. */
    uint32_t window = app->opts.model_context_window;
    const cog_endpoint_t *endpoint = app->runtime_config.provider.endpoint;
    const cog_model_t *model = NULL;
    if (endpoint && app->opts.model_id &&
        cog_endpoint_model_lookup(endpoint, app->opts.model_id, &model) == COG_OK)
        window = model->context_window;
    if (window && n > window / calls / 32U) n = window / calls / 32U;
    return n;
}

/* Convert only complete UTF-8 sequences. A split code point and binary/control
 * bytes in a preview are printable replacements. The artifact remains raw. */
static void preview_text(char *text, size_t size)
{
    unsigned char *p = (unsigned char *)text;
    for (size_t i = 0; i < size;) {
        unsigned char c = p[i];
        if (c < 0x80U) {
            if ((c < 32U && c != '\n' && c != '\t' && c != '\r') || c == 127U) p[i] = '?';
            ++i; continue;
        }
        size_t n = c >= 0xc2U && c <= 0xdfU ? 2U : c >= 0xe0U && c <= 0xefU ? 3U :
                   c >= 0xf0U && c <= 0xf4U ? 4U : 0U;
        bool valid = n && n <= size - i;
        for (size_t j = 1U; valid && j < n; ++j) valid = (p[i + j] & 0xc0U) == 0x80U;
        if (valid) valid = !(c == 0xe0U && p[i+1U] < 0xa0U) && !(c == 0xedU && p[i+1U] >= 0xa0U) &&
                           !(c == 0xf0U && p[i+1U] < 0x90U) && !(c == 0xf4U && p[i+1U] >= 0x90U);
        if (valid) i += n;
        else p[i++] = '?';
    }
}

static cog_result_t summarize_tool_output(cog_cli_app_t *app, const char *output,
    size_t length, bool streamed, bool source_truncated, size_t limit,
    char *preview, size_t *preview_size)
{
    size_t total = streamed ? app->artifact_total : length;
    const void *data = streamed ? (const void *)app->artifact_data : (const void *)output;
    size_t retained = streamed ? app->artifact_size : length;
    if (retained > COG_STORE_TOOL_OUTPUT_BYTES) retained = COG_STORE_TOOL_OUTPUT_BYTES;
    uint64_t node = cog_node_data(app->assistant)->node_id;
    cog_result_t rc = app->store && retained ? cog_store_tool_output_save(app->store,
        cog_session_id(app->session), node, app->tool_index, data, retained) : COG_ERROR_UNSUPPORTED;
    if (rc == COG_ERROR_AGAIN) return rc;
    char ref[80];
    if (rc == COG_OK) {
        (void)snprintf(ref, sizeof(ref), "tool-%" PRIu64 "-%zu", node, app->tool_index);
    } else {
        (void)snprintf(ref, sizeof(ref), "unavailable(%s)", cog_cli_result_name(rc));
        retained = 0;
    }
    int n = snprintf(preview, 192U, "artifact=%s; bytes%s=%zu; retained=%zu; full=%s\n",
        ref, source_truncated && !streamed ? "_at_least" : "", total, retained,
        rc == COG_OK && retained == total && (streamed || !source_truncated) ? "true" : "false");
    if (n < 0 || (size_t)n >= 192U) return COG_ERROR_LIMIT;
    size_t at = (size_t)n;
    size_t shown = total < limit ? total : limit;
    size_t head = (shown + 1U) / 2U, tail = shown - head;
    memcpy(preview + at, data, head);
    preview_text(preview + at, head);
    at += head;
    static const char omitted[] = "\n[output omitted]\n";
    if (total > shown || source_truncated) {
        memcpy(preview + at, omitted, sizeof(omitted)-1U);
        at += sizeof(omitted)-1U;
    }
    if (streamed && tail) {
        copy_tool_tail(app, preview + at, tail);
    } else if (tail) memcpy(preview + at, output + length - tail, tail);
    preview_text(preview + at, tail);
    *preview_size = at + tail;
    return COG_OK;
}
