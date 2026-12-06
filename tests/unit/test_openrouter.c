/** @file test_openrouter.c @brief Actual adapter with controlled retained net
 * I/O. */
#include <assert.h>
#include <cog/openrouter.h>
#include <cog/chat_completions.h>
#include <cog/provider.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Only transport calls are controlled. Real request encoder, framing, parser,
 * turn assembly, capacities and generic dispatch run unchanged. */
static const char *wire;
static size_t wire_len, offset, fragment = 1U;
static uint64_t net_sequence, fixture_now;
static bool released;
static size_t net_calls;
static int response_status = 200;
static cog_result_t terminal_result = COG_OK;
static char captured[131072];
/* Linker wrapping can update these TU-local fields behind libc leaf/builtin
 * assumptions. Observe each wrapper write even in fully optimized tests. */
static volatile size_t allocations, fail_after;
static bool forbid_alloc;
void *__real_malloc(size_t n);
void *__real_calloc(size_t a, size_t b);
void *__real_realloc(void *p, size_t n);
void *__wrap_malloc(size_t n);
void *__wrap_calloc(size_t a, size_t b);
void *__wrap_realloc(void *p, size_t n);
void *__wrap_malloc(size_t n)
{
    ++allocations;
    assert(!forbid_alloc);
    if (fail_after != 0U && --fail_after == 0U)
        return NULL;
    return __real_malloc(n);
}
void *__wrap_calloc(size_t a, size_t b)
{
    ++allocations;
    assert(!forbid_alloc);
    if (fail_after != 0U && --fail_after == 0U)
        return NULL;
    return __real_calloc(a, b);
}
void *__wrap_realloc(void *p, size_t n)
{
    ++allocations;
    assert(!forbid_alloc);
    if (fail_after != 0U && --fail_after == 0U)
        return NULL;
    return __real_realloc(p, n);
}
cog_result_t __wrap_cog_net_request(cog_net_ctx_t *, const char *, const char *,
                                    const char *, const char *, size_t,
                                    cog_request_id_t *);
cog_result_t __wrap_cog_net_service(cog_net_ctx_t *, uint64_t, uint64_t *);
cog_result_t __wrap_cog_net_peek_request(cog_net_ctx_t *, cog_request_id_t,
                                         cog_net_response_t *);
cog_result_t __wrap_cog_net_ack(cog_net_ctx_t *, cog_request_id_t, uint64_t);
cog_result_t __wrap_cog_net_request_release(cog_net_ctx_t *, cog_request_id_t);
cog_result_t __wrap_cog_net_request(cog_net_ctx_t *ctx, const char *method,
                                    const char *url, const char *headers,
                                    const char *body, size_t n,
                                    cog_request_id_t *id)
{
    ++net_calls;
    (void)ctx;
    assert(strcmp(method, "POST") == 0);
    assert(strcmp(url, "https://example.invalid/v1/chat/completions") == 0);
    assert(strstr(headers, "Authorization: Bearer synthetic") != NULL);
    assert(n < sizeof(captured));
    memcpy(captured, body, n);
    captured[n] = '\0';
    *id = 1U;
    offset = 0U;
    net_sequence = 1U;
    released = false;
    return COG_OK;
}
cog_result_t __wrap_cog_net_service(cog_net_ctx_t *ctx, uint64_t now,
                                    uint64_t *deadline)
{
    ++net_calls;
    (void)ctx;
    (void)now;
    *deadline = UINT64_MAX;
    return COG_OK;
}
cog_result_t __wrap_cog_net_peek_request(cog_net_ctx_t *ctx,
                                         cog_request_id_t id,
                                         cog_net_response_t *out)
{
    ++net_calls;
    (void)ctx;
    assert(id == 1U);
    assert(!released);
    size_t n = wire_len - offset;
    if (n > fragment)
        n = fragment;
    *out = (cog_net_response_t){.http_status = response_status,
                                .chunk = wire + offset,
                                .chunk_len = n,
                                .is_complete = n == 0U,
                                .request_id = id,
                                .sequence = net_sequence,
                                .outcome = terminal_result,
                                .error_kind = COG_NET_ERROR_TIMEOUT,
                                .retry_after_ms = 7000U};
    return COG_OK;
}
cog_result_t __wrap_cog_net_ack(cog_net_ctx_t *ctx, cog_request_id_t id,
                                uint64_t seq)
{
    ++net_calls;
    (void)ctx;
    assert(id == 1U);
    assert(seq == net_sequence++);
    size_t n = wire_len - offset;
    if (n > fragment)
        n = fragment;
    offset += n;
    return COG_OK;
}
cog_result_t __wrap_cog_net_request_release(cog_net_ctx_t *ctx,
                                            cog_request_id_t id)
{
    ++net_calls;
    (void)ctx;
    assert(id == 1U);
    assert(!released);
    released = true;
    return COG_OK;
}
static const cog_model_t model = {.id = "test",
                                  .context_window = 4096U,
                                  .capabilities =
                                      COG_MODEL_CAPABILITY_STREAMING |
                                      COG_MODEL_CAPABILITY_TOOLS};
static const cog_model_table_t models = {&model, 1U};
static cog_openrouter_config_t config = {
    .net = (cog_net_ctx_t *)(uintptr_t)1U,
    .limits = {.request_bytes = 131072U,
               .parser_bytes = 524288U,
               .writer_bytes = 1048576U,
               .max_json_depth = 32U,
               .max_frame_bytes = 32768U,
               .retained_delta_bytes = 16384U,
               .retained_delta_count = 1U,
               .max_text_bytes = 65536U,
               .max_tool_calls = 4U,
               .max_tool_id_bytes = 128U,
               .max_tool_name_bytes = 128U,
               .max_tool_arguments_bytes = 8192U,
               .max_opaque_bytes = 8192U},
    .service_quantum = 1U};
static cog_endpoint_t endpoint = {.name = "fixture",
                                  .base_url = "https://example.invalid/v1",
                                  .api_key = "synthetic",
                                  .vtable = &cog_openrouter_provider_vtable,
                                  .models = &models,
                                  .implementation_config = &config,
                                  .generation = 7U};
static cog_provider_request_t request = {.model_id = "test",
                                         .stream = true,
                                         .max_tokens = 512U,
                                         .configuration_generation = 7U};
static cog_provider_t *start(const char *s)
{
    wire = s;
    wire_len = strlen(s);
    fixture_now = 0U;
    cog_provider_t *p = NULL;
    assert(cog_provider_connect(&endpoint, &p) == COG_OK);
    assert(p != NULL);
    forbid_alloc = true;
    assert(cog_provider_send(p, &request) == COG_OK);
    return p;
}
static void stop(cog_provider_t *p)
{
    forbid_alloc = false;
    assert(cog_provider_disconnect(p) == COG_OK);
}
static cog_provider_delta_t obtain(cog_provider_t *p, char *storage, size_t cap)
{
    cog_provider_delta_t d;
    size_t required;
    for (uint64_t now = 0U; now < 100000U; ++now)
    {
        uint64_t deadline;
        assert(cog_provider_poll(p, fixture_now++, &deadline) == COG_OK);
        cog_result_t rc = cog_provider_next(p, &d, storage, cap, &required);
        if (rc == COG_OK)
            return d;
        assert(rc == COG_ERROR_AGAIN);
    }
    assert(false);
    return (cog_provider_delta_t){0};
}
static const char good[] =
    ": heartbeat\r\n\r\n"
    "data: {\r\ndata: \"choices\":[{\"index\":0,\"delta\":{\"content\":\"Hi "
    "café 😀\"}}]}\r\n\r\n"
    "data: "
    "{\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":1,\"id\":"
    "\"call_\",\"type\":\"function\",\"function\":{\"name\":\"edit_\","
    "\"arguments\":\"{\\\"path\\\":\"}},{\"index\":0,\"id\":\"other\","
    "\"function\":{\"name\":\"echo\",\"arguments\":\"{}\"}}]}}]}\n\n"
    "data: "
    "{\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":1,\"id\":"
    "\"7\",\"function\":{\"name\":\"file\",\"arguments\":\"\\\"demo.txt\\\"}\"}"
    "}],\"reasoning_details\":[{\"type\":\"reasoning.text\",\"text\":"
    "\"synthetic \",\"format\":\"test-v1\",\"index\":0}]}}]}\n\n"
    "data: "
    "{\"choices\":[{\"index\":0,\"delta\":{\"reasoning_details\":[{\"type\":"
    "\"reasoning.text\",\"text\":\"opaque "
    "fragments\",\"signature\":\"test-signature\",\"index\":0},{\"type\":"
    "\"reasoning.encrypted\",\"data\":\"opaque\"}]},\"finish_reason\":\"tool_"
    "calls\"}]}\n\n"
    "data: "
    "{\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"tool_calls\"}]"
    ",\"usage\":{\"prompt_tokens\":9,\"completion_tokens\":7,\"cost\":0.01,"
    "\"completion_tokens_details\":{\"reasoning_tokens\":0}}}\n\n"
    "data: [DONE]\n\n";
