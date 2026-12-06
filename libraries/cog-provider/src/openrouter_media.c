/** @file openrouter_media.c @brief Bounded inline Chat Completions media codec. */
#include "openrouter_internal.h"
#include <string.h>

typedef struct media_format {
    cog_part_kind_t kind;
    const char *mime;
    const char *audio_format;
    cog_model_capability_t input;
} media_format;

static const media_format formats[] = {
    {COG_PART_IMAGE, "image/png", NULL, COG_MODEL_CAPABILITY_VISION},
    {COG_PART_IMAGE, "image/jpeg", NULL, COG_MODEL_CAPABILITY_VISION},
    {COG_PART_IMAGE, "image/webp", NULL, COG_MODEL_CAPABILITY_VISION},
    {COG_PART_AUDIO, "audio/wav", "wav", COG_MODEL_CAPABILITY_AUDIO_INPUT},
    {COG_PART_AUDIO, "audio/mpeg", "mp3", COG_MODEL_CAPABILITY_AUDIO_INPUT},
    {COG_PART_VIDEO, "video/mp4", NULL, COG_MODEL_CAPABILITY_VIDEO_INPUT},
    {COG_PART_VIDEO, "video/webm", NULL, COG_MODEL_CAPABILITY_VIDEO_INPUT}
};

static const media_format *find_format(cog_part_kind_t kind, const char *mime)
{
    for (size_t i = 0; i < sizeof(formats) / sizeof(formats[0]); ++i)
        if (kind == formats[i].kind && !strcmp(mime, formats[i].mime))
            return &formats[i];
    return NULL;
}

cog_result_t or_media_compatibility(const or_provider *p, const cog_provider_request_t *request,
                                    const cog_model_t *model)
{
    const uint32_t output_flags = COG_MODEL_CAPABILITY_TEXT_OUTPUT | COG_MODEL_CAPABILITY_IMAGE_OUTPUT |
                                  COG_MODEL_CAPABILITY_AUDIO_OUTPUT | COG_MODEL_CAPABILITY_VIDEO_OUTPUT;
    uint32_t available = model->capabilities & output_flags;
    if (!(model->capabilities & COG_MODEL_OUTPUT_KNOWN)) available |= COG_MODEL_CAPABILITY_TEXT_OUTPUT;
    uint32_t requested = request->requested_outputs ? request->requested_outputs : COG_MODEL_CAPABILITY_TEXT_OUTPUT;
    uint32_t supported = COG_MODEL_CAPABILITY_TEXT_OUTPUT;
    if (!p->standard) {
        supported |= COG_MODEL_CAPABILITY_IMAGE_OUTPUT;
        if (request->stream && !(requested & COG_MODEL_CAPABILITY_IMAGE_OUTPUT))
            supported |= COG_MODEL_CAPABILITY_AUDIO_OUTPUT;
    }
    if ((requested & available & supported) != requested) return COG_ERROR_UNSUPPORTED;

    for (size_t i = 0; i < request->message_count; ++i) {
        const cog_message_t *message = &request->messages[i];
        bool user_text_allowed = message->role != COG_MESSAGE_ROLE_USER ||
            !(model->capabilities & COG_MODEL_INPUT_KNOWN) || (model->capabilities & COG_MODEL_CAPABILITY_TEXT_INPUT);
        if (message->content_len && !user_text_allowed) return COG_ERROR_UNSUPPORTED;
        for (size_t j = 0; j < message->part_count; ++j) {
            const cog_message_part_t *part = &message->parts[j];
            if (part->kind == COG_PART_TEXT) {
                if (!user_text_allowed) return COG_ERROR_UNSUPPORTED;
                continue;
            }
            const media_format *format = find_format(part->kind, part->mime_type);
            if (!format || !(model->capabilities & format->input) ||
                (p->standard && (message->role != COG_MESSAGE_ROLE_USER || part->kind == COG_PART_VIDEO)) ||
                (message->role != COG_MESSAGE_ROLE_USER && message->role != COG_MESSAGE_ROLE_ASSISTANT) ||
                !request->media_read) return COG_ERROR_UNSUPPORTED;
        }
    }
    return COG_OK;
}

