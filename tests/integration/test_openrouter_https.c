/** @file test_openrouter_https.c @brief Real adapter/net, synthetic tool and image turns.
 * Credential enters through stdin only. Emits sanitized usage/outcome, never
 * credential headers, bodies, model text or opaque continuation bytes.
 */
#define _POSIX_C_SOURCE 200809L
#include <cog/openrouter.h>
#include <cog/provider.h>
#include <curl/curl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
static uint64_t monotonic_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0U;
    return (uint64_t)ts.tv_sec * 1000U + (uint64_t)ts.tv_nsec / 1000000U;
}
static const unsigned char image_bytes[] = {
        0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d,
        0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,
        0x08, 0x02, 0x00, 0x00, 0x00, 0x90, 0x77, 0x53, 0xde, 0x00, 0x00, 0x00,
        0x0c, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9c, 0x63, 0x10, 0x54, 0x32, 0x06,
        0x00, 0x00, 0xae, 0x00, 0x67, 0x15, 0x1e, 0xa1, 0x5f, 0x00, 0x00, 0x00,
        0x00, 0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82,
    };
static const char image_id[] = "00000000000000000000000000000001";
static cog_result_t read_image(void *ctx, const char *id, uint64_t offset, void *dst,
                               size_t capacity, size_t *written)
{
    (void)ctx;
    if (strcmp(id, image_id) || offset > sizeof(image_bytes)) return COG_ERROR_INVALID_ARG;
    size_t count = sizeof(image_bytes) - (size_t)offset;
    if (count > capacity) count = capacity;
    memcpy(dst, image_bytes + offset, count);
    *written = count;
    return COG_OK;
}
static cog_result_t drive(cog_provider_t *p, char *id, char *name,
                          char *arguments, char *text, unsigned char *opaque,
                          size_t *opaque_len, cog_usage_t *usage, const char *expected_media, bool *saw_asset)
{
    uint64_t start = monotonic_ms();
    size_t text_len = 0U;
    char storage[65536];
    for (;;)
    {
        uint64_t now = monotonic_ms(), deadline;
        cog_result_t rc = cog_provider_poll(p, now, &deadline);
        if (rc != COG_OK)
            return rc;
        cog_provider_delta_t d;
        size_t required;
        rc = cog_provider_next(p, &d, storage, sizeof(storage), &required);
        if (rc == COG_ERROR_AGAIN)
        {
            if (now - start > 60000U)
            {
                (void)cog_provider_cancel(p);
                return COG_ERROR_TIMEOUT;
            }
            struct timespec pause = {0, 1000000L};
            (void)nanosleep(&pause, NULL);
            continue;
        }
        if (rc != COG_OK)
            return rc;
        if (d.kind == COG_PROVIDER_DELTA_TEXT)
        {
            if (d.data_len >= 8192U - text_len)
                return COG_ERROR_LIMIT;
            memcpy(text + text_len, d.data, d.data_len);
            text_len += d.data_len;
            text[text_len] = '\0';
        }
        if (d.kind == COG_PROVIDER_DELTA_TOOL_BEGIN)
        {
            if (d.tool_index != 0U || strlen(d.tool_call_id) >= 128U ||
                strlen(d.tool_name) >= 128U)
                return COG_ERROR_PROTOCOL;
            strcpy(id, d.tool_call_id);
            strcpy(name, d.tool_name);
        }
        if (d.kind == COG_PROVIDER_DELTA_TOOL_ARGUMENTS)
        {
            if (d.data_len >= 8192U)
                return COG_ERROR_LIMIT;
            memcpy(arguments, d.data, d.data_len);
            arguments[d.data_len] = '\0';
        }
        if (d.kind == COG_PROVIDER_DELTA_OPAQUE)
        {
            if (d.opaque.size > 32768U)
                return COG_ERROR_LIMIT;
            memcpy(opaque, d.opaque.data, d.opaque.size);
            *opaque_len = d.opaque.size;
        }
        if (d.kind == COG_PROVIDER_DELTA_MEDIA) {
            if (!saw_asset || *saw_asset || strcmp(d.media_type, expected_media)) return COG_ERROR_PROTOCOL;
            if (!strcmp(expected_media, "image/png")) {
                if (d.data_len != sizeof(image_bytes) || memcmp(d.data, image_bytes, d.data_len)) return COG_ERROR_PROTOCOL;
            } else {
                static const unsigned char samples[] = {0,1,2,255};
                if (d.data_len != 48U || memcmp(d.data, "RIFF", 4U) ||
                    memcmp(d.data + 8U, "WAVE", 4U) || memcmp(d.data + 44U, samples, sizeof(samples))) return COG_ERROR_PROTOCOL;
            }
            *saw_asset = true;
        }
        if (d.kind == COG_PROVIDER_DELTA_USAGE)
            *usage = d.usage;
        if (d.kind == COG_PROVIDER_DELTA_FINISH)
            return d.outcome == COG_OK &&
                           (d.finish_reason == COG_FINISH_REASON_STOP ||
                            d.finish_reason == COG_FINISH_REASON_TOOL_CALLS)
                       ? COG_OK
                   : d.outcome == COG_OK ? COG_ERROR_PROTOCOL
                                         : d.outcome;
    }
}
int main(void)
{
    char key[4096];
    if (fgets(key, sizeof(key), stdin) == NULL)
        return 2;
    key[strcspn(key, "\r\n")] = '\0';
    const char *url = getenv("COG_PROVIDER_TEST_URL");
    if (url == NULL)
        return 2;
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK)
        return 2;
    cog_net_config_t nc = {.host_runtime_initialized = true,
                           .dependency_memory =
                               COG_NET_DEPENDENCY_MEMORY_DYNAMIC,
                           .ca_bundle = getenv("COG_NET_TEST_CA"),
                           .max_request_bytes = 262144U,
                           .chunk_bytes = 16384U,
                           .chunks_per_request = 8U};
    cog_net_ctx_t *net = NULL;
    cog_result_t rc = cog_net_new(&net, &nc);
    if (rc != COG_OK)
    {
        printf("transport-admission outcome=%d\n", (int)rc);
        curl_global_cleanup();
        return 3;
    }
    cog_openrouter_config_t config = {
        .net = net,
        .limits = {.request_bytes = 131072U,
                   .parser_bytes = 1048576U,
                   .writer_bytes = 2097152U,
                   .max_json_depth = 32U,
                   .max_frame_bytes = 65536U,
                   .retained_delta_bytes = 65536U,
                   .retained_delta_count = 1U,
                   .max_text_bytes = 65536U,
                   .max_tool_calls = 4U,
                   .max_tool_id_bytes = 128U,
                   .max_tool_name_bytes = 128U,
                   .max_tool_arguments_bytes = 8192U,
                   .max_opaque_bytes = 32768U},
        .service_quantum = 4U};
    cog_model_t model = {.id = "deepseek/deepseek-v4-flash-0731",
                         .context_window = 1048576U,
                         .capabilities = COG_MODEL_CAPABILITY_STREAMING |
                                         COG_MODEL_CAPABILITY_TOOLS | COG_MODEL_CAPABILITY_VISION | COG_MODEL_CAPABILITY_IMAGE_OUTPUT | COG_MODEL_CAPABILITY_AUDIO_OUTPUT};
    cog_model_table_t models = {&model, 1U};
    cog_endpoint_t endpoint = {.name = "openrouter",
                               .base_url = url,
                               .api_key = key,
                               .vtable = &cog_openrouter_provider_vtable,
                               .models = &models,
                               .implementation_config = &config,
                               .generation = 1U};
    cog_provider_t *p = NULL;
    rc = cog_provider_connect(&endpoint, &p);
    static const char tools[] =
        "[{\"type\":\"function\",\"function\":{\"name\":\"echo\","
        "\"description\":"
        "\"Returns supplied value "
        "unchanged\",\"parameters\":{\"type\":\"object\",\"properties\":{"
        "\"value\":{\"type\":\"string\"}},\"required\":[\"value\"],"
        "\"additionalProperties\":false}}}]";
    static const char prompt[] =
        "Call echo exactly once with value WIRE_OK. "
        "After the tool result, reply exactly WIRE_OK.";
    cog_message_t messages[4] = {{.role = COG_MESSAGE_ROLE_USER,
                                  .content = prompt,
                                  .content_len = sizeof(prompt) - 1U}};
    cog_provider_request_t request = {.model_id = model.id,
                                      .messages = messages,
                                      .message_count = 1U,
                                      .stream = true,
                                      .max_tokens = 512U,
                                      .tools_json = tools,
                                      .tools_json_len = sizeof(tools) - 1U,
                                      .configuration_generation = 1U};
    char id[128] = {0}, name[128] = {0}, arguments[8192] = {0},
         text[8192] = {0};
    unsigned char opaque[32768];
    size_t opaque_len = 0U;
    cog_usage_t usage = {0};
    if (rc == COG_OK)
        rc = cog_provider_send(p, &request);
    if (rc == COG_OK)
        rc = drive(p, id, name, arguments, text, opaque, &opaque_len, &usage, NULL, NULL);
    printf("synthetic-tool outcome=%d tokens_known=%d input=%llu output=%llu "
           "cost_known=%d cost=%.9f\n",
           (int)rc, (int)usage.tokens_known,
           (unsigned long long)usage.input_tokens,
           (unsigned long long)usage.output_tokens, (int)usage.cost_known,
           usage.cost);
    if (rc == COG_OK && (id[0] == '\0' || strcmp(name, "echo") != 0))
        rc = COG_ERROR_PROTOCOL;
    cog_message_tool_call_t call = {id, name, arguments, strlen(arguments)};
    cog_message_opaque_t continuation = {"openrouter.chat-completions",
                                         "json-v1", opaque, opaque_len};
    if (rc == COG_OK)
    {
        messages[1] =
            (cog_message_t){.role = COG_MESSAGE_ROLE_ASSISTANT,
                            .content = text,
                            .content_len = strlen(text),
                            .tool_calls = &call,
                            .tool_call_count = 1U,
                            .opaque = opaque_len != 0U ? &continuation : NULL,
                            .opaque_count = opaque_len != 0U ? 1U : 0U};
        /* Validate the real adapter's staged prefix before a result exists.
         * The offline fixture admits exactly two wire turns, so an accidental
         * preflight send/service cannot hide behind a scripted provider. */
        request.message_count = 2U;
        size_t active_before = cog_net_active_count(net);
        rc = cog_provider_preflight(p, &request, COG_PROVIDER_PREFLIGHT_PENDING_TOOLS);
        if (rc != COG_OK || cog_net_active_count(net) != active_before)
        {
            if (rc == COG_OK) rc = COG_ERROR_INVALID_STATE;
            goto cleanup;
        }
        messages[2] = (cog_message_t){.role = COG_MESSAGE_ROLE_TOOL,
                                      .content = "WIRE_OK",
                                      .content_len = 7U,
                                      .tool_call_id = id};
        request.message_count = 3U;
        request.tools_json = NULL;
        request.tools_json_len = 0U;
        rc = cog_provider_send(p, &request);
        if (rc == COG_OK)
        {
            id[0] = name[0] = arguments[0] = text[0] = '\0';
            opaque_len = 0U;
            usage = (cog_usage_t){0};
            rc = drive(p, id, name, arguments, text, opaque, &opaque_len,
                       &usage, NULL, NULL);
        }
        printf("synthetic-answer outcome=%d tokens_known=%d input=%llu "
               "output=%llu "
               "cost_known=%d cost=%.9f\n",
               (int)rc, (int)usage.tokens_known,
               (unsigned long long)usage.input_tokens,
               (unsigned long long)usage.output_tokens, (int)usage.cost_known,
               usage.cost);
        if (rc == COG_OK && (id[0] != '\0' || strstr(text, "WIRE_OK") == NULL))
            rc = COG_ERROR_PROTOCOL;
    }
    if (rc == COG_OK) {
        cog_message_part_t parts[] = {
            {.kind = COG_PART_TEXT, .text = "Return this image", .text_len = 17U},
            {.kind = COG_PART_IMAGE, .asset_id = image_id, .byte_size = sizeof(image_bytes), .mime_type = "image/png"}
        };
        messages[0] = (cog_message_t){.role = COG_MESSAGE_ROLE_USER, .parts = parts, .part_count = 2U};
        request.message_count = 1U;
        request.requested_outputs = COG_MODEL_CAPABILITY_IMAGE_OUTPUT;
        request.media_read = read_image;
        bool saw_image = false;
        rc = cog_provider_send(p, &request);
        if (rc == COG_OK) rc = drive(p, id, name, arguments, text, opaque, &opaque_len, &usage, "image/png", &saw_image);
        if (rc == COG_OK && !saw_image) rc = COG_ERROR_PROTOCOL;
    }
    if (rc == COG_OK) {
        messages[0] = (cog_message_t){.role = COG_MESSAGE_ROLE_USER, .content = "Speak", .content_len = 5U};
        request.requested_outputs = COG_MODEL_CAPABILITY_AUDIO_OUTPUT | COG_MODEL_CAPABILITY_TEXT_OUTPUT;
        bool saw_audio = false;
        text[0] = '\0';
        rc = cog_provider_send(p, &request);
        if (rc == COG_OK) rc = drive(p, id, name, arguments, text, opaque, &opaque_len,
                                      &usage, "audio/wav", &saw_audio);
        if (rc == COG_OK && (!saw_audio || strcmp(text, "Hello"))) rc = COG_ERROR_PROTOCOL;
    }
cleanup:
    (void)cog_provider_disconnect(p);
    cog_net_free(net);
    volatile char *secret = key;
    for (size_t i = 0U; i < sizeof(key); ++i)
        secret[i] = 0;
    curl_global_cleanup();
    return rc == COG_OK ? 0 : 1;
}