static void valid(void)
{
    for (size_t f = 1U; f <= strlen(good); f = f < 16U ? f + 1U : f * 2U)
    {
        fragment = f;
        cog_provider_t *p = start(good);
        char storage[20000];
        cog_provider_delta_t d = obtain(p, storage, sizeof(storage));
        assert(d.sequence == 1U && d.kind == COG_PROVIDER_DELTA_TEXT);
        assert(strcmp(d.data, "Hi café 😀") == 0);
        uint64_t seq = 1U;
        for (size_t tool = 0U; tool < 2U; ++tool)
        {
            d = obtain(p, storage, sizeof(storage));
            assert(d.sequence == ++seq &&
                   d.kind == COG_PROVIDER_DELTA_TOOL_BEGIN);
            assert(d.tool_index == tool);
            assert(strcmp(d.tool_call_id, tool == 0U ? "other" : "call_7") ==
                   0);
            assert(strcmp(d.tool_name, tool == 0U ? "echo" : "edit_file") == 0);
            d = obtain(p, storage, sizeof(storage));
            assert(d.sequence == ++seq &&
                   d.kind == COG_PROVIDER_DELTA_TOOL_ARGUMENTS);
            assert(strcmp(d.data,
                          tool == 0U ? "{}" : "{\"path\":\"demo.txt\"}") == 0);
            d = obtain(p, storage, sizeof(storage));
            assert(d.sequence == ++seq &&
                   d.kind == COG_PROVIDER_DELTA_TOOL_END);
        }
        d = obtain(p, storage, sizeof(storage));
        assert(d.sequence == ++seq && d.kind == COG_PROVIDER_DELTA_OPAQUE);
        char opaque[8192];
        assert(d.opaque.size < sizeof(opaque));
        memcpy(opaque, d.opaque.data, d.opaque.size);
        opaque[d.opaque.size] = '\0';
        assert(strstr(opaque, "synthetic opaque fragments") != NULL);
        assert(strstr(opaque, "test-signature") != NULL);
        d = obtain(p, storage, sizeof(storage));
        assert(d.sequence == ++seq && d.kind == COG_PROVIDER_DELTA_USAGE);
        assert(d.usage.tokens_known && d.usage.input_tokens == 9U &&
               d.usage.output_tokens == 7U);
        assert(d.usage.cost_known && d.usage.reasoning_tokens_known);
        cog_chat_request_budget_t budget;
        assert(cog_chat_completions_last_budget(p, &budget) == COG_OK);
        assert(budget.method == COG_CHAT_COUNT_WIRE_ESTIMATE && budget.input_tokens != 9U);
        assert(budget.reported_input_known && budget.reported_input_tokens == 9U);
        d = obtain(p, storage, sizeof(storage));
        assert(d.sequence == ++seq && d.kind == COG_PROVIDER_DELTA_FINISH &&
               d.outcome == COG_OK &&
               d.finish_reason == COG_FINISH_REASON_TOOL_CALLS);
        stop(p);
    }
}
static const char plain[] =
    "data: "
    "{\"choices\":[{\"index\":0,\"delta\":{\"content\":\"hello\"},\"finish_"
    "reason\":\"stop\"}]}\n\ndata: [DONE]\n\n";
static void overflow_cancel(void)
{
    fragment = 4096U;
    cog_provider_t *p = start(plain);
    uint64_t deadline;
    assert(cog_provider_poll(p, 0U, &deadline) == COG_OK);
    cog_provider_delta_t d;
    memset(&d, 0x55, sizeof(d));
    cog_provider_delta_t old = d;
    size_t required = 0U;
    char bytes[32];
    memset(bytes, 0x66, sizeof(bytes));
    assert(cog_provider_next(p, &d, bytes, 1U, &required) ==
               COG_ERROR_OVERFLOW &&
           required == 6U);
    assert(memcmp(&d, &old, sizeof(d)) == 0 && bytes[0] == 0x66);
    assert(cog_provider_poll(p, 1U, &deadline) == COG_OK);
    assert(cog_provider_cancel(p) == COG_OK);
    assert(cog_provider_cancel(p) == COG_OK);
    assert(cog_provider_next(p, &d, bytes, sizeof(bytes), &required) ==
               COG_OK &&
           d.sequence == 1U && strcmp(d.data, "hello") == 0);
    assert(cog_provider_next(p, &d, NULL, 0U, &required) == COG_OK &&
           d.kind == COG_PROVIDER_DELTA_FINISH && d.sequence == 2U &&
           d.outcome == COG_ERROR_ABORTED);
    assert(cog_provider_next(p, &d, NULL, 0U, &required) ==
           COG_ERROR_INVALID_STATE);
    cog_provider_error_t error;
    assert(cog_provider_get_error(p, &error) == COG_OK &&
           error.output_accepted && !error.replay_safe);
    assert(strcmp(error.message, "provider turn cancelled") == 0);
    assert(cog_provider_poll(p, 0U, &deadline) == COG_ERROR_INVALID_ARG);
    stop(p);
}
/* Positive control for the allocation oracle itself, including Release/O3.
 * Each pointer is observed and realloc must preserve its bytes. These calls
 * must reach the linker wrappers; a stale counter baseline or removed builtin
 * call must fail before no-allocation assertions can be trusted. */
static void allocation_counter_control(void)
{
    size_t before = allocations;
    unsigned char *bytes = malloc(8U);
    assert(bytes != NULL && allocations == before + 1U);
    bytes[0] = 0x5aU;
    before = allocations;
    unsigned char *grown = realloc(bytes, 16U);
    assert(grown != NULL && allocations == before + 1U);
    assert(grown[0] == 0x5aU);
    free(grown);
    before = allocations;
    bytes = calloc(8U, 1U);
    assert(bytes != NULL && allocations == before + 1U);
    assert(bytes[0] == 0U && bytes[7] == 0U);
    free(bytes);
    before = allocations;
    fail_after = 1U;
    bytes = malloc(8U);
    assert(bytes == NULL && fail_after == 0U && allocations == before + 1U);
}
static cog_result_t check(const char *s)
{
    fragment = 1U;
    cog_provider_t *p = start(s);
    char bytes[20000];
    cog_provider_delta_t d;
    do
    {
        d = obtain(p, bytes, sizeof(bytes));
    } while (d.kind != COG_PROVIDER_DELTA_FINISH);
    cog_result_t rc = d.outcome;
    stop(p);
    return rc;
}
static void failures(void)
{
    assert(check("data: [DONE]\n\n") == COG_ERROR_PROTOCOL);
    assert(check("data: {broken}\n\n") == COG_ERROR_PROTOCOL);
    assert(check("data: {\"choices\":[],\"choices\":[]}\n\n") ==
           COG_ERROR_PROTOCOL);
    assert(check("data: {\"choices\":[],\"x\":{\"a\":1,\"\\u0061\":2}}\n\n") ==
           COG_ERROR_PROTOCOL);
    assert(
        check("data: "
              "{\"choices\":[{\"index\":0,\"delta\":{\"content\":\"discard\","
              "\"tool_calls\":42}}]}\n\n") == COG_ERROR_PROTOCOL);
    assert(check("data: "
                 "{\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":"
                 "\"future\"}]}\n\n") == COG_ERROR_PROTOCOL);
    assert(check("data: "
                 "{\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":"
                 "\"stop\"}]}\n\n") == COG_ERROR_PROTOCOL);
    assert(
        check("data: "
              "{\"choices\":[{\"index\":0,\"delta\":{\"content\":\"\\uD800\"}}"
              "]}\n\n") == COG_ERROR_PROTOCOL);
    assert(
        check("data: "
              "{\"choices\":[{\"index\":0,\"delta\":{\"content\":\"\xc0\xaf\"}"
              "}]}\n\n") == COG_ERROR_PROTOCOL);
    assert(
        check("data: "
              "{\"choices\":[{\"index\":0,\"delta\":{\"reasoning_details\":[{"
              "\"type\":\"unknown\"}]}}]}\n\n") == COG_ERROR_UNSUPPORTED);
    assert(check("data: {\"error\":{\"message\":\"secret synthetic "
                 "response\"}}\n\n") == COG_ERROR_UNAVAILABLE);
    size_t saved = config.limits.retained_delta_bytes;
    config.limits.retained_delta_bytes = 2U;
    assert(check(plain) == COG_ERROR_LIMIT);
    config.limits.retained_delta_bytes = saved;
    saved = config.limits.parser_bytes;
    config.limits.parser_bytes = 96U;
    assert(check(plain) == COG_ERROR_LIMIT);
    config.limits.parser_bytes = saved;
    saved = config.limits.max_frame_bytes;
    config.limits.max_frame_bytes = 20U;
    assert(check(plain) == COG_ERROR_LIMIT);
    config.limits.max_frame_bytes = saved;
    saved = config.limits.max_json_depth;
    config.limits.max_json_depth = 2U;
    assert(check(plain) == COG_ERROR_LIMIT);
    config.limits.max_json_depth = saved;
}