static void encode64(const unsigned char *src, size_t count, char *dst)
{
    static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    for (size_t i = 0; i < count; i += 3U) {
        size_t left = count - i;
        unsigned a = src[i], b = left > 1U ? src[i + 1U] : 0U, c = left > 2U ? src[i + 2U] : 0U;
        *dst++ = alphabet[a >> 2U];
        *dst++ = alphabet[((a & 3U) << 4U) | (b >> 4U)];
        *dst++ = left > 1U ? alphabet[((b & 15U) << 2U) | (c >> 6U)] : '=';
        *dst++ = left > 2U ? alphabet[c & 63U] : '=';
    }
}

/* The caller has already validated the format and all capabilities. Each read
 * batch except the final one contains a multiple of three bytes. The temporary
 * request buffer is reused only after yyjson has copied this part's string. */
static cog_result_t encode_asset(or_provider *p, const cog_provider_request_t *request,
                                 const cog_message_part_t *part, size_t *length)
{
    size_t cap = p->config.limits.request_bytes;
    if (p->body_limit && p->body_limit < cap) cap = p->body_limit;
    size_t prefix = part->kind == COG_PART_AUDIO ? 0U : strlen(part->mime_type) + sizeof("data:;base64,") - 1U;
    if (cap <= prefix || part->byte_size > 3U * ((cap - prefix - 1U) / 4U)) return COG_ERROR_LIMIT;
    if (prefix) {
        memcpy(p->request, "data:", 5U);
        memcpy(p->request + 5U, part->mime_type, strlen(part->mime_type));
        memcpy(p->request + prefix - 8U, ";base64,", 8U);
    }
    size_t used = prefix;
    unsigned char block[3072];
    for (size_t offset = 0; offset < part->byte_size;) {
        size_t need = (size_t)part->byte_size - offset;
        if (need > sizeof(block)) need = sizeof(block);
        size_t got = 0U;
        while (got < need) {
            size_t written = 0U;
            cog_result_t rc = request->media_read(request->media_context, part->asset_id, offset + got,
                                                  block + got, need - got, &written);
            if (rc != COG_OK) return rc;
            if (!written || written > need - got) return COG_ERROR_PROTOCOL;
            got += written;
        }
        encode64(block, need, p->request + used);
        offset += need;
        used += ((need + 2U) / 3U) * 4U;
    }
    size_t trailing = 0U;
    cog_result_t rc = request->media_read(request->media_context, part->asset_id, part->byte_size,
                                          block, 1U, &trailing);
    if (rc != COG_OK) return rc;
    if (trailing) return COG_ERROR_PROTOCOL;
    p->request[used] = '\0';
    *length = used;
    return COG_OK;
}

cog_result_t or_media_content(or_provider *p, const cog_provider_request_t *request,
                              const cog_message_t *message, yyjson_mut_doc *doc, yyjson_mut_val **out)
{
    yyjson_mut_val *parts = yyjson_mut_arr(doc);
    if (!parts) return COG_ERROR_LIMIT;
    for (size_t i = 0; i < message->part_count; ++i) {
        const cog_message_part_t *part = &message->parts[i];
        yyjson_mut_val *object = yyjson_mut_arr_add_obj(doc, parts);
        if (!object) return COG_ERROR_LIMIT;
        if (part->kind == COG_PART_TEXT) {
            if (!yyjson_mut_obj_add_str(doc, object, "type", "text") ||
                !yyjson_mut_obj_add_strncpy(doc, object, "text", part->text, part->text_len)) return COG_ERROR_LIMIT;
            continue;
        }
        size_t encoded;
        cog_result_t rc = encode_asset(p, request, part, &encoded);
        if (rc != COG_OK) return rc;
        const media_format *format = find_format(part->kind, part->mime_type);
        if (!format) return COG_ERROR_UNSUPPORTED;
        const char *key = part->kind == COG_PART_AUDIO ? "input_audio" :
                          part->kind == COG_PART_IMAGE ? "image_url" : "video_url";
        yyjson_mut_val *value = yyjson_mut_obj_add_obj(doc, object, key);
        if (!value || !yyjson_mut_obj_add_str(doc, object, "type", key) ||
            !yyjson_mut_obj_add_strncpy(doc, value, format->audio_format ? "data" : "url", p->request, encoded) ||
            (format->audio_format && !yyjson_mut_obj_add_str(doc, value, "format", format->audio_format)))
            return COG_ERROR_LIMIT;
    }
    *out = parts;
    return COG_OK;
}

