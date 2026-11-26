/** @file ui_fixture.c @brief An offline frontend driving the public C runtime. */
#include <cog/mock_provider.h>
#include <cog/provider_vtable.h>
#include <cog/runtime.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "UI fixture:%d: %s\n", __LINE__, #condition); \
        exit(1); \
    } \
} while (0)

#define TEXT(s) {.kind = COG_PROVIDER_DELTA_TEXT, .data = (s), .data_len = sizeof(s) - 1U}
#define STOP {.kind = COG_PROVIDER_DELTA_FINISH, .finish_reason = COG_FINISH_REASON_STOP}
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

#define PARTIAL "## Café\n\nA **"
#define FOLLOWUP "## Recovered\n\n**OK**"
#define FAILED_PREFIX "Partial provider output"

static const cog_provider_delta_t ui_events[] = {
    TEXT(PARTIAL), TEXT("cancelled tail**"), STOP,
    TEXT("## Recovered\n\n"), TEXT("**OK**"), STOP,
    TEXT(FAILED_PREFIX),
    {.kind = COG_PROVIDER_DELTA_FINISH, .finish_reason = COG_FINISH_REASON_ERROR,
     .outcome = COG_ERROR_UNAVAILABLE},
};

static cog_endpoint_t endpoint(const cog_mock_delta_script_t *script)
{
    static const cog_model_t model = {
        .id = "ui-fixture", .name = "UI fixture", .capabilities = COG_MODEL_CAPABILITY_STREAMING,
    };
    static const cog_model_table_t models = {&model, 1U};
    return (cog_endpoint_t){
        .name = "ui-fixture", .vtable = &cog_mock_delta_provider_vtable,
        .models = &models, .implementation_config = script, .generation = 1U,
    };
}

static void provider_contract(void)
{
    static const cog_provider_delta_t events[] = {
        TEXT("first"), TEXT("discard"), STOP, TEXT("next"), STOP,
    };
    cog_mock_delta_script_t script = {
        .deltas = events, .count = COUNT(events), .delay_ms = 10U, .repeat = 1U,
    };
    cog_endpoint_t ep = endpoint(&script);
    cog_provider_t *first = NULL, *second = NULL;
    script.count = 4097U;
    CHECK(cog_provider_connect(&ep, &first) == COG_ERROR_LIMIT && first == NULL);
    script.count = 1U;
    CHECK(cog_provider_connect(&ep, &first) == COG_ERROR_INVALID_ARG && first == NULL);
    script.count = COUNT(events);
    CHECK(cog_provider_connect(&ep, &first) == COG_OK);
    CHECK(cog_provider_connect(&ep, &second) == COG_OK);

    char input[] = "original";
    cog_message_t message = {
        .role = COG_MESSAGE_ROLE_USER, .content = input, .content_len = sizeof(input) - 1U,
    };
    cog_provider_request_t request = {
        .model_id = "ui-fixture", .messages = &message, .message_count = 1U, .stream = true,
    };
    CHECK(cog_provider_send(first, &request) == COG_OK);
    memset(input, 'x', sizeof(input) - 1U);
    uint64_t deadline = 0U;
    size_t required = 0U;
    char storage[16];
    cog_provider_delta_t delta = {0};
    CHECK(cog_provider_poll(first, 100U, &deadline) == COG_OK && deadline == 110U);
    CHECK(cog_provider_poll(first, 109U, &deadline) == COG_OK && deadline == 110U);
    CHECK(cog_provider_next(first, &delta, storage, sizeof(storage), &required) == COG_ERROR_AGAIN);
    CHECK(cog_provider_poll(first, 110U, &deadline) == COG_OK);
    CHECK(cog_provider_next(first, &delta, NULL, 0U, &required) == COG_ERROR_OVERFLOW);
    CHECK(required == sizeof("first") && delta.sequence == 0U);
    CHECK(cog_provider_cancel(first) == COG_OK);
    CHECK(cog_provider_next(first, &delta, storage, sizeof(storage), &required) == COG_OK);
    CHECK(delta.kind == COG_PROVIDER_DELTA_TEXT && delta.sequence == 1U && strcmp(delta.data, "first") == 0);
    CHECK(cog_provider_next(first, &delta, storage, sizeof(storage), &required) == COG_OK);
    CHECK(delta.kind == COG_PROVIDER_DELTA_FINISH && delta.sequence == 2U && delta.outcome == COG_ERROR_ABORTED);
    CHECK(cog_provider_next(first, &delta, storage, sizeof(storage), &required) == COG_ERROR_INVALID_STATE);

    char large[131072U];
    memset(large, 'z', sizeof(large));
    message.content = large;
    message.content_len = sizeof(large);
    request.model_id = "rejected";
    CHECK(cog_provider_send(first, &request) == COG_ERROR_LIMIT);
    cog_mock_state_t state;
    CHECK(cog_mock_provider_state(first, &state) == COG_OK);
    CHECK(state.send_count == 1U && state.cancel_count == 1U);
    CHECK(strcmp(state.last_request->model_id, "ui-fixture") == 0);
    CHECK(strcmp(state.last_request->messages[0].content, "original") == 0);

    message.content = input;
    message.content_len = sizeof(input) - 1U;
    request.model_id = "ui-fixture";
    CHECK(cog_provider_send(first, &request) == COG_OK);
    CHECK(cog_provider_poll(first, 200U, &deadline) == COG_OK && deadline == 210U);
    CHECK(cog_provider_poll(first, 210U, &deadline) == COG_OK);
    CHECK(cog_provider_next(first, &delta, storage, sizeof(storage), &required) == COG_OK);
    CHECK(delta.sequence == 1U && strcmp(delta.data, "next") == 0);
    CHECK(cog_provider_poll(first, 220U, &deadline) == COG_OK);
    CHECK(cog_provider_next(first, &delta, storage, sizeof(storage), &required) == COG_OK);
    CHECK(delta.kind == COG_PROVIDER_DELTA_FINISH && delta.outcome == COG_OK);

    CHECK(cog_provider_send(first, &request) == COG_OK);
    CHECK(cog_provider_poll(first, 230U, &deadline) == COG_OK);
    CHECK(cog_provider_poll(first, 240U, &deadline) == COG_OK);
    CHECK(cog_provider_next(first, &delta, storage, sizeof(storage), &required) == COG_OK);
    CHECK(delta.sequence == 1U && strcmp(delta.data, "first") == 0);
    CHECK(cog_provider_disconnect(first) == COG_OK);

    CHECK(cog_provider_send(second, &request) == COG_OK);
    CHECK(cog_provider_poll(second, 30U, &deadline) == COG_OK && deadline == 40U);
    CHECK(cog_provider_poll(second, 40U, &deadline) == COG_OK);
    CHECK(cog_provider_next(second, &delta, storage, sizeof(storage), &required) == COG_OK);
    CHECK(delta.sequence == 1U && strcmp(delta.data, "first") == 0);
    CHECK(cog_provider_disconnect(second) == COG_OK);
}

