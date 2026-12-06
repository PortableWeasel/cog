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

static cog_result_t declared_inputs(uint32_t flags, const cog_message_t *message)
{
    if (!(flags & COG_MODEL_INPUT_KNOWN)) return COG_OK;
    if (message->role == COG_MESSAGE_ROLE_USER && message->content_len &&
        !(flags & COG_MODEL_CAPABILITY_TEXT_INPUT)) return COG_ERROR_UNSUPPORTED;
    static const uint32_t modes[] = {COG_MODEL_CAPABILITY_TEXT_INPUT, COG_MODEL_CAPABILITY_IMAGE_INPUT,
        COG_MODEL_CAPABILITY_AUDIO_INPUT, COG_MODEL_CAPABILITY_VIDEO_INPUT};
    for (size_t i = 0; i < message->part_count; ++i) {
        cog_part_kind_t kind = message->parts[i].kind;
        if (kind == COG_PART_TEXT && message->role != COG_MESSAGE_ROLE_USER) continue;
        if (!(flags & modes[kind])) return COG_ERROR_UNSUPPORTED;
    }
    return COG_OK;
}

static cog_result_t declared_outputs(uint32_t flags, uint32_t outputs)
{
    if (!outputs) outputs = COG_OUTPUT_TEXT;
    return !(flags & COG_MODEL_OUTPUT_KNOWN) || (flags & outputs) == outputs ? COG_OK : COG_ERROR_UNSUPPORTED;
}

cog_result_t cli_media_admit_model(cog_cli_app_t *app, const cog_message_t *input)
{
    const cog_cli_configuration_t *configuration = app->future_configuration ?
        app->future_configuration : app->configuration;
    if (app->runtime_owner && app->runtime_owner->future_selection)
        configuration = app->runtime_owner->future_configuration;
    const cog_endpoint_t *endpoint = cog_cli_configuration_endpoint(configuration);
    const cog_cli_options_t *options = cog_cli_configuration_options(configuration);
    const cog_model_t *model;
    if (!endpoint || !options ||
        cog_endpoint_model_lookup(endpoint, options->model_id, &model) != COG_OK) return COG_OK;
    cog_result_t rc = declared_inputs(model->capabilities,input);
    return rc == COG_OK ? declared_outputs(model->capabilities,input->requested_outputs) : rc;
}

void cli_media_idle_output(const cog_endpoint_t *endpoint, cog_provider_request_t *request)
{
    /* Idle preflight still exercises the real encoder. Pick a declared output
     * for image/audio-only offerings, without changing a submitted turn's default. */
    const cog_model_t *model = NULL;
    if (endpoint &&
        cog_endpoint_model_lookup(endpoint, request->model_id, &model) == COG_OK &&
        (model->capabilities & COG_MODEL_OUTPUT_KNOWN) &&
        !(model->capabilities & COG_MODEL_CAPABILITY_TEXT_OUTPUT)) {
        uint32_t outputs = model->capabilities & (COG_OUTPUT_IMAGE | COG_OUTPUT_AUDIO | COG_OUTPUT_VIDEO);
        request->requested_outputs = outputs & (0U - outputs);
    }
}

cog_result_t cli_media_request_for(cog_cli_app_t *app, const cog_endpoint_t *endpoint,
    cog_provider_request_t *request)
{
    const cog_model_t *model = NULL;
    if (endpoint) (void)cog_endpoint_model_lookup(endpoint, request->model_id, &model);
    uint32_t flags = model ? model->capabilities : 0;
    bool open_turn = false;
    bool default_text = false;
    for (size_t i = 0; i < request->message_count; ++i) {
        const cog_message_t *m = &request->messages[i];
        if (m->role == COG_MESSAGE_ROLE_USER) {
            open_turn = true;
            if (m->requested_outputs) request->requested_outputs |= m->requested_outputs;
            else default_text = true;
        } else if (m->role == COG_MESSAGE_ROLE_ASSISTANT && !m->tool_call_count) {
            open_turn = false;
            default_text = false;
            request->requested_outputs = 0;
        }
        cog_result_t rc = declared_inputs(flags,m);
        if (rc != COG_OK) return rc;
        if (!m->part_count) continue;
        rc = cli_media_check(app, m);
        if (rc != COG_OK) return rc;
        request->media_read = provider_read;
        request->media_context = app;
    }
    /* An inbox batch produces one reply. Keep zero on pure legacy text
     * requests, but retain every explicitly requested mode across the batch. */
    if (request->requested_outputs && default_text) request->requested_outputs |= COG_OUTPUT_TEXT;
    if (!open_turn) cli_media_idle_output(endpoint, request);
    return declared_outputs(flags,request->requested_outputs);
}