static int base64_digit(char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static cog_result_t decode64(const char *src, size_t length, unsigned char *dest,
                             size_t capacity, size_t *written)
{
    if (!length || length % 4U) return COG_ERROR_PROTOCOL;
    size_t used = 0U;
    for (size_t i = 0; i < length; i += 4U) {
        bool pad2 = src[i + 2U] == '=', pad3 = src[i + 3U] == '=';
        int a = base64_digit(src[i]), b = base64_digit(src[i+1U]);
        int c = pad2 ? 0 : base64_digit(src[i+2U]), d = pad3 ? 0 : base64_digit(src[i+3U]);
        if (a < 0 || b < 0 || c < 0 || d < 0 || (pad2 && !pad3) ||
            (pad3 && i + 4U != length) || (pad2 && (b & 15)) || (pad3 && (c & 3)))
            return COG_ERROR_PROTOCOL;
        size_t bytes = pad2 ? 1U : pad3 ? 2U : 3U;
        if (bytes > capacity - used) return COG_ERROR_LIMIT;
        dest[used++] = (unsigned char)((a << 2) | (b >> 4));
        if (!pad2) dest[used++] = (unsigned char)((b << 4) | (c >> 2));
        if (!pad3) dest[used++] = (unsigned char)((c << 6) | d);
    }
    *written = used;
    return COG_OK;
}

/* During a wire turn preflight is unavailable. Its request workspace can
 * safely accumulate decoded PCM, leaving 44 bytes for the final RIFF header.
 * Each frame may contain a fragment of a quartet or an independently padded
 * chunk. Padding is validated by decode64 before any sample is published. */
cog_result_t or_audio_data(or_provider *p, yyjson_val *audio)
{
    yyjson_val *value = yyjson_obj_get(audio, "data");
    yyjson_val *id = yyjson_obj_get(audio, "id");
    yyjson_val *expires = yyjson_obj_get(audio, "expires_at");
    if (!yyjson_is_obj(audio) || (id && !yyjson_is_str(id)) ||
        (expires && !yyjson_is_uint(expires))) return COG_ERROR_PROTOCOL;
    if (!value) return COG_OK;
    const char *src = yyjson_get_str(value);
    if (!src) return COG_ERROR_PROTOCOL;
    const size_t header = 44U, overhead = sizeof("audio/wav") + 1U;
    size_t cap = p->config.limits.retained_delta_bytes;
    if (cap <= overhead) return COG_ERROR_LIMIT;
    cap -= overhead;
    if (cap > p->config.limits.request_bytes) cap = p->config.limits.request_bytes;
    if (cap < header) return COG_ERROR_LIMIT;
    size_t encoded = yyjson_get_len(value);
    for (size_t i = 0; i < encoded; ++i) {
        p->audio_tail[p->audio_tail_size++] = src[i];
        if (p->audio_tail_size < 4U) continue;
        if (p->audio_tail[3] == '=' && i+1U < encoded) return COG_ERROR_PROTOCOL;
        size_t used;
        cog_result_t rc = decode64(p->audio_tail, 4U,
            (unsigned char *)p->preflight_request + header + p->pcm_bytes,
            cap - header - p->pcm_bytes, &used);
        if (rc != COG_OK) return rc;
        p->pcm_bytes += used;
        p->audio_tail_size = 0;
    }
    return COG_OK;
}

static void put_le32(unsigned char *dst, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i) dst[i] = (unsigned char)(value >> (8U * i));
}