static cog_runtime_step_t step_runtime(cog_runtime_t *runtime, cog_result_t allowed_error)
{
    cog_runtime_step_t step = {0};
    cog_result_t result = cog_runtime_step(runtime, &step);
    CHECK(result == COG_OK || result == COG_ERROR_AGAIN || result == allowed_error);
    return step;
}

static bool text_is(const cog_runtime_view_item_t *item, const char *text)
{
    return item->text_bytes == strlen(text) && memcmp(item->text, text, item->text_bytes) == 0;
}

static cog_runtime_view_t await_assistant(cog_runtime_t *runtime, const char *text,
                                        cog_message_status_t status, cog_result_t allowed_error)
{
    for (unsigned i = 0U; i < 2000U; ++i) {
        cog_runtime_view_t view;
        cog_result_t result = cog_runtime_view(runtime, &view);
        if (result == COG_OK) {
            CHECK(view.serial != 0U && strcmp(view.session_id, "public-ui") == 0);
            CHECK(view.policy == NULL && view.offline_job_count == 0U);
            if (view.item_count != 0U) {
                const cog_runtime_view_item_t *tail = &view.items[view.item_count - 1U];
                if (tail->role == COG_MESSAGE_ROLE_ASSISTANT && tail->status == status &&
                    text_is(tail, text))
                    return view;
            }
            CHECK(cog_runtime_ack(runtime, view.serial) == COG_OK);
        } else {
            CHECK(result == COG_ERROR_AGAIN);
        }
        CHECK(!step_runtime(runtime, allowed_error).done);
    }
    fprintf(stderr, "Expected assistant publication with status %d: %s\n", (int)status, text);
    exit(1);
}

static void drain(cog_runtime_t *runtime, cog_result_t outcome)
{
    CHECK(cog_runtime_shutdown(runtime) == COG_OK);
    CHECK(cog_runtime_submit(runtime, "late", 4U, false) == COG_ERROR_INVALID_STATE);
    for (unsigned i = 0U; i < 2000U; ++i) {
        cog_runtime_view_t view;
        cog_result_t result = cog_runtime_view(runtime, &view);
        if (result == COG_OK)
            CHECK(cog_runtime_ack(runtime, view.serial) == COG_OK);
        else
            CHECK(result == COG_ERROR_AGAIN);
        cog_runtime_step_t step = step_runtime(runtime, outcome);
        if (step.done) {
            CHECK(step.outcome == outcome);
            return;
        }
    }
    CHECK(false);
}