cog_result_t cli_media_request(cog_cli_app_t *app, cog_provider_request_t *request)
{
    return cli_media_request_for(app, cog_cli_configuration_endpoint(app->configuration), request);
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
    const char *separator = strchr(delta->media_type, '/');
    if (!separator) return COG_ERROR_PROTOCOL;
    uint32_t mode = cog_model_modality_capability(delta->media_type,
        (size_t)(separator - delta->media_type), true);
    if (!mode || !(app->active_requested_outputs & mode)) return COG_ERROR_PROTOCOL;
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

/* Each publication owns every string and descriptor it exposes. The pending
 * bank can be filled by the execution barrier while an SDK view is retained. */
typedef struct media_view_arena {
    char *base;
    size_t used, capacity;
} media_view_arena_t;

static void *view_reserve(media_view_arena_t *arena, size_t bytes, size_t alignment)
{
    size_t padding = (alignment - arena->used % alignment) % alignment;
    if (padding > arena->capacity - arena->used) return NULL;
    size_t start = arena->used + padding;
    if (bytes > arena->capacity - start) return NULL;
    arena->used = start + bytes;
    return arena->base + start;
}

static const char *view_string(media_view_arena_t *arena, const char *src, size_t length)
{
    if (length == SIZE_MAX) return NULL;
    char *copy = view_reserve(arena, length + 1U, 1U);
    if (copy) {
        if (length) memcpy(copy, src, length);
        copy[length] = '\0';
    }
    return copy;
}

static cog_result_t view_parts(media_view_arena_t *arena, cog_runtime_view_item_t *item,
    const cog_message_part_t *parts, size_t count)
{
    if (!count) return COG_OK;
    if (count > SIZE_MAX / sizeof(*parts)) return COG_ERROR_LIMIT;
    cog_message_part_t *copy = view_reserve(arena, count * sizeof(*parts), _Alignof(cog_message_part_t));
    if (!copy) return COG_ERROR_LIMIT;
    for (size_t i = 0; i < count; ++i) {
        copy[i] = parts[i];
        if (copy[i].kind == COG_PART_TEXT) {
            copy[i].text = view_string(arena, parts[i].text, parts[i].text_len);
            if (!copy[i].text) return COG_ERROR_LIMIT;
        } else {
            copy[i].asset_id = view_string(arena, parts[i].asset_id, strlen(parts[i].asset_id));
            copy[i].mime_type = view_string(arena, parts[i].mime_type, strlen(parts[i].mime_type));
            if (!copy[i].asset_id || !copy[i].mime_type) return COG_ERROR_LIMIT;
        }
    }
    item->parts = copy;
    item->part_count = count;
    return COG_OK;
}

void cli_media_capture_view(cog_cli_app_t *app, const cog_cli_display_snapshot_t *source)
{
    cog_runtime_t *runtime = app->runtime_owner;
    cli_media_view_t *frame = &runtime->pending_view;
    size_t id_length = strlen(source->session_id);
    frame->result = COG_ERROR_LIMIT;
    if (id_length > 127U || source->item_count > CLI_NODES + 2U) return;
    media_view_arena_t arena = {.base=frame->storage,
        .capacity=runtime->config.limits.max_view_bytes + id_length + 1U + source->item_count};
    frame->session_id = view_string(&arena, source->session_id, id_length);
    if (!frame->session_id) return;
    const cog_session_node_t *node = cog_session_active(app->session);
    for (size_t i = source->item_count; i > 0; --i) {
        const cog_cli_display_item_t *src = &source->items[i - 1U];
        cog_runtime_view_item_t *item = &frame->items[i - 1U];
        *item = (cog_runtime_view_item_t){.node_id=src->node_id, .role=src->role, .status=src->status,
            .text_bytes=src->text_len, .text=view_string(&arena, src->text, src->text_len)};
        if (!item->text) return;
        if (src->node_id) {
            if (!node || cog_node_data(node)->node_id != src->node_id) {
                frame->result = COG_ERROR_INVALID_STATE;
                return;
            }
            const cog_message_t *message = cog_node_data(node)->message;
            item->requested_outputs = message->requested_outputs;
            if (runtime->config.session.max_turn_events && src->role == COG_MESSAGE_ROLE_USER &&
                message->name && strlen(message->name) < sizeof(item->source))
                memcpy(item->source, message->name, strlen(message->name) + 1U);
            if (view_parts(&arena, item, message->parts, message->part_count) != COG_OK) return;
            node = cog_node_parent(node);
        } else if (src->role == COG_MESSAGE_ROLE_ASSISTANT && app->output_count) {
            cog_message_part_t parts[CLI_MEDIA_PARTS + 1U];
            size_t count = app->output_count;
            memcpy(parts, app->output_parts, count * sizeof(*parts));
            if (app->text_len > app->media_text_end)
                parts[count++] = (cog_message_part_t){.kind=COG_PART_TEXT,
                    .text=app->text + app->media_text_end, .text_len=app->text_len - app->media_text_end};
            if (view_parts(&arena, item, parts, count) != COG_OK) return;
        }
    }
    frame->result = COG_OK;
}