cog_result_t or_finish_audio(or_provider *p)
{
    if (p->audio_tail_size || !p->pcm_bytes || (p->pcm_bytes & 1U)) return COG_ERROR_PROTOCOL;
    if (p->pcm_bytes > UINT32_MAX - 36U) return COG_ERROR_LIMIT;
    unsigned char *wav = (unsigned char *)p->preflight_request;
    memcpy(wav, "RIFF", 4U);
    put_le32(wav + 4U, (uint32_t)p->pcm_bytes + 36U);
    memcpy(wav + 8U, "WAVEfmt ", 8U);
    put_le32(wav + 16U, 16U);
    put_le32(wav + 20U, 0x00010001U); /* PCM, one channel. */
    put_le32(wav + 24U, 24000U);
    put_le32(wav + 28U, 48000U);
    put_le32(wav + 32U, 0x00100002U); /* Two-byte blocks, sixteen bits/sample. */
    memcpy(wav + 36U, "data", 4U);
    put_le32(wav + 40U, (uint32_t)p->pcm_bytes);
    p->audio_pending = true;
    return COG_OK;
}

static const char *image_mime(const unsigned char *data, size_t size)
{
    if (size >= 8U && !memcmp(data, "\211PNG\r\n\032\n", 8U)) return "image/png";
    if (size >= 3U && data[0] == 0xffU && data[1] == 0xd8U && data[2] == 0xffU) return "image/jpeg";
    if (size >= 12U && !memcmp(data, "RIFF", 4U) && !memcmp(data+8U, "WEBP", 4U)) return "image/webp";
    return NULL;
}

cog_result_t or_emit_image(or_provider *p)
{
    if (!p->image_doc || p->item_ready) return COG_OK;
    yyjson_val *image = yyjson_arr_iter_next(&p->image_iter);
    yyjson_val *type = yyjson_obj_get(image, "type");
    yyjson_val *url = yyjson_obj_get(yyjson_obj_get(image, "image_url"), "url");
    if ((type && !yyjson_equals_str(type, "image_url")) || !yyjson_is_str(url))
        return COG_ERROR_PROTOCOL;
    const char *data = yyjson_get_str(url);
    size_t length = yyjson_get_len(url);
    if (length < 5U || memcmp(data, "data:", 5U)) return COG_ERROR_UNSUPPORTED;
    const char *comma = memchr(data, ',', length);
    if (!comma || comma - data <= 12 || memcmp(comma - 7, ";base64", 7U)) return COG_ERROR_PROTOCOL;
    size_t mime_size = (size_t)(comma - data) - 12U;
    size_t prefix = (size_t)(comma + 1 - data);
    size_t bytes;
    /* line is idle while a decoded frame is being drained. */
    cog_result_t rc = decode64(data + prefix, length - prefix, (unsigned char *)p->line,
                               p->config.limits.max_frame_bytes, &bytes);
    if (rc != COG_OK) return rc;
    const char *mime = image_mime((const unsigned char *)p->line, bytes);
    if (!mime || strlen(mime) != mime_size || memcmp(data + 5U, mime, mime_size)) return COG_ERROR_PROTOCOL;
    cog_provider_delta_t item = {.kind = COG_PROVIDER_DELTA_MEDIA, .data = p->line,
                                 .data_len = bytes, .media_type = mime};
    rc = or_emit(p, &item);
    if (!yyjson_arr_iter_has_next(&p->image_iter)) {
        yyjson_doc_free(p->image_doc);
        p->image_doc = NULL;
    }
    return rc;
}