static void request_copy_and_opaque(void)
{
    static const char opaque[] = "{\"reasoning_details\":[]}";
    char model_id[] = "test", text[] = "quote \" café";
    char id[] = "call_1", name[] = "echo", args[] = "{}";
    cog_message_tool_call_t call = {id, name, args, 2U};
    cog_message_opaque_t o = {"openrouter.chat-completions", "json-v1",
                              (const unsigned char *)opaque,
                              sizeof(opaque) - 1U};
    cog_message_t msg = {.role = COG_MESSAGE_ROLE_ASSISTANT,
                         .content = text,
                         .content_len = strlen(text),
                         .tool_calls = &call,
                         .tool_call_count = 1U,
                         .opaque = &o,
                         .opaque_count = 1U};
    cog_provider_request_t r = request;
    r.model_id = model_id;
    cog_message_t history[] = {msg, {.role = COG_MESSAGE_ROLE_TOOL,
                                      .tool_call_id = id}};
    r.messages = history;
    r.message_count = 2U;
    wire = plain;
    wire_len = strlen(plain);
    fragment = 4096U;
    fixture_now = 0U;
    cog_provider_t *p = NULL;
    assert(cog_provider_connect(&endpoint, &p) == COG_OK);
    forbid_alloc = true;
    assert(cog_provider_send(p, &r) == COG_OK);
    memset(model_id, 'X', 4U);
    memset(text, 'X', strlen(text));
    memset(args, 'X', 2U);
    assert(strstr(captured, "\"model\":\"test\"") != NULL);
    assert(strstr(captured, "\"reasoning_details\":[]") != NULL);
    assert(strstr(captured, "quote \\\" café") != NULL);
    assert(strstr(captured, "\"arguments\":\"{}\"") != NULL);
    assert(cog_provider_cancel(p) == COG_OK);
    stop(p);
    /* Unsupported namespace/format and malformed argument JSON fail before
     * wire.
     */
    assert(cog_provider_connect(&endpoint, &p) == COG_OK);
    r.model_id = "test";
    args[0] = '{';
    args[1] = '}';
    o.format = "unknown";
    assert(cog_provider_send(p, &r) == COG_ERROR_UNSUPPORTED);
    o.format = "json-v1";
    args[0] = '[';
    args[1] = ']';
    assert(cog_provider_send(p, &r) == COG_ERROR_PROTOCOL);
    stop(p);
}
static void terminal_and_opaque(void)
{
    const char *cases[] = {
        "data: "
        "{\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"stop\"}]}"
        "\n\ndata: "
        "{\"choices\":[{\"index\":0,\"delta\":{\"content\":\"late\"},\"finish_"
        "reason\":\"stop\"}]}\n\ndata: [DONE]\n\n",
        "data: "
        "{\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"stop\"}]}"
        "\n\ndata: "
        "{\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"length\"}]"
        "}"
        "\n\n",
        "data: "
        "{\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,"
        "\"id\":\"same\",\"function\":{\"name\":\"echo\",\"arguments\":\"{}\"}}"
        ",{"
        "\"index\":1,\"id\":\"same\",\"function\":{\"name\":\"echo\","
        "\"arguments\":\"{}\"}}]},\"finish_reason\":\"tool_calls\"}]}\n\ndata: "
        "[DONE]\n\n",
        "data: "
        "{\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,"
        "\"id\":\"a\",\"function\":{\"name\":\"echo\",\"arguments\":\"{\"}}]},"
        "\"finish_reason\":\"tool_calls\"}]}\n\ndata: [DONE]\n\n"};
    for (size_t i = 0U; i < sizeof(cases) / sizeof(cases[0]); ++i)
        assert(check(cases[i]) == COG_ERROR_PROTOCOL);
    static const char conflict[] =
        "data: "
        "{\"choices\":[{\"index\":0,\"delta\":{\"reasoning_details\":[{"
        "\"type\":"
        "\"reasoning.text\",\"text\":\"a\",\"future\":{\"x\":1}}]}}]}\n\ndata: "
        "{\"choices\":[{\"index\":0,\"delta\":{\"reasoning_details\":[{"
        "\"type\":"
        "\"reasoning.text\",\"text\":\"b\",\"future\":{\"x\":2}}]}}]}\n\n";
    assert(check(conflict) == COG_ERROR_UNSUPPORTED);
    static const char empty[] =
        "data: "
        "{\"choices\":[{\"index\":0,\"delta\":{\"reasoning_details\":[]},"
        "\"finish_reason\":\"stop\"}]}\n\ndata: [DONE]\n\n";
    cog_provider_t *p = start(empty);
    char bytes[20000];
    cog_provider_delta_t d = obtain(p, bytes, sizeof(bytes));
    assert(d.kind == COG_PROVIDER_DELTA_OPAQUE && d.opaque.size == 24U &&
           memcmp(d.opaque.data, "{\"reasoning_details\":[]}", 24U) == 0);
    d = obtain(p, bytes, sizeof(bytes));
    assert(d.kind == COG_PROVIDER_DELTA_FINISH && d.outcome == COG_OK);
    stop(p);
    request.stream = false;
    p = start(
        "{\"choices\":[{\"index\":0,\"message\":{\"role\":\"assistant\","
        "\"content\":\"nonstream\"},\"finish_reason\":\"stop\"}],\"usage\":"
        "{\"prompt_tokens\":1,\"completion_tokens\":2}}");
    d = obtain(p, bytes, sizeof(bytes));
    assert(d.kind == COG_PROVIDER_DELTA_TEXT &&
           strcmp(d.data, "nonstream") == 0);
    d = obtain(p, bytes, sizeof(bytes));
    assert(d.kind == COG_PROVIDER_DELTA_USAGE);
    d = obtain(p, bytes, sizeof(bytes));
    assert(d.kind == COG_PROVIDER_DELTA_FINISH && d.outcome == COG_OK);
    stop(p);
    request.stream = true;
}
static void additional_capacity_checks(void)
{
    size_t saved = config.limits.max_text_bytes;
    config.limits.max_text_bytes = 1U;
    assert(check(plain) == COG_ERROR_LIMIT);
    config.limits.max_text_bytes = saved;
    saved = config.limits.writer_bytes;
    config.limits.writer_bytes = 96U;
    cog_provider_t *p = NULL;
    assert(cog_provider_connect(&endpoint, &p) == COG_OK);
    assert(cog_provider_send(p, &request) == COG_ERROR_LIMIT);
    stop(p);
    config.limits.writer_bytes = saved;
    assert(cog_provider_connect(&endpoint, &p) == COG_OK);
    cog_provider_request_t invalid = request;
    invalid.tools_json = "[1]";
    invalid.tools_json_len = 3U;
    assert(cog_provider_send(p, &invalid) == COG_ERROR_UNSUPPORTED);
    invalid.tools_json =
        "[{\"type\":\"function\",\"function\":{\"name\":\"\"}}]";
    invalid.tools_json_len = strlen(invalid.tools_json);
    assert(cog_provider_send(p, &invalid) == COG_ERROR_INVALID_ARG);
    stop(p);
}

