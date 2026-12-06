#include "app_internal.h"
#include "composition_internal.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>

static cog_handler_result_t observe(cog_core_t *core, const cog_event_t *event)
{
    (void)core; (void)event;
    return (cog_handler_result_t){COG_TRANSITION_SELF, COG_OK};
}

static void terminate_pending_input(cog_cli_host_runtime_t *host, cli_executor_slot_t *slot)
{
    static const cog_state_t transitions[] = {0U, COG_TRANSITION_END};
    static const cog_dispatch_entry_t dispatch[] = {
        {0U, COG_EVENT_SUBAGENT_SPAWN, observe, transitions},
        {0U, COG_EVENT_SUBAGENT_CANCEL, observe, transitions}};
    cog_session_t *session = NULL;
    cog_session_config_t config = {.id="control", .max_nodes=4U,
        .max_payload_bytes=4096U, .max_tool_calls_per_message=1U};
    assert(cog_session_new(&session, &config) == COG_OK);
    cog_core_config_t core = {.session=session, .dispatch_table=dispatch, .dispatch_table_size=2U,
        .max_agents=1U, .max_agent_message_bytes=1024U, .event_queue_capacity=8U,
        .pending_session_capacity=1U, .pending_messages_per_session=1U, .pending_message_bytes=16U};
    assert(cog_core_new(&host->control_core, &core) == COG_OK);
    cog_agent_config_t child = {.task="Inspect", .parent_session_id="control", .timeout_ms=100U};
    assert(cog_agent_spawn(host->control_core, &child, &slot->agent) == COG_OK);
    cli_control_lane_t outbound[CLI_HOST_LANES] = {0};
    cli_control_lane_t *lane = &outbound[COG_CLI_LANE_COMMAND - 1U];
    lane->pending_wire = 7U; lane->pending_valid = true;
    slot->outbound = outbound; slot->parent_control_pending = true;
    host->now_ms = 1U;
    assert(cli_host_child_input(host, slot, CLI_CHILD_TERMINATE, NULL, 0U, 101U) == COG_OK);
    assert(slot->cancel_latched && slot->parent_terminated && !slot->parent_control_pending);
    assert(!lane->pending_valid && lane->retired_through == 7U);
    assert(cli_host_child_input(host, slot, CLI_CHILD_TERMINATE, NULL, 0U, 101U) == COG_OK);
    cog_core_free(host->control_core);
    cog_session_free(session);
}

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
    terminate_pending_input(&host, slot);
    free(app);
    return 0;
}
