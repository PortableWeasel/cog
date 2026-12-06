#include "app_internal.h"
#include "composition_internal.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>

int main(void)
{
    /* A coordinator retry after a lost receipt must never enqueue a second
       follow-up. No provider or transport is needed to exercise that boundary. */
    cli_executor_slot_t slots[3] = {0};
    cog_cli_host_runtime_t host = {.executors=slots, .bounds={.executors=3U}, .now_ms=1U};
    cli_executor_slot_t *slot = &slots[2];
    cog_cli_app_t *app = calloc(1U, sizeof(*app));
    assert(app);
    cli_execution_state_t execution = {.kind=COG_CLI_EXECUTION_LOCAL_CHILD, .drive=CLI_DRIVE_BEGUN};
    app->headless = &execution;
    app->opts.max_context_bytes = 64U;
    app->active = true;
    char text[CLI_INPUTS][65];
    for (size_t i = 0; i < CLI_INPUTS; ++i) app->inputs[i].text = text[i];
    unsigned char original[65];
    *slot = (cli_executor_slot_t){.app=app, .agent=1U, .started=true, .phase=CLI_SLOT_STARTED,
        .deadline_ms=100U, .command={.original={.data=original, .capacity=sizeof(original)}}};

    assert(cli_host_child_input(&host, slot, CLI_CHILD_QUEUE, "one", 3U, 10U) == COG_OK);
    assert(cli_host_child_input(&host, slot, CLI_CHILD_QUEUE, "one", 3U, 10U) == COG_OK);
    assert(app->input_order == 1U && !strcmp(app->inputs[0].text, "one"));
    assert(cli_host_child_input(&host, slot, CLI_CHILD_QUEUE, "two", 3U, 10U) == COG_ERROR_PROTOCOL);
    size_t appended = 1U;
    assert(cli_append_ready_inputs(app, NULL, &appended) == COG_OK && !appended);
    assert(app->inputs[0].used); /* Tool continuation cannot consume a next-turn message. */

    host.fixed.child_requests = 5U;
    slot->turn_request_credit = 2U;
    host.request_credit_used = 3U;
    app->cancelling = true; /* The active turn is already draining. */
    assert(cli_host_child_input(&host, slot, CLI_CHILD_INTERRUPT, NULL, 0U, 11U) == COG_OK);
    assert(slot->parent_interrupted && execution.parent_paused);
    assert(cli_host_child_input(&host, slot, CLI_CHILD_QUEUE, "one", 3U, 10U) == COG_ERROR_INVALID_STATE);
    assert(cli_host_child_input(&host, slot, CLI_CHILD_STEER, "new", 3U, 12U) == COG_OK);
    assert(!slot->parent_interrupted && !execution.parent_paused);
    assert(app->inputs[1].steering && app->inputs[1].continuation_authorized);
    assert(cli_host_child_input(&host, slot, CLI_CHILD_STEER, "new", 3U, 12U) == COG_OK);
    assert(host.request_credit_used == 5U);
    assert(cli_host_child_input(&host, slot, CLI_CHILD_QUEUE, "next", 4U, 13U) == COG_ERROR_LIMIT);
    assert(app->input_order == 2U);
    slot->turn_request_credit = 0U;

    for (size_t i = 2; i < CLI_INPUTS; ++i)
        assert(cli_host_child_input(&host, slot, CLI_CHILD_QUEUE, "next", 4U, 12U+i) == COG_OK);
    assert(cli_host_child_input(&host, slot, CLI_CHILD_STEER, "full", 4U, 99U) == COG_ERROR_LIMIT);
    assert(app->input_order == CLI_INPUTS);
    host.now_ms = slot->deadline_ms;
    assert(cli_host_child_input(&host, slot, CLI_CHILD_INTERRUPT, NULL, 0U, 100U) == COG_ERROR_TIMEOUT);
    assert(!execution.parent_paused);
    free(app);
    return 0;
}