/* A nonstream array contains final entries, not streaming fragments. */
static void nonstream_opaque_final_array(void)
{
    static const char expected[] =
        "{\"reasoning_details\":[{\"type\":\"reasoning.text\",\"text\":\"a\","
        "\"id\":\"one\"},{\"type\":\"reasoning.text\",\"text\":\"b\",\"id\":"
        "\"two\"}]}";
    request.stream = false;
    cog_provider_t *p = start(
        "{\"choices\":[{\"index\":0,\"message\":{\"role\":\"assistant\","
        "\"content\":\"\",\"reasoning_details\":[{\"type\":\"reasoning.text\","
        "\"text\":\"a\",\"id\":\"one\"},{\"type\":\"reasoning.text\",\"text\":"
        "\"b\","
        "\"id\":\"two\"}]},\"finish_reason\":\"stop\"}]}");
    char bytes[20000];
    cog_provider_delta_t d = obtain(p, bytes, sizeof(bytes));
    assert(d.kind == COG_PROVIDER_DELTA_OPAQUE);
    assert(d.opaque.size == sizeof(expected) - 1U);
    assert(memcmp(d.opaque.data, expected, sizeof(expected) - 1U) == 0);
    d = obtain(p, bytes, sizeof(bytes));
    assert(d.kind == COG_PROVIDER_DELTA_FINISH && d.outcome == COG_OK);
    stop(p);
    request.stream = true;
}
/* Final arrays preserve separate entries even when their metadata agrees. */
static void nonstream_opaque_entry_boundaries(void)
{
    static const char *const arrays[] = {
        "[{\"type\":\"reasoning.text\",\"text\":\"a\"},{\"type\":\"reasoning."
        "text\",\"text\":\"b\"}]",
        "[{\"type\":\"reasoning.text\",\"text\":\"a\",\"id\":\"same\"},{"
        "\"type\":\"reasoning.text\",\"text\":\"b\",\"id\":\"same\"}]",
        "[{\"type\":\"reasoning.summary\",\"summary\":\"a\",\"future\":{"
        "\"tag\":1}},{\"type\":\"reasoning.summary\",\"summary\":\"b\","
        "\"future\":{\"tag\":2}}]",
        "[]"};
    request.stream = false;
    for (size_t i = 0U; i < sizeof(arrays) / sizeof(arrays[0]); ++i)
    {
        char frame[4096], expected[2048], bytes[20000];
        int n = snprintf(frame, sizeof(frame),
                         "{\"choices\":[{\"index\":0,\"message\":{\"role\":"
                         "\"assistant\",\"content\":\"\",\"reasoning_details\":"
                         "%s},\"finish_reason\":\"stop\"}]}",
                         arrays[i]);
        assert(n >= 0 && (size_t)n < sizeof(frame));
        n = snprintf(expected, sizeof(expected), "{\"reasoning_details\":%s}",
                     arrays[i]);
        assert(n >= 0 && (size_t)n < sizeof(expected));
        cog_provider_t *p = start(frame);
        cog_provider_delta_t d = obtain(p, bytes, sizeof(bytes));
        assert(d.kind == COG_PROVIDER_DELTA_OPAQUE);
        assert(d.opaque.size == (size_t)n &&
               memcmp(d.opaque.data, expected, (size_t)n) == 0);
        d = obtain(p, bytes, sizeof(bytes));
        assert(d.kind == COG_PROVIDER_DELTA_FINISH && d.outcome == COG_OK);
        stop(p);
    }
    request.stream = true;
}
static void constructor_failures(void)
{
    size_t before = allocations;
    cog_provider_t *p = NULL;
    assert(cog_provider_connect(&endpoint, &p) == COG_OK);
    size_t count = allocations - before;
    stop(p);
    for (size_t i = 1U; i <= count; ++i)
    {
        fail_after = i;
        p = (cog_provider_t *)(uintptr_t)1U;
        assert(cog_provider_connect(&endpoint, &p) == COG_ERROR_NOMEM &&
               p == NULL);
        fail_after = 0U;
    }
    const char *url = endpoint.base_url;
    const char *bad[] = {"https://:0/v1",          "http://localhost/v1",
                         "https://user@host/v1",   "https://host:65536/v1",
                         "https://host/?secret=x", "https://host/\r\n"};
    for (size_t i = 0U; i < sizeof(bad) / sizeof(bad[0]); ++i)
    {
        endpoint.base_url = bad[i];
        assert(cog_provider_connect(&endpoint, &p) == COG_ERROR_INVALID_ARG &&
               p == NULL);
    }
    endpoint.base_url = "https://[::1]:443/v1";
    assert(cog_provider_connect(&endpoint, &p) == COG_OK);
    stop(p);
    endpoint.base_url = url;
    cog_provider_request_t invalid = request;
    invalid.model_id = "\xc0\xaf";
    assert(cog_provider_request_validate(&invalid) == COG_ERROR_INVALID_ARG);
}
static void transport_errors(void)
{
    fragment = 4096U;
    cog_provider_t *p = start(plain);
    response_status = 429;
    char bytes[20000];
    cog_provider_delta_t d = obtain(p, bytes, sizeof(bytes));
    assert(d.kind == COG_PROVIDER_DELTA_FINISH &&
           d.outcome == COG_ERROR_UNAVAILABLE);
    cog_provider_error_t e;
    assert(cog_provider_get_error(p, &e) == COG_OK && e.http_status == 429 &&
           e.retry_after_ms == 7000U && e.retryable && e.replay_safe &&
           !e.output_accepted);
    stop(p);
    response_status = 200;
    p = start("data: "
              "{\"choices\":[{\"index\":0,\"delta\":{\"content\":\"partial\"}}]"
              "}\n\n");
    terminal_result = COG_ERROR_TIMEOUT;
    d = obtain(p, bytes, sizeof(bytes));
    assert(d.kind == COG_PROVIDER_DELTA_TEXT);
    d = obtain(p, bytes, sizeof(bytes));
    assert(d.kind == COG_PROVIDER_DELTA_FINISH &&
           d.outcome == COG_ERROR_TIMEOUT);
    assert(cog_provider_get_error(p, &e) == COG_OK &&
           e.kind == COG_PROVIDER_ERROR_TIMEOUT && e.output_accepted &&
           !e.replay_safe);
    stop(p);
    terminal_result = COG_OK;
}