static void frontend_contract(void)
{
    const cog_mock_delta_script_t script = {.deltas = ui_events, .count = COUNT(ui_events)};
    const cog_endpoint_t ep = endpoint(&script);
    const cog_runtime_config_t config = {
        .session_id = "public-ui",
        .store = {.backend = &cog_store_null_backend},
        .session = {.max_nodes = 32U, .max_payload_bytes = 262144U, .max_tool_calls_per_message = 4U},
        .provider = {.endpoint = &ep, .model_id = "ui-fixture"},
        .limits = {.max_input_bytes = 128U, .max_queued_inputs = 4U, .max_view_bytes = 65536U,
                   .max_context_bytes = 65536U, .max_tool_output_bytes = 4096U,
                   .max_instruction_bytes = 65536U, .max_events = 64U, .max_dispatch_per_step = 1U,
                   .max_output_tokens = 128U, .max_tool_rounds = 4U, .max_turn_ms = 10000U,
                   .max_tool_ms = 1000U, .max_retry_elapsed_ms = 1000U},
    };
    cog_runtime_t *runtime = NULL;
    CHECK(cog_runtime_new(&runtime, &config) == COG_OK);
    CHECK(cog_runtime_submit(runtime, "early", 5U, false) == COG_ERROR_INVALID_STATE);
    CHECK(cog_runtime_begin(runtime) == COG_OK);
    cog_runtime_view_t initial;
    CHECK(cog_runtime_view(runtime, &initial) == COG_OK && initial.item_count == 0U);
    CHECK(cog_runtime_submit(runtime, "blocked", 7U, false) == COG_ERROR_AGAIN);
    CHECK(cog_runtime_ack(runtime, initial.serial) == COG_OK);

    char input[] = "first prompt";
    CHECK(cog_runtime_submit(runtime, input, sizeof(input) - 1U, false) == COG_OK);
    memset(input, 'x', sizeof(input) - 1U);
    cog_runtime_view_t partial = await_assistant(runtime, PARTIAL, COG_MESSAGE_INCOMPLETE, COG_OK);
    CHECK(partial.item_count == 2U && text_is(&partial.items[0], "first prompt"));
    CHECK(cog_runtime_ack(runtime, partial.serial + 1U) == COG_ERROR_INVALID_STATE);
    CHECK(cog_runtime_submit(runtime, "blocked", 7U, true) == COG_ERROR_AGAIN);

    CHECK(cog_runtime_cancel(runtime) == COG_OK);
    bool drained = false;
    for (unsigned i = 0U; i < 16U && !drained; ++i) {
        cog_runtime_step_t step = step_runtime(runtime, COG_OK);
        CHECK(!step.done && step.publication_pending);
        drained = step.input_ready;
    }
    CHECK(drained);
    cog_runtime_view_t held;
    CHECK(cog_runtime_view(runtime, &held) == COG_OK && held.serial == partial.serial);
    CHECK(held.items == partial.items && text_is(&held.items[1], PARTIAL));
    CHECK(cog_runtime_ack(runtime, held.serial) == COG_OK);
    CHECK(cog_runtime_ack(runtime, held.serial) == COG_OK);

    cog_runtime_view_t cancelled = await_assistant(runtime, PARTIAL, COG_MESSAGE_CANCELLED, COG_OK);
    CHECK(cancelled.serial > held.serial && cancelled.continuation_required);
    CHECK(cog_runtime_ack(runtime, cancelled.serial) == COG_OK);
    CHECK(cog_runtime_ack(runtime, held.serial) == COG_ERROR_INVALID_STATE);

    CHECK(cog_runtime_submit(runtime, "fresh input", 11U, false) == COG_OK);
    cog_runtime_view_t complete = await_assistant(runtime, FOLLOWUP, COG_MESSAGE_COMPLETE, COG_OK);
    CHECK(!complete.continuation_required && complete.item_count >= 2U);
    CHECK(text_is(&complete.items[complete.item_count - 2U], "fresh input"));
    CHECK(cog_runtime_ack(runtime, complete.serial) == COG_OK);

    CHECK(cog_runtime_submit(runtime, "fail next", 9U, false) == COG_OK);
    cog_runtime_view_t partial_error = await_assistant(runtime, FAILED_PREFIX, COG_MESSAGE_INCOMPLETE, COG_OK);
    CHECK(cog_runtime_ack(runtime, partial_error.serial) == COG_OK);
    cog_runtime_view_t error = await_assistant(runtime, FAILED_PREFIX, COG_MESSAGE_INCOMPLETE, COG_ERROR_UNAVAILABLE);
    CHECK(error.serial > partial_error.serial && error.continuation_required && error.outcome == COG_ERROR_UNAVAILABLE);
    CHECK(cog_runtime_ack(runtime, error.serial) == COG_OK);
    drain(runtime, COG_ERROR_UNAVAILABLE);
    CHECK(cog_runtime_close(&runtime, COG_ERROR_UNAVAILABLE) == COG_ERROR_UNAVAILABLE && runtime == NULL);
}

int main(void)
{
    provider_contract();
    frontend_contract();
    puts("Public C API mock and UI lifecycle passed");
    return 0;
}
