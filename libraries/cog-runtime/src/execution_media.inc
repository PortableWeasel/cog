/* Upload tokens belong to one authenticated controller lease and one executor.
 * Command receipts deduplicate retries. Explicit offsets prevent double writes
 * from distinct commands. Only finalized local references enter a message. */
static const char *media_string(yyjson_val *v)
{
    const char *s = yyjson_get_str(v);
    return s && strlen(s) == yyjson_get_len(v) ? s : NULL;
}
static void clear_upload(cli_media_upload_t *upload)
{
    cog_store_media_abort(upload->writer);
    *upload = (cli_media_upload_t){0};
}
static cli_media_upload_t *find_upload(cli_execution_state_t *h, const char *token)
{
    for (size_t i = 0; i < sizeof(h->uploads)/sizeof(h->uploads[0]); ++i)
        if (!strcmp(h->uploads[i].token, token)) return h->uploads + i;
    return NULL;
}
static cog_result_t upload_part(cog_cli_app_t *app, yyjson_val *data, const char *kind)
{
    const char *token = media_string(yyjson_obj_get(data, "upload"));
    if (!token || strlen(token) != 32U || strspn(token, "0123456789abcdef") != 32U) return COG_ERROR_INVALID_ARG;
    cli_media_upload_t *upload = find_upload(app->headless, token);
    const size_t fields = yyjson_obj_size(data);
    if (!strcmp(kind, "media-begin") && fields == 4U) {
        if (upload) return COG_ERROR_INVALID_STATE;
        upload = find_upload(app->headless, "");
        if (!upload) return COG_ERROR_LIMIT;
        const char *mime = media_string(yyjson_obj_get(data, "mime"));
        yyjson_val *size = yyjson_obj_get(data, "bytes");
        if (!mime || strlen(mime) >= sizeof(upload->mime) || !yyjson_is_uint(size) ||
            !yyjson_get_uint(size) || yyjson_get_uint(size) > COG_STORE_MEDIA_MAX_BYTES) return COG_ERROR_INVALID_ARG;
        uint32_t input = !strncmp(mime, "image/", 6U) ? COG_MODEL_CAPABILITY_IMAGE_INPUT :
            !strncmp(mime, "audio/", 6U) ? COG_MODEL_CAPABILITY_AUDIO_INPUT :
            !strncmp(mime, "video/", 6U) ? COG_MODEL_CAPABILITY_VIDEO_INPUT : 0;
        if (!(input & cog_cli_app_media_capabilities(app))) return COG_ERROR_UNSUPPORTED;
        cog_result_t rc = cog_cli_app_media_begin(app, mime, (size_t)yyjson_get_uint(size), &upload->writer);
        if (rc == COG_OK) {
            strcpy(upload->mime, mime); strcpy(upload->token, token);
            upload->bytes = (size_t)yyjson_get_uint(size);
        }
        return rc;
    }
    if (!upload) return COG_ERROR_NOT_FOUND;
    if (!strcmp(kind, "media-abort") && fields == 2U) { clear_upload(upload); return COG_OK; }
    if (!upload->writer) return COG_ERROR_INVALID_STATE;
    if (!strcmp(kind, "media-finish") && fields == 2U) {
        if (upload->received != upload->bytes) return COG_ERROR_INVALID_STATE;
        size_t actual;
        cog_result_t rc = cog_store_media_finish(upload->writer, upload->asset, &actual);
        if (rc == COG_OK) { cog_store_media_abort(upload->writer); upload->writer = NULL; }
        return rc;
    }
    if (strcmp(kind, "media-chunk") || fields != 4U) return COG_ERROR_INVALID_ARG;
    yyjson_val *offset = yyjson_obj_get(data, "offset");
    const char *hex = media_string(yyjson_obj_get(data, "hex"));
    if (!yyjson_is_uint(offset) || yyjson_get_uint(offset) != upload->received || !hex) return COG_ERROR_INVALID_ARG;
    size_t chars = strlen(hex);
    unsigned char bytes[8192];
    if (!chars || chars % 2U || chars / 2U > sizeof(bytes)) return COG_ERROR_INVALID_ARG;
    static const char alphabet[] = "0123456789abcdef";
    for (size_t i = 0U; i < chars; i += 2U) {
        const char *hi = strchr(alphabet, hex[i]), *lo = strchr(alphabet, hex[i+1U]);
        if (!hi || !lo) return COG_ERROR_INVALID_ARG;
        bytes[i/2U] = (unsigned char)((hi - alphabet) * 16 + (lo - alphabet));
    }
    cog_result_t rc = cog_store_media_write(upload->writer, bytes, chars / 2U);
    if (rc == COG_OK) upload->received += chars / 2U;
    return rc;
}
static cog_result_t submit_uploaded(cog_cli_app_t *app, yyjson_val *data)
{
    yyjson_val *array = yyjson_obj_get(data, "parts");
    const char *output = media_string(yyjson_obj_get(data, "output"));
    if (yyjson_obj_size(data) != 3U || !yyjson_is_arr(array) || !output) return COG_ERROR_INVALID_ARG;
    uint32_t requested = cog_model_modality_capability(output, strlen(output), true);
    if (!requested && strcmp(output, "default")) return COG_ERROR_INVALID_ARG;
    cog_message_part_t parts[32] = {0};
    size_t count = yyjson_arr_size(array);
    if (!count || count > sizeof(parts)/sizeof(parts[0])) return COG_ERROR_INVALID_ARG;
    for (size_t i=0; i<count; ++i) {
        yyjson_val *item = yyjson_arr_get(array, i);
        if (yyjson_obj_size(item) != 1U) return COG_ERROR_INVALID_ARG;
        const char *text = media_string(yyjson_obj_get(item, "text"));
        if (text) {
            parts[i] = (cog_message_part_t){.kind=COG_PART_TEXT, .text=text, .text_len=strlen(text)};
        } else {
            const char *token = media_string(yyjson_obj_get(item, "upload"));
            cli_media_upload_t *u = token && *token ? find_upload(app->headless, token) : NULL;
            if (!u || !u->asset[0] || u->writer) return COG_ERROR_NOT_FOUND;
            parts[i] = (cog_message_part_t){.asset_id=u->asset, .byte_size=u->bytes, .mime_type=u->mime,
                .kind=!strncmp(u->mime,"image/",6U) ? COG_PART_IMAGE :
                !strncmp(u->mime,"audio/",6U) ? COG_PART_AUDIO : COG_PART_VIDEO};
        }
    }
    cog_result_t rc = cog_cli_app_submit_parts(app, parts, count, requested, true);
    if (rc == COG_OK)
        for (size_t i=0; i<sizeof(app->headless->uploads)/sizeof(app->headless->uploads[0]); ++i)
            clear_upload(app->headless->uploads + i);
    return rc;
}
static cog_result_t execution_media(cog_cli_app_t *app, uint64_t lease, const cog_cli_command_t *cmd)
{
    if (!lease) return COG_ERROR_DENIED;
    cli_execution_state_t *h = app->headless;
    if (h->upload_lease != lease) {
        for (size_t i=0; i<sizeof(h->uploads)/sizeof(h->uploads[0]); ++i) clear_upload(h->uploads+i);
        h->upload_lease = lease;
    }
    unsigned char scratch[65536];
    yyjson_alc pool;
    if (!yyjson_alc_pool_init(&pool, scratch, sizeof(scratch))) return COG_ERROR_LIMIT;
    yyjson_read_err error;
    yyjson_doc *doc = yyjson_read_opts((char *)cmd->text, cmd->text_len, 0, &pool, &error);
    if (!doc) return error.code == YYJSON_READ_ERROR_MEMORY_ALLOCATION ? COG_ERROR_LIMIT : COG_ERROR_INVALID_ARG;
    yyjson_val *root = yyjson_doc_get_root(doc);
    const char *type = media_string(yyjson_obj_get(root, "type"));
    cog_result_t rc = !type ? COG_ERROR_INVALID_ARG : !strcmp(type, "submit-parts") ?
        submit_uploaded(app, root) : upload_part(app, root, type);
    yyjson_doc_free(doc);
    return rc;
}