static void depth_boundary(void)
{
    size_t saved = config.limits.max_json_depth;
    config.limits.max_json_depth = 256U;
    char frame[8192];
    size_t at = 0U;
    for (unsigned turn = 0U; turn < 2U; ++turn)
    {
        const char *prefix =
            "data: "
            "{\"choices\":[{\"index\":0,\"delta\":{\"reasoning_details\":[{"
            "\"type\":\"reasoning.text\",\"text\":\"a\",\"future\":";
        strcpy(frame + at, prefix);
        at += strlen(prefix);
        for (unsigned i = 0U; i < 250U; ++i)
            frame[at++] = '[';
        frame[at++] = '0';
        for (unsigned i = 0U; i < 250U; ++i)
            frame[at++] = ']';
        const char *suffix =
            turn == 0U
                ? "}]}}]}\n\n"
                : "}]},\"finish_reason\":\"stop\"}]}\n\ndata: [DONE]\n\n";
        strcpy(frame + at, suffix);
        at += strlen(suffix);
    }
    assert(check(frame) == COG_OK);
    config.limits.max_json_depth = 257U;
    cog_provider_t *p = (cog_provider_t *)(uintptr_t)1U;
    assert(cog_provider_connect(&endpoint, &p) == COG_ERROR_INVALID_ARG &&
           p == NULL);
    config.limits.max_json_depth = 255U;
    assert(check(frame) == COG_ERROR_LIMIT);
    config.limits.max_json_depth = saved;
}
static void expect_preflight(cog_provider_t *p,
    const cog_provider_request_t *r, cog_provider_preflight_stage_t stage,
    cog_result_t expected)
{
    size_t before_net = net_calls, before_alloc = allocations;
    bool previous = forbid_alloc;
    forbid_alloc = true;
    assert(cog_provider_preflight(p, r, stage) == expected);
    assert(net_calls == before_net && allocations == before_alloc);
    forbid_alloc = previous;
}
static void preflight_profile(void)
{
    cog_provider_t *p = NULL;
    cog_provider_request_t r = request;
    cog_message_tool_call_t calls[] = {{"a", "echo", "{}", 2U},
                                      {"b", "echo", "{}", 2U}};
    static const char opaque[] =
        "{\"reasoning_details\":[{\"type\":\"reasoning.encrypted\","
        "\"data\":\"signed bytes\",\"unknown\":{\"x\":1}}]}";
    cog_message_opaque_t o = {"openrouter.chat-completions", "json-v1",
                              (const unsigned char *)opaque,
                              sizeof(opaque) - 1U};
    cog_message_t history[] = {
        {.role = COG_MESSAGE_ROLE_ASSISTANT, .tool_calls = calls,
         .tool_call_count = 2U, .opaque = &o, .opaque_count = 1U},
        {.role = COG_MESSAGE_ROLE_TOOL, .tool_call_id = "b", .name = "descriptive"},
        {.role = COG_MESSAGE_ROLE_TOOL, .tool_call_id = "a"}};
    r.messages = history;
    r.message_count = 2U;
    assert(cog_provider_connect(&endpoint, &p) == COG_OK);
    expect_preflight(p, &r, COG_PROVIDER_PREFLIGHT_PENDING_TOOLS, COG_OK);
    expect_preflight(p, &r, COG_PROVIDER_PREFLIGHT_COMPLETE, COG_ERROR_INVALID_STATE);
    size_t before_net = net_calls;
    assert(cog_provider_send(p, &r) == COG_ERROR_INVALID_STATE);
    assert(net_calls == before_net);
    cog_provider_error_t e;
    assert(cog_provider_get_error(p, &e) == COG_ERROR_NOT_FOUND);
    const char *bad[] = {
        "{", "{\"reasoning_details\":[],\"reasoning_details\":[]}",
        "{\"reasoning_details\":[{\"type\":\"reasoning.text\",\"text\":42}]}",
        "{\"reasoning_details\":[{\"type\":\"reasoning.summary\",\"summary\":{}}]}",
        "{\"reasoning_details\":[{\"type\":\"reasoning.encrypted\",\"signature\":false}]}",
        "{\"reasoning_details\":[{\"type\":\"reasoning.text\",\"text\":\"\xff\"}]}"};
    for (size_t i = 0U; i < sizeof(bad) / sizeof(bad[0]); ++i)
    {
        o.data = (const unsigned char *)bad[i]; o.size = strlen(bad[i]);
        expect_preflight(p, &r, COG_PROVIDER_PREFLIGHT_PENDING_TOOLS, COG_ERROR_PROTOCOL);
    }
    const char *unsupported[] = {
        "{\"reasoning_details\":[],\"required\":true}",
        "{\"reasoning_details\":[{\"type\":\"unknown\"}]}",
        "{\"reasoning_details\":{}}"};
    for (size_t i = 0U; i < sizeof(unsupported) / sizeof(unsupported[0]); ++i)
    {
        o.data = (const unsigned char *)unsupported[i]; o.size = strlen(unsupported[i]);
        expect_preflight(p, &r, COG_PROVIDER_PREFLIGHT_PENDING_TOOLS, COG_ERROR_UNSUPPORTED);
    }
    o.data = (const unsigned char *)opaque; o.size = sizeof(opaque) - 1U;
    o.namespace_id = "other";
    expect_preflight(p, &r, COG_PROVIDER_PREFLIGHT_PENDING_TOOLS, COG_ERROR_UNSUPPORTED);
    o.namespace_id = "openrouter.chat-completions"; o.format = "json-v2";
    expect_preflight(p, &r, COG_PROVIDER_PREFLIGHT_PENDING_TOOLS, COG_ERROR_UNSUPPORTED);
    o.format = "json-v1";
    calls[0].arguments = "[]";
    expect_preflight(p, &r, COG_PROVIDER_PREFLIGHT_PENDING_TOOLS, COG_ERROR_PROTOCOL);
    calls[0].arguments = "{}";
    r.model_id = "unknown";
    expect_preflight(p, &r, COG_PROVIDER_PREFLIGHT_PENDING_TOOLS, COG_ERROR_NOT_FOUND);
    r.model_id = "test"; r.configuration_generation = 6U;
    expect_preflight(p, &r, COG_PROVIDER_PREFLIGHT_PENDING_TOOLS, COG_ERROR_INVALID_ARG);
    r.configuration_generation = 7U; r.max_tokens = 0U;
    expect_preflight(p, &r, COG_PROVIDER_PREFLIGHT_PENDING_TOOLS, COG_ERROR_INVALID_ARG);
    r.max_tokens = 4097U; /* The output cap can shrink to fit the combined window. */
    expect_preflight(p, &r, COG_PROVIDER_PREFLIGHT_PENDING_TOOLS, COG_OK);
    r.max_tokens = 512U;
    r.tools_json = "[{\"type\":\"function\",\"function\":{\"name\":\"echo\",\"parameters\":{}}}]";
    r.tools_json_len = strlen(r.tools_json);
    expect_preflight(p, &r, COG_PROVIDER_PREFLIGHT_PENDING_TOOLS, COG_OK);
    r.tools_json = "[{\"type\":\"unsupported\"}]"; r.tools_json_len = strlen(r.tools_json);
    expect_preflight(p, &r, COG_PROVIDER_PREFLIGHT_PENDING_TOOLS, COG_ERROR_UNSUPPORTED);
    r.tools_json = "["; r.tools_json_len = 1U;
    expect_preflight(p, &r, COG_PROVIDER_PREFLIGHT_PENDING_TOOLS, COG_ERROR_PROTOCOL);
    r.tools_json = NULL; r.tools_json_len = 0U;
    r.message_count = 3U;
    expect_preflight(p, &r, COG_PROVIDER_PREFLIGHT_COMPLETE, COG_OK);
    expect_preflight(p, &r, COG_PROVIDER_PREFLIGHT_PENDING_TOOLS, COG_ERROR_INVALID_STATE);
    char *large_result = malloc(config.limits.request_bytes);
    assert(large_result != NULL);
    memset(large_result, 'x', config.limits.request_bytes);
    history[2].content = large_result;
    history[2].content_len = config.limits.request_bytes;
    expect_preflight(p, &r, COG_PROVIDER_PREFLIGHT_COMPLETE, COG_ERROR_LIMIT);
    before_net = net_calls;
    assert(cog_provider_send(p, &r) == COG_ERROR_LIMIT && net_calls == before_net);
    history[2].content = NULL; history[2].content_len = 0U;
    free(large_result);
    stop(p);

    /* Current capabilities constrain current declarations, while history can
     * still carry prior tool calls when tools are now disabled. */
    cog_model_t limited = model;
    cog_model_table_t limited_models = {&limited, 1U};
    cog_endpoint_t ep = endpoint; ep.models = &limited_models;
    limited.capabilities = 0U;
    assert(cog_provider_connect(&ep, &p) == COG_OK);
    expect_preflight(p, &r, COG_PROVIDER_PREFLIGHT_COMPLETE, COG_ERROR_UNSUPPORTED);
    r.stream = false;
    expect_preflight(p, &r, COG_PROVIDER_PREFLIGHT_COMPLETE, COG_OK);
    r.tools_json = "[]"; r.tools_json_len = 2U;
    expect_preflight(p, &r, COG_PROVIDER_PREFLIGHT_COMPLETE, COG_ERROR_UNSUPPORTED);
    stop(p);
}
static void preflight_state_and_limits(void)
{
    cog_provider_t *p = start(plain);
    expect_preflight(p, &request, COG_PROVIDER_PREFLIGHT_COMPLETE, COG_ERROR_INVALID_STATE);
    char bytes[20000];
    size_t required;
    cog_provider_delta_t delta;
    do {
        uint64_t deadline;
        assert(cog_provider_poll(p, fixture_now++, &deadline) == COG_OK);
    } while (cog_provider_next(p, &delta, NULL, 0U, &required) == COG_ERROR_AGAIN);
    assert(required != 0U);
    expect_preflight(p, &request, COG_PROVIDER_PREFLIGHT_COMPLETE, COG_ERROR_INVALID_STATE);
    assert(cog_provider_cancel(p) == COG_OK);
    expect_preflight(p, &request, COG_PROVIDER_PREFLIGHT_COMPLETE, COG_ERROR_INVALID_STATE);
    assert(cog_provider_next(p, &delta, bytes, sizeof(bytes), &required) == COG_OK);
    assert(delta.kind == COG_PROVIDER_DELTA_TEXT && delta.sequence == 1U);
    expect_preflight(p, &request, COG_PROVIDER_PREFLIGHT_COMPLETE, COG_ERROR_INVALID_STATE);
    assert(cog_provider_next(p, &delta, bytes, sizeof(bytes), &required) == COG_OK);
    assert(delta.kind == COG_PROVIDER_DELTA_FINISH && delta.outcome == COG_ERROR_ABORTED);
    cog_provider_error_t old, after;
    assert(cog_provider_get_error(p, &old) == COG_OK);
    cog_provider_request_t invalid = request; invalid.model_id = "unknown";
    expect_preflight(p, &invalid, COG_PROVIDER_PREFLIGHT_COMPLETE, COG_ERROR_NOT_FOUND);
    static const char malformed[] =
        "{\"reasoning_details\":[{\"type\":\"reasoning.encrypted\",\"data\":42}]}";
    static const char unsupported[] =
        "{\"reasoning_details\":[{\"type\":\"reasoning.text\",\"signature\":null}]}";
    cog_message_opaque_t bad = {"openrouter.chat-completions", "json-v1",
                                (const unsigned char *)malformed, sizeof(malformed) - 1U};
    cog_message_t bad_message = {.role = COG_MESSAGE_ROLE_ASSISTANT,
                                 .opaque = &bad, .opaque_count = 1U};
    invalid = request; invalid.messages = &bad_message; invalid.message_count = 1U;
    expect_preflight(p, &invalid, COG_PROVIDER_PREFLIGHT_COMPLETE, COG_ERROR_PROTOCOL);
    bad.data = (const unsigned char *)unsupported; bad.size = sizeof(unsupported) - 1U;
    expect_preflight(p, &invalid, COG_PROVIDER_PREFLIGHT_COMPLETE, COG_ERROR_UNSUPPORTED);
    expect_preflight(p, &request, COG_PROVIDER_PREFLIGHT_COMPLETE, COG_OK);
    assert(cog_provider_get_error(p, &after) == COG_OK);
    assert(after.code == old.code && after.message == old.message &&
           after.output_accepted == old.output_accepted && after.replay_safe == old.replay_safe &&
           after.kind == old.kind && strcmp(after.message, "provider turn cancelled") == 0);
    uint64_t deadline;
    assert(cog_provider_poll(p, fixture_now, &deadline) == COG_OK);
    stop(p);

    /* Exact serialized request boundary, checked with the same encoder. */
    p = start(plain);
    size_t needed = strlen(captured) + 1U;
    assert(cog_provider_cancel(p) == COG_OK); stop(p);
    size_t saved = config.limits.request_bytes;
    config.limits.request_bytes = needed;
    assert(cog_provider_connect(&endpoint, &p) == COG_OK);
    expect_preflight(p, &request, COG_PROVIDER_PREFLIGHT_COMPLETE, COG_OK); stop(p);
    config.limits.request_bytes = needed - 1U;
    assert(cog_provider_connect(&endpoint, &p) == COG_OK);
    expect_preflight(p, &request, COG_PROVIDER_PREFLIGHT_COMPLETE, COG_ERROR_LIMIT); stop(p);
    config.limits.request_bytes = saved;

    size_t writer_saved = config.limits.writer_bytes;
    config.limits.writer_bytes = 128U;
    assert(cog_provider_connect(&endpoint, &p) == COG_OK);
    expect_preflight(p, &request, COG_PROVIDER_PREFLIGHT_COMPLETE, COG_ERROR_LIMIT); stop(p);
    config.limits.writer_bytes = writer_saved;

    /* Exercise the opaque/parser byte limits independently of a token window. */
    cog_model_t no_window = model;
    no_window.context_window = 0;
    cog_model_table_t limits_models = {&no_window, 1U};
    cog_endpoint_t limits_endpoint = endpoint;
    limits_endpoint.models = &limits_models;
    char opaque[8194];
    const char prefix[] = "{\"reasoning_details\":[{\"type\":\"reasoning.encrypted\",\"data\":\"";
    const char suffix[] = "\"}]}";
    size_t fixed = sizeof(prefix) - 1U + sizeof(suffix) - 1U;
    memcpy(opaque, prefix, sizeof(prefix) - 1U);
    memset(opaque + sizeof(prefix) - 1U, 'x', 8193U - fixed);
    memcpy(opaque + 8192U - (sizeof(suffix) - 1U), suffix, sizeof(suffix));
    cog_message_opaque_t o = {"openrouter.chat-completions", "json-v1",
                              (const unsigned char *)opaque, 8192U};
    cog_message_t message = {.role = COG_MESSAGE_ROLE_ASSISTANT,
                             .opaque = &o, .opaque_count = 1U};
    cog_provider_request_t r = request;
    r.messages = &message; r.message_count = 1U;
    assert(cog_provider_connect(&limits_endpoint, &p) == COG_OK);
    expect_preflight(p, &r, COG_PROVIDER_PREFLIGHT_COMPLETE, COG_OK);
    o.size = 8193U;
    expect_preflight(p, &r, COG_PROVIDER_PREFLIGHT_COMPLETE, COG_ERROR_LIMIT);
    o.size = 8192U;
    stop(p);
    size_t parser_saved = config.limits.parser_bytes;
    config.limits.parser_bytes = 128U;
    assert(cog_provider_connect(&limits_endpoint, &p) == COG_OK);
    expect_preflight(p, &r, COG_PROVIDER_PREFLIGHT_COMPLETE, COG_ERROR_LIMIT); stop(p);
    config.limits.parser_bytes = parser_saved;
    size_t depth_saved = config.limits.max_json_depth;
    config.limits.max_json_depth = 1U;
    assert(cog_provider_connect(&limits_endpoint, &p) == COG_OK);
    expect_preflight(p, &r, COG_PROVIDER_PREFLIGHT_COMPLETE, COG_ERROR_LIMIT); stop(p);
    config.limits.max_json_depth = depth_saved;
}
/* Exercise the approved recognized-field profile through both the actual
 * no-wire encoder and incoming reconstruction. No default allocator is used. */
