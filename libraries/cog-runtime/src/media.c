/** @file media.c @brief Session-scoped asset access and multimodal turn admission. */
#include "runtime_internal.h"
#include <string.h>
#include <cog/chat_completions.h>
#include <cog/openrouter.h>

uint32_t cli_configuration_media_capabilities(const cog_cli_configuration_t *config)
{
    const cog_cli_options_t *options = cog_cli_configuration_options(config);
    if (!options) return 0;
    const cog_endpoint_t *endpoint = cog_cli_configuration_endpoint(config);
    const cog_provider_vtable_t *adapter;
    uint32_t flags;
    if (endpoint) {
        const cog_model_t *model = NULL;
        if (cog_endpoint_model_lookup(endpoint, options->model_id, &model) != COG_OK) return 0;
        adapter = endpoint->vtable;
        flags = model->capabilities & COG_MODEL_MODALITY_FLAGS;
    } else {
        /* A coordinator mirror has no transport. The worker bootstrap carries
         * this exact contract and model mask when ownership moves to a worker. */
        adapter = options->backend != COG_CLI_BACKEND_REAL ? &cog_mock_provider_vtable :
            options->endpoint_name && !strcmp(options->endpoint_name, "openai.chat-completions")
            ? &cog_chat_completions_provider_vtable : &cog_openrouter_provider_vtable;
        flags = options->model_modalities;
    }
    if (adapter == &cog_mock_provider_vtable || adapter == &cog_mock_delta_provider_vtable) {
        if (!(flags & COG_MODEL_INPUT_KNOWN))
            flags |= COG_MODEL_INPUT_KNOWN | COG_MODEL_CAPABILITY_TEXT_INPUT | COG_MODEL_CAPABILITY_IMAGE_INPUT |
                     COG_MODEL_CAPABILITY_AUDIO_INPUT | COG_MODEL_CAPABILITY_VIDEO_INPUT;
        if (!(flags & COG_MODEL_OUTPUT_KNOWN))
            flags |= COG_MODEL_OUTPUT_KNOWN | COG_MODEL_CAPABILITY_TEXT_OUTPUT | COG_MODEL_CAPABILITY_IMAGE_OUTPUT |
                     COG_MODEL_CAPABILITY_AUDIO_OUTPUT | COG_MODEL_CAPABILITY_VIDEO_OUTPUT;
        return flags;
    }
    if (!(flags & COG_MODEL_INPUT_KNOWN)) flags |= COG_MODEL_CAPABILITY_TEXT_INPUT;
    if (!(flags & COG_MODEL_OUTPUT_KNOWN)) flags |= COG_MODEL_CAPABILITY_TEXT_OUTPUT;
    if (adapter == &cog_chat_completions_provider_vtable)
        flags &= ~(uint32_t)(COG_MODEL_CAPABILITY_VIDEO_INPUT | COG_MODEL_CAPABILITY_IMAGE_OUTPUT |
                             COG_MODEL_CAPABILITY_AUDIO_OUTPUT | COG_MODEL_CAPABILITY_VIDEO_OUTPUT);
    else if (adapter == &cog_openrouter_provider_vtable)
        flags &= ~(uint32_t)COG_MODEL_CAPABILITY_VIDEO_OUTPUT;
    else flags &= ~(uint32_t)COG_MODEL_MEDIA_CAPABILITIES;
    return flags;
}

uint32_t cog_cli_app_media_capabilities(const cog_cli_app_t *app)
{
    return app && app->provider ? cli_configuration_media_capabilities(app->configuration) : 0;
}

static cog_store_t *asset_store(cog_cli_app_t *app)
{
    return app->store ? app->store : app->transient_media;
}

cog_result_t cog_cli_app_media_begin(cog_cli_app_t *app, const char *mime,
    size_t max_bytes, cog_media_writer_t **out)
{
    if (!out) return COG_ERROR_NULL_PTR;
    *out = NULL;
    if (!app || !mime) return COG_ERROR_NULL_PTR;
    if (!app->session || app->shutdown || app->recovery || cog_cli_metadata(app) ||
        (app->runtime_owner && app->runtime_owner->offline)) return COG_ERROR_INVALID_STATE;
    if (!asset_store(app)) {
        const cog_store_config_t transient = {.backend = &cog_store_null_backend};
        cog_result_t rc = cog_store_new(&app->transient_media, &transient);
        if (rc != COG_OK) return rc;
    }
    return cog_store_media_begin(asset_store(app), cog_session_id(app->session), mime, max_bytes, out);
}

cog_result_t cog_cli_app_media_read(cog_cli_app_t *app, const char *id, size_t offset,
    void *buffer, size_t capacity, size_t *written, size_t *total)
{
    if (!app || !id || !written || !total || (!buffer && capacity)) return COG_ERROR_NULL_PTR;
    if (!app->session) return COG_ERROR_INVALID_STATE;
    if (!asset_store(app)) return COG_ERROR_NOT_FOUND;
    return cog_store_media_read(asset_store(app), cog_session_id(app->session), id,
        offset, buffer, capacity, written, total);
}