static void opaque_field_case(const char *entry, cog_result_t expected)
{
    char blob[2048], frame[4096];
    int n = snprintf(blob, sizeof(blob), "{\"reasoning_details\":[%s]}", entry);
    assert(n >= 0 && (size_t)n < sizeof(blob));
    cog_message_opaque_t o = {"openrouter.chat-completions", "json-v1",
                              (const unsigned char *)blob, (size_t)n};
    cog_message_tool_call_t call = {"field-call", "echo", "{}", 2U};
    cog_message_t history[] = {
        {.role = COG_MESSAGE_ROLE_ASSISTANT, .tool_calls = &call,
         .tool_call_count = 1U, .opaque = &o, .opaque_count = 1U},
        {.role = COG_MESSAGE_ROLE_TOOL, .tool_call_id = "field-call"}};
    cog_provider_request_t r = request;
    r.messages = history; r.message_count = 1U;
    cog_provider_t *p = NULL;
    assert(cog_provider_connect(&endpoint, &p) == COG_OK);
    expect_preflight(p, &r, COG_PROVIDER_PREFLIGHT_PENDING_TOOLS, expected);
    r.message_count = 2U;
    expect_preflight(p, &r, COG_PROVIDER_PREFLIGHT_COMPLETE, expected);
    if (expected != COG_OK)
    {
        size_t before_net = net_calls, before_alloc = allocations;
        forbid_alloc = true;
        assert(cog_provider_send(p, &r) == expected);
        assert(net_calls == before_net && allocations == before_alloc);
    }
    cog_provider_error_t error;
    assert(cog_provider_get_error(p, &error) == COG_ERROR_NOT_FOUND);
    stop(p);
    n = snprintf(frame, sizeof(frame),
        "data: {\"choices\":[{\"index\":0,\"delta\":{\"reasoning_details\":[%s]},"
        "\"finish_reason\":\"stop\"}]}\n\ndata: [DONE]\n\n", entry);
    assert(n >= 0 && (size_t)n < sizeof(frame));
    assert(check(frame) == expected);
}
static void opaque_recognized_fields(void)
{
    static const char *const kinds[] = {"reasoning.text", "reasoning.summary",
                                        "reasoning.encrypted"};
    static const char *const payloads[] = {"text", "summary", "data"};
    static const char *const invalid[] = {"null", "false", "42", "{}", "[]"};
    static const char *const fields[] = {"id", "format", "index", "signature"};
    static const char *const values[] = {"\"unfamiliar\"", "null", "false", "42", "{}", "[]", "-1.5"};
    char entry[512];
    for (size_t kind = 0U; kind < 3U; ++kind)
    {
        int n = snprintf(entry, sizeof(entry), "{\"type\":\"%s\"}", kinds[kind]);
        assert(n >= 0 && (size_t)n < sizeof(entry));
        opaque_field_case(entry, COG_OK); /* No new mandatory members. */
        n = snprintf(entry, sizeof(entry), "{\"type\":\"%s\",\"%s\":\"\"}",
                     kinds[kind], payloads[kind]);
        assert(n >= 0 && (size_t)n < sizeof(entry));
        opaque_field_case(entry, COG_OK);
        for (size_t value = 0U; value < sizeof(invalid) / sizeof(invalid[0]); ++value)
        {
            n = snprintf(entry, sizeof(entry), "{\"type\":\"%s\",\"%s\":%s}",
                         kinds[kind], payloads[kind], invalid[value]);
            assert(n >= 0 && (size_t)n < sizeof(entry));
            opaque_field_case(entry, COG_ERROR_PROTOCOL);
        }
        for (size_t field = 0U; field < 4U; ++field)
            for (size_t value = 0U; value < sizeof(values) / sizeof(values[0]); ++value)
            {
                bool allowed = field == 2U ? value == 3U || value == 6U :
                               value == 0U || (field == 0U && value == 1U);
                cog_result_t expected = allowed ? COG_OK :
                    field == 3U && value == 1U ? COG_ERROR_UNSUPPORTED : COG_ERROR_PROTOCOL;
                n = snprintf(entry, sizeof(entry), "{\"type\":\"%s\",\"%s\":%s}",
                             kinds[kind], fields[field], values[value]);
                assert(n >= 0 && (size_t)n < sizeof(entry));
                opaque_field_case(entry, expected);
            }
    }
    opaque_field_case("{\"type\":\"reasoning.encrypted\",\"data\":\"not base64\","
                      "\"id\":null,\"format\":\"future-format\",\"index\":1e100,\"signature\":\"\"}", COG_OK);
    /* Payload-like names on other kinds stay unknown, with arbitrary values. */
    opaque_field_case("{\"type\":\"reasoning.text\",\"data\":42,\"summary\":null}", COG_OK);
    opaque_field_case("{\"type\":\"reasoning.summary\",\"data\":{},\"text\":false}", COG_OK);
    opaque_field_case("{\"type\":\"reasoning.encrypted\",\"text\":[],\"summary\":42}", COG_OK);
}
static void opaque_unknown_roundtrip_and_tool_gate(void)
{
    static const char entry[] =
        "{\"type\":\"reasoning.encrypted\",\"id\":null,\"format\":\"future\","
        "\"index\":-1.5,\"data\":\"arbitrary bytes\",\"text\":42,"
        "\"unknown\":{\"nested\":[null,true,3,{\"x\":\"y\"}]}}";
    char frame[4096], expected[2048], bytes[20000];
    int n = snprintf(expected, sizeof(expected), "{\"reasoning_details\":[%s]}", entry);
    assert(n >= 0 && (size_t)n < sizeof(expected));
    size_t expected_len = (size_t)n;
    n = snprintf(frame, sizeof(frame),
        "data: {\"choices\":[{\"index\":0,\"delta\":{\"reasoning_details\":[%s]},"
        "\"finish_reason\":\"stop\"}]}\n\ndata: [DONE]\n\n", entry);
    assert(n >= 0 && (size_t)n < sizeof(frame));
    cog_provider_t *p = start(frame);
    cog_provider_delta_t d = obtain(p, bytes, sizeof(bytes));
    assert(d.kind == COG_PROVIDER_DELTA_OPAQUE && d.opaque.size == expected_len &&
           memcmp(d.opaque.data, expected, expected_len) == 0);
    cog_message_opaque_t replay = d.opaque;
    d = obtain(p, bytes + 10000, sizeof(bytes) - 10000U);
    assert(d.kind == COG_PROVIDER_DELTA_FINISH && d.outcome == COG_OK);
    cog_message_t message = {.role = COG_MESSAGE_ROLE_ASSISTANT,
                             .opaque = &replay, .opaque_count = 1U};
    cog_provider_request_t r = request; r.messages = &message; r.message_count = 1U;
    expect_preflight(p, &r, COG_PROVIDER_PREFLIGHT_COMPLETE, COG_OK);
    stop(p);

    p = start("data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,"
              "\"id\":\"call\",\"type\":\"function\",\"function\":{\"name\":\"echo\","
              "\"arguments\":\"{}\"}}],\"reasoning_details\":[{\"type\":\"reasoning.encrypted\","
              "\"data\":42}]},\"finish_reason\":\"tool_calls\"}]}\n\ndata: [DONE]\n\n");
    d = obtain(p, bytes, sizeof(bytes));
    assert(d.kind == COG_PROVIDER_DELTA_FINISH && d.outcome == COG_ERROR_PROTOCOL);
    stop(p); /* No TOOL_BEGIN/ARGUMENTS/END escaped the malformed frame. */
}
struct fixture_counter {
    uint64_t tokens;
    cog_result_t rc;
};

static cog_result_t count_fixture(void *opaque, const char *model_id,
                                  const char *json, size_t bytes, uint64_t *tokens)
{
    struct fixture_counter *counter = opaque;
    assert(!strcmp(model_id, "test") && bytes == strlen(json));
    assert(strstr(json, "instructions") && strstr(json, "雪") && strstr(json, "tool_calls"));
    assert(strstr(json, "reasoning_details") && strstr(json, "tool_call_id") && strstr(json, "schema marker"));
    *tokens = counter->tokens;
    return counter->rc;
}

static void request_budget(void)
{
    const char args[] = "{\"x\":1}";
    const char opaque[] = "{\"reasoning_details\":[]}";
    const char tools[] = "[{\"type\":\"function\",\"function\":{\"name\":\"echo\",\"description\":\"schema marker\",\"parameters\":{}}}]";
    cog_message_tool_call_t call = {"c", "echo", args, sizeof(args)-1U};
    cog_message_opaque_t continuation = {"openrouter.chat-completions", "json-v1",
        (const unsigned char *)opaque, sizeof(opaque)-1U};
    cog_message_t history[] = {
        {.role=COG_MESSAGE_ROLE_SYSTEM, .content="instructions", .content_len=12U},
        {.role=COG_MESSAGE_ROLE_USER, .content="雪", .content_len=sizeof("雪")-1U},
        {.role=COG_MESSAGE_ROLE_ASSISTANT, .tool_calls=&call, .tool_call_count=1U,
         .opaque=&continuation, .opaque_count=1U},
        {.role=COG_MESSAGE_ROLE_TOOL, .tool_call_id="c", .content="result", .content_len=6U}
    };
    cog_provider_request_t r = request;
    r.messages = history; r.message_count = 4U; r.tools_json = tools; r.tools_json_len = sizeof(tools)-1U;
    cog_model_t chosen = model;
    cog_model_table_t registry = {&chosen, 1U};
    cog_endpoint_t target = endpoint; target.models = &registry;
    cog_chat_request_budget_t budget;
    for (uint32_t window = 19U; window <= 22U; ++window) {
        chosen.context_window = window;
        cog_provider_t *p = NULL;
        assert(cog_provider_connect(&target, &p) == COG_OK);
        struct fixture_counter counter = {.tokens=20U, .rc=COG_OK};
        assert(cog_chat_completions_set_counter(p, count_fixture, &counter) == COG_OK);
        counter.rc = COG_ERROR_IO;
        expect_preflight(p, &r, COG_PROVIDER_PREFLIGHT_COMPLETE, COG_ERROR_IO);
        counter.rc = COG_OK;
        size_t before_net = net_calls;
        if (window <= 20U) {
            assert(cog_provider_send(p, &r) == COG_ERROR_LIMIT && before_net == net_calls);
            assert(cog_chat_completions_last_budget(p, &budget) == COG_ERROR_NOT_FOUND);
        } else {
            assert(cog_provider_send(p, &r) == COG_OK);
            assert(cog_chat_completions_last_budget(p, &budget) == COG_OK);
            assert(budget.method == COG_CHAT_COUNT_MODEL_TOKENIZER && budget.input_tokens == 20U);
            assert(budget.requested_output == r.max_tokens && budget.allowed_output == window-20U);
            assert(budget.context_window == window && !budget.reported_input_known);
            assert(strstr(captured, window == 21U ? "\"max_tokens\":1," : "\"max_tokens\":2,"));
            assert(budget.body_bytes == strlen(captured));
            assert(cog_chat_completions_set_counter(p, NULL, NULL) == COG_ERROR_INVALID_STATE);
        }
        stop(p);
    }
    /* Unknown window retains its output ceiling; an unrecognized tokenizer
     * falls back to the full rendered entity including its Unicode and tools. */
    chosen.context_window = 0U;
    cog_provider_t *p = NULL;
    struct fixture_counter unknown = {.rc=COG_ERROR_UNSUPPORTED};
    assert(cog_provider_connect(&target, &p) == COG_OK);
    assert(cog_chat_completions_set_counter(p, count_fixture, &unknown) == COG_OK);
    assert(cog_provider_send(p, &r) == COG_OK);
    assert(cog_chat_completions_last_budget(p, &budget) == COG_OK);
    assert(budget.method == COG_CHAT_COUNT_WIRE_ESTIMATE && !budget.context_window);
    assert(budget.allowed_output == r.max_tokens && budget.body_bytes == strlen(captured));
    assert(budget.input_tokens == budget.body_bytes - 3U + 16U + 8U * r.message_count);
    size_t wire_bytes = budget.body_bytes;
    stop(p);
    for (size_t limit = wire_bytes - 1U; limit <= wire_bytes + 1U; ++limit) {
        assert(cog_provider_connect(&target, &p) == COG_OK);
        assert(cog_chat_completions_set_body_limit(p, limit) == COG_OK);
        size_t before = net_calls;
        assert(cog_provider_send(p, &r) == (limit < wire_bytes ? COG_ERROR_LIMIT : COG_OK));
        assert(net_calls == before + (limit >= wire_bytes ? 1U : 0U));
        stop(p);
    }
    chosen.context_window = 1024U;
    char large[8192];
    const char *description = strstr(tools, "schema marker");
    size_t description_offset = (size_t)(description - tools);
    memcpy(large, tools, description_offset);
    memset(large + description_offset, 'x', 6000U);
    strcpy(large + description_offset + 6000U, description);
    r.tools_json = large; r.tools_json_len = strlen(large);
    assert(cog_provider_connect(&target, &p) == COG_OK);
    size_t before = net_calls;
    assert(cog_provider_send(p, &r) == COG_ERROR_LIMIT && net_calls == before);
    stop(p);
}
static const unsigned char fixture_png[] = {
        0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d,
        0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,
        0x08, 0x02, 0x00, 0x00, 0x00, 0x90, 0x77, 0x53, 0xde, 0x00, 0x00, 0x00,
        0x0c, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9c, 0x63, 0x10, 0x54, 0x32, 0x06,
        0x00, 0x00, 0xae, 0x00, 0x67, 0x15, 0x1e, 0xa1, 0x5f, 0x00, 0x00, 0x00,
        0x00, 0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82,
    };
static const unsigned char fixture_wave[] = {
        0x52, 0x49, 0x46, 0x46, 0x26, 0x00, 0x00, 0x00, 0x57, 0x41, 0x56, 0x45,
        0x66, 0x6d, 0x74, 0x20, 0x10, 0x00, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00,
        0xc0, 0x5d, 0x00, 0x00, 0x80, 0xbb, 0x00, 0x00, 0x02, 0x00, 0x10, 0x00,
        0x64, 0x61, 0x74, 0x61, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00,
    };
static const unsigned char fixture_mp4[] = {
        0x00, 0x00, 0x00, 0x18, 0x66, 0x74, 0x79, 0x70, 0x69, 0x73, 0x6f, 0x6d,
        0x00, 0x00, 0x02, 0x00, 0x69, 0x73, 0x6f, 0x6d, 0x69, 0x73, 0x6f, 0x32,
    };
static const char media_id[] = "0123456789abcdef0123456789abcdef";

static cog_result_t read_fixture(void *context, const char *id, uint64_t position, void *dst,
                                 size_t capacity, size_t *written)
{
    size_t *reads = context;
    ++*reads;
    const unsigned char *asset = fixture_png;
    size_t count = sizeof(fixture_png);
    if (!strcmp(id,"00000000000000000000000000000002")) { asset = fixture_wave; count = sizeof(fixture_wave); }
    else if (!strcmp(id,"00000000000000000000000000000003")) { asset = fixture_mp4; count = sizeof(fixture_mp4); }
    else assert(!strcmp(id, media_id));
    if (position > count) return COG_ERROR_INVALID_ARG;
    size_t n = count - (size_t)position;
    if (n > capacity) n = capacity;
    if (n > 2U) n = 2U; /* Short reads, including across base64 triples. */
    memcpy(dst, asset + position, n);
    *written = n;
    return COG_OK;
}