cog_result_t cog_runtime_media_begin(cog_runtime_t *r, const char *mime, size_t maximum,
    cog_media_writer_t **out)
{
    if (!r) return COG_ERROR_NULL_PTR;
    if (r->offline || r->shutdown) return COG_ERROR_INVALID_STATE;
    return cog_cli_app_media_begin(r->app, mime, maximum, out);
}
cog_result_t cog_runtime_media_read(cog_runtime_t *r, const char *id, size_t offset,
    void *buffer, size_t capacity, size_t *written, size_t *total)
{
    return r ? cog_cli_app_media_read(r->app, id, offset, buffer, capacity, written, total) : COG_ERROR_NULL_PTR;
}

static cog_result_t provider_read(void *context, const char *id, uint64_t offset,
    void *buffer, size_t capacity, size_t *written)
{
    size_t total;
    if (offset > SIZE_MAX) return COG_ERROR_LIMIT;
    return cog_cli_app_media_read(context, id, (size_t)offset, buffer, capacity, written, &total);
}

cog_result_t cli_media_check(cog_cli_app_t *app, const cog_message_t *m)
{
    for (size_t i = 0; i < m->part_count; ++i) {
        const cog_message_part_t *part = &m->parts[i];
        if (part->kind == COG_PART_TEXT) continue;
        if (!asset_store(app)) return COG_ERROR_NOT_FOUND;
        const char *mime;
        size_t bytes;
        cog_result_t rc = cog_store_media_info(asset_store(app), cog_session_id(app->session),
            part->asset_id, &mime, &bytes);
        if (rc != COG_OK) return rc;
        if (bytes != part->byte_size || strcmp(mime, part->mime_type)) return COG_ERROR_PROTOCOL;
    }
    return COG_OK;
}

cog_result_t cli_media_request(cog_cli_app_t *app, cog_provider_request_t *request)
{
    for (size_t i = 0; i < request->message_count; ++i) {
        const cog_message_t *m = &request->messages[i];
        if (m->role == COG_MESSAGE_ROLE_USER) request->requested_outputs = m->requested_outputs;
        if (!m->part_count) continue;
        cog_result_t rc = cli_media_check(app, m);
        if (rc != COG_OK) return rc;
        request->media_read = provider_read;
        request->media_context = app;
    }
    return COG_OK;
}

cog_result_t cog_cli_app_submit_parts(cog_cli_app_t *app, const cog_message_part_t *parts,
    size_t count, uint32_t outputs, bool queue)
{
    if (!app || !parts) return COG_ERROR_NULL_PTR;
    if (!count) return COG_ERROR_INVALID_ARG;
    if (!app->session || app->shutdown) return COG_ERROR_INVALID_STATE;
    if (app->runtime_owner)
        return cog_runtime_submit_parts(app->runtime_owner, parts, count, outputs, queue);
    if (count > CLI_MEDIA_PARTS) return COG_ERROR_LIMIT;
    const cog_message_t m = {.role=COG_MESSAGE_ROLE_USER, .parts=parts, .part_count=count,
        .requested_outputs=outputs};
    cog_result_t rc = cog_message_validate(&m);
    if (rc == COG_OK) rc = cli_media_check(app, &m);
    return rc == COG_OK ? cli_submit_message(app, &m, queue) : rc;
}

cog_result_t cli_media_text_end(cog_cli_app_t *app)
{
    size_t length = app->text_len - app->media_text_end;
    if (!length) return COG_OK;
    if (app->output_count == CLI_MEDIA_PARTS) return COG_ERROR_LIMIT;
    app->output_parts[app->output_count++] = (cog_message_part_t){.kind=COG_PART_TEXT,
        .text=app->text + app->media_text_end,.text_len=length};
    app->media_text_end = app->text_len;
    return COG_OK;
}

cog_result_t cli_media_delta(cog_cli_app_t *app, const cog_provider_delta_t *delta)
{
    if (!delta->media_type || !delta->data || !delta->data_len) return COG_ERROR_PROTOCOL;
    /* Leave room for text on both sides of the new asset, even if more text
     * arrives only after the last media frame. Publish the descriptor last. */
    size_t before = app->text_len != app->media_text_end ? 1U : 0U;
    if (app->output_count + before + 2U > CLI_MEDIA_PARTS) return COG_ERROR_LIMIT;
    cog_media_writer_t *writer = NULL;
    cog_result_t rc = cog_cli_app_media_begin(app, delta->media_type, delta->data_len, &writer);
    if (rc == COG_OK) rc = cog_store_media_write(writer, delta->data, delta->data_len);
    size_t bytes = 0;
    char *id = app->output_ids[app->output_count + before];
    if (rc == COG_OK) rc = cog_store_media_finish(writer, id, &bytes);
    cog_store_media_abort(writer);
    if (rc != COG_OK) return rc;
    const char *mime;
    rc = cog_store_media_info(asset_store(app), cog_session_id(app->session), id, &mime, &bytes);
    if (rc != COG_OK) return rc;
    rc = cli_media_text_end(app);
    if (rc != COG_OK) return rc;
    cog_part_kind_t kind = !strncmp(mime, "image/", 6) ? COG_PART_IMAGE :
        !strncmp(mime, "audio/", 6) ? COG_PART_AUDIO : COG_PART_VIDEO;
    app->output_parts[app->output_count++] = (cog_message_part_t){
        .kind=kind, .mime_type=mime, .asset_id=id, .byte_size=bytes};
    ++app->display_sequence;
    return COG_OK;
}