static void media_turn(void)
{
    static const char both[] = "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"image\","
        "\"images\":[{\"type\":\"image_url\",\"image_url\":{\"url\":\"data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAIAAACQd1PeAAAADElEQVR4nGMQVDIGAACuAGcVHqFfAAAAAElFTkSuQmCC\"}},"
        "{\"type\":\"image_url\",\"image_url\":{\"url\":\"data:image/jpeg;base64,/9j/\"}}]},"
        "\"finish_reason\":\"stop\"}]}\n\ndata: [DONE]\n\n";
    cog_message_part_t parts[] = {
        {.kind=COG_PART_TEXT,.text="first",.text_len=5},
        {.kind=COG_PART_IMAGE,.mime_type="image/png",.asset_id=media_id,.byte_size=sizeof(fixture_png)},
        {.kind=COG_PART_TEXT,.text="second",.text_len=6},
        {.kind=COG_PART_AUDIO,.mime_type="audio/wav",.asset_id="00000000000000000000000000000002",.byte_size=sizeof(fixture_wave)},
        {.kind=COG_PART_VIDEO,.mime_type="video/mp4",.asset_id="00000000000000000000000000000003",.byte_size=sizeof(fixture_mp4)}
    };
    size_t reads = 0;
    cog_message_t message = {.role=COG_MESSAGE_ROLE_USER,.parts=parts,.part_count=5};
    cog_provider_request_t r = request;
    r.messages = &message;
    r.message_count = 1;
    r.media_context = &reads;
    r.media_read = read_fixture;
    r.requested_outputs = COG_MODEL_CAPABILITY_TEXT_OUTPUT | COG_MODEL_CAPABILITY_IMAGE_OUTPUT;

    cog_provider_t *p = NULL;
    cog_model_t offering = model;
    cog_model_table_t table = {&offering,1};
    cog_endpoint_t target = endpoint;
    target.models = &table;
    assert(cog_provider_connect(&target,&p)==COG_OK);
    expect_preflight(p,&r,COG_PROVIDER_PREFLIGHT_COMPLETE,COG_ERROR_UNSUPPORTED);
    assert(!reads);
    stop(p);
    offering.capabilities |= COG_MODEL_MEDIA_CAPABILITIES | COG_MODEL_CAPABILITY_TEXT_OUTPUT;
    assert(cog_provider_connect(&target,&p)==COG_OK);
    parts[4].mime_type = "video/unknown";
    expect_preflight(p,&r,COG_PROVIDER_PREFLIGHT_COMPLETE,COG_ERROR_UNSUPPORTED);
    assert(!reads);
    parts[4].mime_type = "video/mp4";
    parts[1].byte_size = UINT64_MAX;
    expect_preflight(p,&r,COG_PROVIDER_PREFLIGHT_COMPLETE,COG_ERROR_LIMIT);
    assert(!reads);
    parts[1].byte_size = sizeof(fixture_png) - 1U;
    expect_preflight(p,&r,COG_PROVIDER_PREFLIGHT_COMPLETE,COG_ERROR_PROTOCOL);
    parts[1].byte_size = sizeof(fixture_png);
    expect_preflight(p,&r,COG_PROVIDER_PREFLIGHT_COMPLETE,COG_OK);
    wire = both; wire_len = strlen(wire); fragment = 3U; fixture_now = 0U;
    forbid_alloc = true;
    assert(cog_provider_send(p,&r)==COG_OK);
    assert(strstr(captured,"\"modalities\":[\"text\",\"image\"]"));
    const char *first = strstr(captured,"\"text\":\"first\"");
    const char *img = strstr(captured,"data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAIAAACQd1PeAAAADElEQVR4nGMQVDIGAACuAGcVHqFfAAAAAElFTkSuQmCC");
    const char *second = strstr(captured,"\"text\":\"second\"");
    const char *audio = strstr(captured,"\"input_audio\":{\"data\":\"UklGRiYAAABXQVZFZm10IBAAAAABAAEAwF0AAIC7AAACABAAZGF0YQIAAAAAAA==\",\"format\":\"wav\"}");
    const char *video = strstr(captured,"data:video/mp4;base64,AAAAGGZ0eXBpc29tAAACAGlzb21pc28y");
    assert(first && img && second && audio && video && first < img && img < second && second < audio && audio < video);
    char bytes[256];
    cog_provider_delta_t d = obtain(p,bytes,sizeof(bytes));
    assert(d.kind == COG_PROVIDER_DELTA_TEXT && !strcmp(d.data,"image"));
    size_t required = 0;
    uint64_t deadline;
    assert(cog_provider_poll(p,++fixture_now,&deadline)==COG_OK);
    assert(cog_provider_next(p,&d,bytes,1,&required)==COG_ERROR_OVERFLOW && required > sizeof(fixture_png));
    d = obtain(p,bytes,sizeof(bytes));
    assert(d.kind == COG_PROVIDER_DELTA_MEDIA && !strcmp(d.media_type,"image/png"));
    assert(d.data_len == sizeof(fixture_png) && !memcmp(d.data,fixture_png,d.data_len));
    d = obtain(p,bytes,sizeof(bytes));
    assert(d.kind == COG_PROVIDER_DELTA_MEDIA && !strcmp(d.media_type,"image/jpeg") && d.data_len==3);
    d = obtain(p,bytes,sizeof(bytes));
    assert(d.kind == COG_PROVIDER_DELTA_FINISH && d.outcome==COG_OK);
    stop(p);

    static const char *const invalid_urls[] = {"https://host.invalid/signed?token=x",
        "data:image/png;base64,iVBORw0KGg=A", "data:image/webp;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAIAAACQd1PeAAAADElEQVR4nGMQVDIGAACuAGcVHqFfAAAAAElFTkSuQmCC"};
    for (size_t i=0; i<sizeof(invalid_urls)/sizeof(invalid_urls[0]); ++i) {
        char body[512];
        int n = snprintf(body,sizeof(body),"{\"choices\":[{\"index\":0,\"message\":{\"images\":[{"
            "\"image_url\":{\"url\":\"%s\"}}]},\"finish_reason\":\"stop\"}]}",invalid_urls[i]);
        assert(n > 0 && (size_t)n < sizeof(body));
        wire=body; wire_len=(size_t)n; fragment=29; fixture_now=0;
        r.stream=false;
        assert(cog_provider_connect(&target,&p)==COG_OK);
        assert(cog_provider_send(p,&r)==COG_OK);
        d=obtain(p,bytes,sizeof(bytes));
        assert(d.kind==COG_PROVIDER_DELTA_FINISH && d.outcome==(i==0 ? COG_ERROR_UNSUPPORTED : COG_ERROR_PROTOCOL));
        stop(p);
    }
}

static void audio_turn(void)
{
    static const char audio[] =
        "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"spoken: \",\"audio\":{"
        "\"id\":\"clip\",\"transcript\":\"Hi\",\"data\":\"A\"}}}]}\n\n"
        "data: {\"choices\":[{\"index\":0,\"delta\":{\"audio\":{\"data\":\"AEC/w==\"}},\"finish_reason\":\"stop\"}]}\n\n"
        "data: [DONE]\n\n";
    cog_model_t offering = model;
    offering.capabilities |= COG_MODEL_CAPABILITY_AUDIO_OUTPUT;
    cog_model_table_t table = {&offering,1U};
    cog_endpoint_t target = endpoint;
    target.models = &table;
    cog_provider_request_t r = request;
    r.requested_outputs = COG_MODEL_CAPABILITY_TEXT_OUTPUT | COG_MODEL_CAPABILITY_AUDIO_OUTPUT;
    cog_provider_t *p = NULL;
    assert(cog_provider_connect(&target,&p)==COG_OK);
    r.stream = false;
    expect_preflight(p,&r,COG_PROVIDER_PREFLIGHT_COMPLETE,COG_ERROR_UNSUPPORTED);
    r.stream = true;
    wire=audio; wire_len=strlen(wire); fixture_now=0; fragment=3;
    forbid_alloc=true;
    assert(cog_provider_send(p,&r)==COG_OK);
    assert(strstr(captured,"\"modalities\":[\"text\",\"audio\"]") && strstr(captured,"\"format\":\"pcm16\""));
    char out[256];
    cog_provider_delta_t d=obtain(p,out,sizeof(out));
    assert(d.kind==COG_PROVIDER_DELTA_TEXT && !strcmp(d.data,"spoken: Hi"));
    d=obtain(p,out,sizeof(out));
    assert(d.kind==COG_PROVIDER_DELTA_MEDIA && !strcmp(d.media_type,"audio/wav"));
    assert(d.data_len==48U && !memcmp(d.data,"RIFF",4U) && !memcmp(d.data+8U,"WAVEfmt ",8U));
    static const unsigned char samples[]={0,1,2,255};
    assert((unsigned char)d.data[40]==4U && !memcmp(d.data+44U,samples,sizeof(samples)));
    d=obtain(p,out,sizeof(out));
    assert(d.kind==COG_PROVIDER_DELTA_FINISH && d.outcome==COG_OK);
    stop(p);

    static const char partial[] = "data: {\"choices\":[{\"index\":0,\"delta\":{\"audio\":{\"data\":\"AAA\"}},"
        "\"finish_reason\":\"stop\"}]}\n\ndata: [DONE]\n\n";
    wire=partial; wire_len=strlen(wire); fixture_now=0;
    assert(cog_provider_connect(&target,&p)==COG_OK);
    assert(cog_provider_send(p,&r)==COG_OK);
    d=obtain(p,out,sizeof(out));
    assert(d.kind==COG_PROVIDER_DELTA_FINISH && d.outcome==COG_ERROR_PROTOCOL);
    stop(p);
    wire=audio; wire_len=strlen(wire); fixture_now=0;
    assert(cog_provider_connect(&target,&p)==COG_OK);
    assert(cog_provider_send(p,&r)==COG_OK);
    d=obtain(p,out,sizeof(out));
    assert(d.kind==COG_PROVIDER_DELTA_TEXT);
    assert(cog_provider_cancel(p)==COG_OK);
    d=obtain(p,out,sizeof(out));
    assert(d.kind==COG_PROVIDER_DELTA_FINISH && d.outcome==COG_ERROR_ABORTED);
    stop(p);
}
int main(void)
{
    audio_turn();
    media_turn();
    allocation_counter_control();
    request_budget();
    opaque_recognized_fields();
    opaque_unknown_roundtrip_and_tool_gate();
    preflight_profile();
    preflight_state_and_limits();
    additional_capacity_checks();
    depth_boundary();
    transport_errors();
    constructor_failures();
    request_copy_and_opaque();
    terminal_and_opaque();
    valid();
    overflow_cancel();
    failures();
    nonstream_opaque_final_array();
    nonstream_opaque_entry_boundaries();
    printf("OpenRouter retained fixture checks passed (%zu constructor "
           "allocations)\n",
           allocations);
    return 0;
}
