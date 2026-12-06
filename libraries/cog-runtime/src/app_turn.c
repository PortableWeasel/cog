/** @file app_turn.c @brief Static application transitions and fair service. */
#define _POSIX_C_SOURCE 200809L
#include "app_internal.h"
#include <cog/chat_completions.h>
#include "execution_internal.h"
#include "runtime_internal.h"
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/signalfd.h>
#include <unistd.h>

static void reset_turn(cog_cli_app_t *app)
{
    app->output_count = 0; app->media_text_end = 0;
    app->text_len = 0U; app->text[0] = '\0';
    app->stream_flush_at = 0U; app->stream_flushed = 0U;
    app->opaque_count = 0U; app->opaque_used = 0U;
    app->call_count = 0U; app->tool_index = 0U;
    app->sequence = 0U; app->delta_ready = false; app->assistant = NULL;
    memset(&app->usage, 0, sizeof(app->usage));
    for (size_t i = 0U; i < CLI_CALLS; i++) {
        app->calls[i].begun = false; app->calls[i].ended = false; app->calls[i].resumed_closed = false;
        app->calls[i].arguments[0] = '\0';
        app->calls[i].view = (cog_message_tool_call_t){0};
    }
}
static bool add_bytes(size_t *total, size_t length, size_t limit)
{
    if (length > limit - *total) return false;
    *total += length; return true;
}
cog_result_t cli_history_bytes_check(const cog_message_t *messages, size_t count, size_t size, size_t limit)
{
    if (size > limit) return COG_ERROR_LIMIT;
    for (size_t i = 0U; i < count; i++) {
        const cog_message_t *m = &messages[i];
        for (size_t j = 0; j < m->part_count; ++j) {
            const cog_message_part_t *part = &m->parts[j];
            if (!add_bytes(&size, part->text_len, limit) ||
                (part->asset_id && !add_bytes(&size, strlen(part->asset_id), limit)) ||
                (part->mime_type && !add_bytes(&size, strlen(part->mime_type), limit)))
                return COG_ERROR_LIMIT;
        }
        if (!add_bytes(&size, m->content_len, limit)) return COG_ERROR_LIMIT;
        if (m->name != NULL && !add_bytes(&size, strlen(m->name), limit)) return COG_ERROR_LIMIT;
        if (m->tool_call_id != NULL && !add_bytes(&size, strlen(m->tool_call_id), limit)) return COG_ERROR_LIMIT;
        for (size_t j = 0U; j < m->tool_call_count; j++) {
            const cog_message_tool_call_t *call = &m->tool_calls[j];
            if (!add_bytes(&size, strlen(call->id), limit) || !add_bytes(&size, strlen(call->name), limit) ||
                !add_bytes(&size, call->arguments_len, limit)) return COG_ERROR_LIMIT;
        }
        for (size_t j = 0U; j < m->opaque_count; j++)
            if (!add_bytes(&size, m->opaque[j].size, limit) ||
                !add_bytes(&size, strlen(m->opaque[j].namespace_id), limit) ||
                !add_bytes(&size, strlen(m->opaque[j].format), limit)) return COG_ERROR_LIMIT;
    }
    return COG_OK;
}
cog_result_t cog_cli_context_check(cog_cli_app_t *app, size_t count)
{
    size_t tools = (app->workspace || app->headless) ? app->tools_json_len : 0U;
    return cli_history_bytes_check(app->history, count, tools, app->opts.max_context_bytes);
}
static cog_result_t prepare_request(cog_cli_app_t *app, const cog_session_node_t *parent,
                                    const cog_message_t *extra, bool minimal, cog_provider_request_t *request,
                                    cog_session_summary_t *previous, bool *can_fold)
{
    size_t count = 0U;
    cog_result_t rc = cog_session_copy_history(app->session, parent, app->history, CLI_NODES, &count);
    if (rc != COG_OK) return rc;
    if (extra) {
        if (count == CLI_NODES) return COG_ERROR_LIMIT;
        app->history[count++] = *extra;
    }
    rc = cli_summary_project(app, parent, &count, minimal, previous, can_fold);
    if (rc == COG_OK) rc = cog_cli_context_check(app, count);
    if (rc != COG_OK) return rc;
    *request = (cog_provider_request_t){.model_id = app->opts.model_id,
        .messages = app->history, .message_count = count, .stream = true,
        .max_tokens = app->opts.max_output_tokens,
        .configuration_generation = app->configuration_generation};
    if (app->workspace != NULL || (app->headless != NULL && app->tools_json_len > 2U)) {
        request->tools_json = app->tools_json;
        request->tools_json_len = app->tools_json_len;
    }
    return cli_runtime_compile(app, request);
}

/* An idle submission has a stable parent and complete prospective history.
 * Reject it before persisting an input the socket client could otherwise
 * only recover from by forking. Busy/queued turns are checked at dispatch. */
cog_result_t cli_preflight_idle_message(cog_cli_app_t *app, const cog_message_t *input)
{
    cog_result_t compatible = cli_media_admit_model(app, input);
    if (compatible != COG_OK) return compatible;
    if (!app->provider || (app->provider->vtable != &cog_openrouter_provider_vtable &&
        app->provider->vtable != &cog_chat_completions_provider_vtable) ||
        app->active || app->ready_turn_events || app->turn_prepared || app->continuation_required ||
        app->future_provider || (app->runtime_owner && app->runtime_owner->future_selection))
        return COG_OK;
    for (size_t i = 0; i < CLI_INPUTS; ++i) if (app->inputs[i].used) return COG_OK;
    cog_provider_request_t request;
    cog_session_summary_t previous;
    bool can_fold = false;
    cog_result_t rc = prepare_request(app, app->fork_parent, input, false, &request, &previous, &can_fold);
    if (rc == COG_OK) rc = cog_provider_preflight(app->provider, &request, COG_PROVIDER_PREFLIGHT_COMPLETE);
    if (rc != COG_ERROR_LIMIT || !can_fold) return rc;
    rc = prepare_request(app, app->fork_parent, input, true, &request, &previous, &can_fold);
    return rc == COG_OK ? cog_provider_preflight(app->provider, &request, COG_PROVIDER_PREFLIGHT_COMPLETE) : rc;
}

cog_result_t cli_preflight_idle_input(cog_cli_app_t *app, const char *text, size_t bytes)
{
    const cog_message_t input = {.role = COG_MESSAGE_ROLE_USER, .content = text, .content_len = bytes};
    return cli_preflight_idle_message(app, &input);
}

static cog_turn_failure_t failure_evidence(const cog_provider_error_t *e)
{
    _Static_assert((int)COG_PROVIDER_ERROR_CONTEXT == (int)COG_TURN_CAUSE_CONTEXT,
                   "provider category mapping");
    cog_turn_failure_t f = {.known=true,.retryable=e->retryable,.replay_safe=e->replay_safe,
        .output_accepted=e->output_accepted,.retry_after_ms=e->retry_after_ms};
    if ((unsigned)e->kind <= (unsigned)COG_PROVIDER_ERROR_CONTEXT)
        f.category=(cog_turn_failure_category_t)e->kind;
    if (e->http_status >= 100 && e->http_status <= 599) f.http_status=(uint32_t)e->http_status;
    return f;
}

static void accepted_budget(cog_cli_app_t *app)
{
    cog_chat_request_budget_t b;
    cog_turn_diagnostic_t *d = &app->diagnostic;
    if (cog_chat_completions_last_budget(app->provider, &b) == COG_OK) {
        d->budget_known = true;
        d->tokenizer = b.method == COG_CHAT_COUNT_MODEL_TOKENIZER;
        d->input_tokens = b.input_tokens;
        d->context_window = b.context_window;
        d->requested_output = b.requested_output;
        d->allowed_output = b.allowed_output;
        d->body_bytes = b.body_bytes;
    }
    const cog_session_summary_t *summary = &app->compaction.used;
    d->summary_id = summary->summary_id;
    d->first_node_id = summary->first_node_id;
    d->last_node_id = summary->last_node_id;
    d->message_count = summary->message_count;
}

static cog_turn_outcome_t failure_outcome(cog_result_t reason, cog_turn_failure_category_t category)
{
    if (reason == COG_ERROR_INDETERMINATE || (reason == COG_ERROR_IO && category == COG_TURN_CAUSE_DEPENDENCY))
        return COG_TURN_UNCERTAIN;
    if (reason == COG_ERROR_TIMEOUT || category == COG_TURN_CAUSE_TIMEOUT) return COG_TURN_TIMEOUT;
    if (reason == COG_ERROR_ABORTED) return COG_TURN_CANCELLED;
    if (category == COG_TURN_CAUSE_CONTEXT) return COG_TURN_CONTEXT_OVERFLOW;
    return COG_TURN_ERROR;
}

cog_result_t cog_cli_begin_request(cog_cli_app_t *app, bool reset, cog_state_t *next)
{
    if (app->recovery || app->shutdown || app->cancelling) return COG_ERROR_INDETERMINATE;
    if (app->now - app->started_at >= app->opts.max_turn_ms) return COG_ERROR_TIMEOUT;
    if (app->request_serial == UINT64_MAX) return COG_ERROR_LIMIT;
    if (!app->observation_retry && !app->diagnostic_followup) app->diagnostic = (cog_turn_diagnostic_t){0};
    cog_result_t rc = cog_cli_observation_provider_begin(app);
    if (rc != COG_OK) return rc;
    cog_provider_request_t request;
    cog_session_summary_t previous;
    bool can_fold = false;
    const bool pressure = cli_summary_storage_pressure(app);
    rc = prepare_request(app, NULL, NULL, false, &request, &previous, &can_fold);
    cog_chat_request_budget_t budget = {0};
    if (rc == COG_OK) {
        if (cli_chat_compactable(app)) rc = cog_chat_completions_request_budget(app->provider, &request, &budget);
        else if (app->runtime_config.session.max_turn_events)
            rc = cog_provider_preflight(app->provider, &request, COG_PROVIDER_PREFLIGHT_COMPLETE);
    }
    if (can_fold && (rc == COG_ERROR_LIMIT || (rc == COG_OK &&
        (app->compaction.force || pressure || budget.allowed_output < budget.requested_output)))) {
        rc = cli_runtime_save_profile_selection(app);
        if (rc != COG_OK) return rc;
        rc = cli_summary_send(app, reset);
        app->compaction.state = rc == COG_OK ? CLI_SUMMARY_RUNNING : CLI_SUMMARY_FAILED;
        app->compaction.error = rc;
        ++app->display_sequence;
        if (rc == COG_OK) {
            app->compaction.force = false;
            return cli_execution_barrier(app, CLI_AFTER_TEXT, CLI_MODEL, next);
        }
    } else if (app->compaction.force && rc == COG_OK) rc = COG_ERROR_LIMIT;
    app->compaction.force = false;
    const bool local_limit = rc == COG_ERROR_LIMIT;
    if (local_limit && app->frontend && app->frontend->error)
        app->frontend->error(app, "Context budget exhausted. Shorten the input, fork earlier or select a larger model.", rc);
    if (rc == COG_OK) rc = cli_runtime_save_profile_selection(app);
    if (rc == COG_OK && app->runtime_config.session.max_turn_events) {
        /* A durable dispatch marker denotes possible transport admission. */
        rc = cog_session_start_turn_request(app->session);
        if (rc == COG_OK) rc = cog_cli_save(app);
        if (rc != COG_OK) app->recovery = true;
    }
    if(rc==COG_OK)rc = cog_provider_send(app->provider, &request);
    if (rc == COG_OK) {
        if (reset) reset_turn(app);
        app->active_requested_outputs = request.requested_outputs;
        app->compaction.used = previous;
        app->request_can_fold = can_fold;
        app->diagnostic_followup = false;
        accepted_budget(app);
        app->request_serial++; app->provider_active = true;
        *next = CLI_MODEL;
    }
    (void)cog_cli_observation_check(app, rc);
    if (rc != COG_OK) cog_cli_observation_provider_end(app, rc, 0);
    app->observation_retry = false;
    if (local_limit && app->headless && app->headless->socket_conversation) {
        reset_turn(app);
        app->diagnostic.failure.category = COG_TURN_CAUSE_CAPACITY;
        *next = CLI_IDLE;
        rc = cog_cli_finish_partial(app, rc);
    }
    return cog_cli_observation_check(app, rc);
}
static cog_result_t append_turn(cog_cli_app_t *app, cog_message_status_t status, bool calls)
{
    cog_message_t message = {.role = COG_MESSAGE_ROLE_ASSISTANT,
        .content = app->text, .content_len = app->text_len, .status = status,
        .opaque = app->opaque_count == 0U ? NULL : app->opaque,
        .opaque_count = app->opaque_count, .usage = app->usage};
    if (app->output_count) {
        cog_result_t rc = cli_media_text_end(app);
        if (rc != COG_OK) return rc;
        message.content = NULL; message.content_len = 0;
        message.parts = app->output_parts; message.part_count = app->output_count;
    }
    if (calls) {
        for (size_t i = 0U; i < app->call_count; i++) app->call_views[i] = app->calls[i].view;
        message.tool_calls = app->call_views; message.tool_call_count = app->call_count;
    }
    if (app->compaction.attempt > app->compaction_at_turn_start)
        app->diagnostic.compaction_event = cli_compaction_event(&app->compaction);
    app->diagnostic.usage_known = app->usage.tokens_known;
    app->diagnostic.reported_input = app->usage.input_tokens;
    app->diagnostic.reported_output = app->usage.output_tokens;
    cog_result_t rc = cog_session_append_diagnostic(app->session, &message, &app->diagnostic, &app->assistant);
    if (rc != COG_OK) {
        app->assistant_pending = true;
        app->assistant_error = rc;
        app->pending_assistant_status = status == COG_MESSAGE_CANCELLED ?
            COG_MESSAGE_CANCELLED : COG_MESSAGE_INCOMPLETE;
        return rc;
    }
    app->assistant_pending = false;
    app->display_sequence++;
    rc = cog_cli_save(app);
    if (rc == COG_ERROR_INDETERMINATE) app->recovery = true;
    if (rc == COG_OK && message.part_count && app->frontend && app->frontend->media)
        rc = app->frontend->media(app, app->assistant, false);
    if (rc == COG_OK && status == COG_MESSAGE_COMPLETE && app->opts.show_usage)
        rc = app->frontend != NULL && app->frontend->usage != NULL ? app->frontend->usage(app, app->assistant) : COG_OK;
    return rc;
}
cog_result_t cog_cli_finish_partial(cog_cli_app_t *app, cog_result_t reason)
{
    if (!app->active) return COG_OK;
    if (app->diagnostic.outcome <= COG_TURN_TOOL_CALLS)
        app->diagnostic.outcome = failure_outcome(reason, app->diagnostic.failure.category);
    app->diagnostic.code = reason;
    cog_result_t rc = append_turn(app, reason == COG_ERROR_ABORTED ? COG_MESSAGE_CANCELLED :
        COG_MESSAGE_INCOMPLETE, false);
    app->active = false; app->provider_active = false; app->continuation_required = true;
    if (app->frontend != NULL && app->frontend->text != NULL && app->frontend->text(app,"\n",1U) != COG_OK) return COG_ERROR_IO;
    if (rc == COG_OK && app->headless != NULL) {
        if (app->headless->policy_pending) {
            app->headless->policy_pending = false; app->headless->policy_retirement_pending = true;
            app->headless->retired_prompt_serial = app->headless->prompt_serial;
        }
        cog_state_t next;
        rc = cli_execution_barrier(app, CLI_AFTER_ASSISTANT_SAVE, CLI_IDLE, &next);
    }
    return rc;
}
bool cli_tool_round_limit_reached(const cog_cli_app_t *app)
{
    return app->deferred_error == COG_ERROR_LIMIT && app->rounds > app->opts.max_tool_rounds;
}

cog_result_t cli_finish_tool_round_limit(cog_cli_app_t *app)
{
    /* The over-limit proposal has its matching results durable. Close the
       current turn with a distinct leaf the controller can explicitly continue. */
    reset_turn(app);
    (void)snprintf(app->text, app->opts.max_context_bytes + 1U, "Tool-round limit reached (%u). "
        "Review the completed results and continue when ready.", app->opts.max_tool_rounds);
    app->text_len = strlen(app->text);
    app->diagnostic = (cog_turn_diagnostic_t){0};
    cog_result_t rc = cog_cli_finish_partial(app, COG_ERROR_LIMIT);
    if (rc == COG_OK) app->deferred_error = COG_OK;
    return rc;
}
static cog_result_t process_finish(cog_cli_app_t *app, cog_state_t *next)
{
    const cog_provider_delta_t *delta = &app->delta;
    app->provider_active = false;
    cog_result_t outcome = delta->outcome;
    cog_provider_error_t error = {0};
    cog_result_t error_result = cog_provider_get_error(app->provider, &error);
    (void)cog_cli_observation_check(app, COG_OK);
    if ((outcome == COG_OK || outcome == COG_ERROR_ABORTED) && app->deferred_error != COG_OK) outcome = app->deferred_error;
    const bool truncated = outcome == COG_OK && delta->finish_reason == COG_FINISH_REASON_LENGTH;
    if (truncated || (outcome == COG_OK && delta->finish_reason == COG_FINISH_REASON_CONTENT_FILTER))
        outcome = COG_ERROR_LIMIT;
    if (outcome == COG_OK && delta->finish_reason != COG_FINISH_REASON_STOP &&
        delta->finish_reason != COG_FINISH_REASON_TOOL_CALLS) outcome = COG_ERROR_PROTOCOL;
    if (outcome == COG_OK && delta->finish_reason == COG_FINISH_REASON_TOOL_CALLS) {
        if (app->call_count == 0U) outcome = COG_ERROR_PROTOCOL;
        for (size_t i = 0U; i < app->call_count; i++)
            if (!app->calls[i].begun || !app->calls[i].ended) outcome = COG_ERROR_PROTOCOL;
    } else if (outcome == COG_OK && app->call_count != 0U) outcome = COG_ERROR_PROTOCOL;
    cog_cli_observation_provider_end(app, outcome, error_result == COG_OK ? error.http_status : 0);
    if (error_result == COG_OK && error.kind == COG_PROVIDER_ERROR_CONTEXT &&
        app->request_can_fold && !app->compaction.retried && !app->accepted && !app->effects &&
        !app->cancelling && !app->shutdown && error.replay_safe && !error.output_accepted) {
        app->diagnostic.last_retry = failure_evidence(&error);
        ++app->diagnostic.retries;
        app->diagnostic_followup = true;
        app->compaction.retried = true; app->compaction.force = true;
        return cog_cli_begin_request(app, true, next);
    }
    if (outcome != COG_OK && outcome != COG_ERROR_ABORTED && !app->cancelling && !app->shutdown) {
        uint32_t delay = 100U;
        if (error_result == COG_OK && error.retry_after_ms != 0U) delay = error.retry_after_ms;
        if (delay > 5000U) delay = 5000U;
        uint64_t elapsed = app->now - app->started_at;
        if (app->observation_error == COG_OK && error_result == COG_OK && error.retryable && error.replay_safe && !error.output_accepted &&
            !app->accepted && !app->effects && app->retries < app->opts.max_retries &&
            elapsed < app->opts.max_retry_elapsed_ms &&
            delay < app->opts.max_retry_elapsed_ms - elapsed &&
            elapsed < app->opts.max_turn_ms && delay < app->opts.max_turn_ms - elapsed) {
            app->diagnostic.last_retry = failure_evidence(&error);
            ++app->diagnostic.retries;
            app->retries++; app->observation_retry = true;
            app->retry_at = app->now + delay; *next = CLI_BACKOFF;
            return COG_OK;
        }
    }
    if (outcome != COG_OK) {
        if (outcome != COG_ERROR_ABORTED && app->frontend != NULL && app->frontend->error != NULL) app->frontend->error(app,"provider error",outcome);
        if (error_result == COG_OK && error.code != COG_OK)
            app->diagnostic.failure = failure_evidence(&error);
        if (truncated) app->diagnostic.outcome = COG_TURN_TRUNCATED;
        else if (delta->finish_reason == COG_FINISH_REASON_CONTENT_FILTER)
            app->diagnostic.outcome = COG_TURN_FILTERED;
        else app->diagnostic.outcome = failure_outcome(outcome, app->diagnostic.failure.category);
        cog_result_t saved = cog_cli_finish_partial(app, outcome);
        *next = CLI_IDLE;
        if (saved != COG_OK) return saved;
        /* The terminal outcome is durable. A socket coordinator remains available
           for explicit continuation; persistence failures returned above remain fatal. */
        if (app->headless && app->headless->socket_conversation) return COG_OK;
        return outcome == COG_ERROR_ABORTED ? COG_OK : outcome;
    }
    app->diagnostic.outcome = app->call_count ? COG_TURN_TOOL_CALLS : COG_TURN_COMPLETED;
    cog_result_t rc = append_turn(app, COG_MESSAGE_COMPLETE, app->call_count != 0U);
    if (rc != COG_OK) return rc;
    if (app->call_count != 0U) {
        app->rounds++;
        if (app->rounds > app->opts.max_tool_rounds) {
            app->deferred_error = COG_ERROR_LIMIT; app->cancelling = true;
        }
        *next = CLI_POLICY;
    } else {
        app->active = false; *next = CLI_IDLE;
        if (app->frontend != NULL && app->frontend->text != NULL && app->frontend->text(app,"\n",1U) != COG_OK) return COG_ERROR_IO;
    }
    rc = cog_cli_observation_check(app, COG_OK);
    return rc == COG_OK ? cli_execution_barrier(app, CLI_AFTER_ASSISTANT_SAVE, *next, next) : rc;
}
static cog_result_t copy_opaque(cog_cli_app_t *app, const cog_message_opaque_t *opaque)
{
    if (app->opaque_count == CLI_OPAQUE || opaque->namespace_id == NULL || opaque->format == NULL ||
        (opaque->data == NULL && opaque->size != 0U)) return COG_ERROR_LIMIT;
    size_t a = strlen(opaque->namespace_id) + 1U, b = strlen(opaque->format) + 1U;
    size_t remaining = app->opts.max_context_bytes - app->opaque_used;
    if (a > remaining || b > remaining - a || opaque->size > remaining - a - b) return COG_ERROR_LIMIT;
    char *p = app->opaque_storage + app->opaque_used;
    cog_message_opaque_t value = {.namespace_id = p, .format = p + a,
        .data = (unsigned char *)p + a + b, .size = opaque->size};
    memcpy(p, opaque->namespace_id, a); memcpy(p + a, opaque->format, b);
    if (opaque->size != 0U) memcpy(p + a + b, opaque->data, opaque->size);
    app->opaque[app->opaque_count++] = value;
    app->opaque_used += a + b + opaque->size;
    return COG_OK;
}
static cog_result_t accept_delta(cog_cli_app_t *app, cog_state_t *next)
{
    const cog_provider_delta_t *d = &app->delta;
    if (app->compaction.active) {
        cli_compaction_t *c = &app->compaction;
        if (d->sequence != ++c->sequence) return COG_ERROR_PROTOCOL;
        if (d->kind == COG_PROVIDER_DELTA_TEXT && !app->cancelling) {
            if (d->data_len > COG_SUMMARY_TEXT_BYTES - c->length) {
                app->deferred_error = COG_ERROR_LIMIT;
                app->cancelling = true;
                return cog_provider_cancel(app->provider);
            }
            if (d->data_len) memcpy(c->text + c->length, d->data, d->data_len);
            c->length += d->data_len;
        } else if (d->kind == COG_PROVIDER_DELTA_FINISH) {
            c->active = false; app->provider_active = false;
            cog_result_t rc = d->outcome;
            if (app->deferred_error != COG_OK) rc = app->deferred_error;
            if (rc == COG_OK && (app->cancelling || app->shutdown)) rc = COG_ERROR_ABORTED;
            if (rc == COG_OK && (!c->length || d->finish_reason != COG_FINISH_REASON_STOP)) rc = COG_ERROR_LIMIT;
            cog_cli_observation_provider_end(app, rc, 0);
            if (rc == COG_OK) {
                c->pending.reference_bytes = strlen(c->references);
                memcpy(c->text + c->length, c->references, c->pending.reference_bytes + 1U);
                c->length += c->pending.reference_bytes;
                c->pending.text = c->text; c->pending.text_bytes = c->length;
                rc = cog_session_summary_add(app->session, &c->pending);
                if (rc == COG_OK) rc = cog_session_summary_view(app->session, NULL, &c->pending);
                if (rc == COG_OK) {
                    rc = cog_cli_save(app);
                    if (rc != COG_OK) {
                        c->state = CLI_SUMMARY_FAILED; c->error = rc;
                        app->recovery = true; return rc;
                    }
                }
            }
            c->state = rc == COG_OK ? CLI_SUMMARY_COMPLETED : CLI_SUMMARY_FAILED;
            c->error = rc; ++app->display_sequence;
            if (rc == COG_OK) {
                if (app->headless && app->headless->kind != COG_CLI_EXECUTION_LOCAL_CHILD &&
                    app->headless->kind != COG_CLI_EXECUTION_REMOTE_CHILD)
                    return cli_execution_barrier(app, CLI_AFTER_SUMMARY_SAVE, CLI_MODEL, next);
                return cog_cli_begin_request(app, c->reset, next);
            }
            if (rc != COG_ERROR_ABORTED && app->frontend && app->frontend->error)
                app->frontend->error(app, "Summary unavailable. Continue the leaf, fork earlier or select a larger model.", rc);
            reset_turn(app);
            cog_provider_error_t summary_error = {0};
            if (d->outcome != COG_OK && cog_provider_get_error(app->provider, &summary_error) == COG_OK &&
                summary_error.code != COG_OK)
                app->diagnostic.failure = failure_evidence(&summary_error);
            *next = CLI_IDLE;
            cog_result_t saved = cog_cli_finish_partial(app, rc);
            if (saved != COG_OK) return saved;
            return rc == COG_ERROR_ABORTED || (app->headless && app->headless->socket_conversation) ? COG_OK : rc;
        } else if (d->kind != COG_PROVIDER_DELTA_TEXT && d->kind != COG_PROVIDER_DELTA_USAGE &&
                   d->kind != COG_PROVIDER_DELTA_OPAQUE && !app->cancelling) {
            app->deferred_error = COG_ERROR_PROTOCOL; app->cancelling = true;
            return cog_provider_cancel(app->provider);
        }
        return COG_OK;
    }
    if (d->sequence != app->sequence + 1U || app->sequence == UINT64_MAX) return COG_ERROR_PROTOCOL;
    app->sequence = d->sequence;
    if (d->kind == COG_PROVIDER_DELTA_FINISH) return process_finish(app, next);
    if (d->kind == COG_PROVIDER_DELTA_USAGE) {
        app->provider_usage_seen = true;
        if (d->usage.currency != NULL) {
            size_t n = strlen(d->usage.currency);
            if (n >= sizeof(app->currency)) return COG_ERROR_LIMIT;
            memcpy(app->currency, d->usage.currency, n + 1U);
        }
        app->usage = d->usage;
        if (d->usage.currency != NULL) app->usage.currency = app->currency;
        return COG_OK;
    }
    app->accepted = true;
    if (d->kind == COG_PROVIDER_DELTA_TEXT) {
        if ((d->data == NULL && d->data_len != 0U) ||
            !cog_cli_text_valid(d->data, d->data_len)) return COG_ERROR_PROTOCOL;
        if (d->data_len > app->opts.max_context_bytes - app->text_len) return COG_ERROR_LIMIT;
        if (d->data_len != 0U) memcpy(app->text + app->text_len, d->data, d->data_len);
        app->text_len += d->data_len; app->text[app->text_len] = '\0';
        if (d->data_len != 0U && app->stream_flush_at == 0U && cog_store_stream_drafts(app->store))
            app->stream_flush_at = app->now > UINT64_MAX - COG_RUNTIME_STREAM_FLUSH_MS ?
                UINT64_MAX : app->now + COG_RUNTIME_STREAM_FLUSH_MS;
        app->display_sequence++;
        if (app->frontend != NULL && app->frontend->text != NULL &&
            app->frontend->text(app,d->data,d->data_len) != COG_OK) return COG_ERROR_IO;
        return cli_execution_barrier(app, CLI_AFTER_TEXT, CLI_MODEL, next);
    }
    if (d->kind == COG_PROVIDER_DELTA_MEDIA) {
        cog_result_t rc = cli_media_delta(app, d);
        return rc == COG_OK ? cli_execution_barrier(app, CLI_AFTER_TEXT, CLI_MODEL, next) : rc;
    }
    if (d->kind == COG_PROVIDER_DELTA_OPAQUE) return copy_opaque(app, &d->opaque);
    if (d->tool_index >= CLI_CALLS) return COG_ERROR_LIMIT;
    cli_call_t *call = &app->calls[d->tool_index];
    if (d->kind == COG_PROVIDER_DELTA_TOOL_BEGIN) {
        if (call->begun || d->tool_call_id == NULL || d->tool_name == NULL ||
            *d->tool_call_id == '\0' || *d->tool_name == '\0' ||
            strlen(d->tool_call_id) >= CLI_ID_BYTES || strlen(d->tool_name) >= CLI_ID_BYTES)
            return COG_ERROR_PROTOCOL;
        for (size_t i = 0U; i < CLI_CALLS; i++) if (app->calls[i].begun &&
            strcmp(app->calls[i].id, d->tool_call_id) == 0) return COG_ERROR_PROTOCOL;
        strcpy(call->id, d->tool_call_id); strcpy(call->name, d->tool_name);
        call->begun = true;
        call->view = (cog_message_tool_call_t){call->id, call->name, call->arguments, 0U};
        if (app->call_count <= d->tool_index) app->call_count = d->tool_index + 1U;
        return COG_OK;
    }
    if (!call->begun || call->ended || d->tool_call_id == NULL || strcmp(call->id, d->tool_call_id) != 0)
        return COG_ERROR_PROTOCOL;
    if (d->kind == COG_PROVIDER_DELTA_TOOL_ARGUMENTS) {
        if (d->data == NULL || d->data_len >= CLI_ARGUMENT_BYTES - call->view.arguments_len)
            return COG_ERROR_LIMIT;
        memcpy(call->arguments + call->view.arguments_len, d->data, d->data_len);
        call->view.arguments_len += d->data_len; call->arguments[call->view.arguments_len] = '\0';
        return COG_OK;
    }
    if (d->kind == COG_PROVIDER_DELTA_TOOL_END) { call->ended = true; return COG_OK; }
    return COG_ERROR_PROTOCOL;
}
/* The owner is single-threaded. Taking the ordered slot list here fixes
 * membership before appending any message or invoking the provider. */
cog_result_t cli_append_ready_inputs(cog_cli_app_t *app, cli_input_t *wake, size_t *appended)
{
    if (app->runtime_config.session.max_turn_events && app->ready_turn_events) {
        cog_result_t rc = cog_session_commit_ready_turn_events(app->session, app->turn_branch,
            app->fork_parent, appended);
        if (rc == COG_OK) { app->ready_turn_events = 0; app->fork_parent = NULL; }
        return rc;
    }
    cli_input_t *slots[CLI_INPUTS];
    cog_turn_event_t batch[CLI_INPUTS];
    size_t count = 0U;
    *appended = 0U;
    for (size_t i = 0U; i < CLI_INPUTS; ++i) {
        cli_input_t *slot = &app->inputs[i];
        if (!slot->used || slot->parent_followup || (!slot->queued && slot != wake)) continue;
        size_t pos = count;
        while (pos > 0U && slots[pos - 1U]->order > slot->order) {
            slots[pos] = slots[pos - 1U];
            --pos;
        }
        slots[pos] = slot;
        ++count;
    }
    if (count == 0U) return COG_OK;
    for (size_t i = 0U; i < count; ++i) {
        const cli_input_t *slot = slots[i];
        batch[i] = (cog_turn_event_t){.kind=COG_TURN_USER, .source_id=0U, .ordinal=slot->order,
            .text=slot->part_count ? NULL : slot->text, .text_bytes=slot->part_count ? 0 : slot->length,
            .parts=slot->part_count ? slot->parts : NULL, .part_count=slot->part_count,
            .requested_outputs=slot->requested_outputs};
    }
    cog_result_t rc = cog_session_append_turn_events(app->session, batch, count);
    if (rc != COG_OK) return rc;
    for (size_t i = 0U; i < count; ++i) slots[i]->used = false;
    *appended = count;
    return COG_OK;
}

static cog_handler_result_t input(cog_core_t *core, const cog_event_t *event)
{
    cog_cli_app_t *app = cog_core_user(core);
    cog_handler_result_t r = {COG_TRANSITION_SELF, COG_OK};
    const bool inbox = event->id == CLI_EVENT_INBOX;
    if (inbox) app->event_queued = false;
    cli_input_t *slot = NULL;
    for (size_t i = 0U; i < CLI_INPUTS; i++)
        if (event->payload == app->inputs[i].text && app->inputs[i].used) slot = &app->inputs[i];
    if ((slot && slot->parent_followup && app->headless && app->headless->parent_paused) ||
        app->active || (app->runtime_owner && app->runtime_owner->future_selection) || (app->headless != NULL && (app->headless->publication_pending ||
        app->headless->authority != CLI_AUTH_NORMAL))) {
        if (inbox) return r;
        if (slot != NULL) slot->queued = true;
        else r.status = cog_cli_app_queue(app, event->payload, event->payload_len);
        return r;
    }
    r.status = cog_cli_observation_check(app, COG_OK);
    if (r.status != COG_OK) return r;
    r.status = cog_cli_reload_activate(app);
    if (r.status == COG_ERROR_AGAIN) {
        if (inbox) { r.status = COG_OK; return r; }
        if (slot != NULL) { slot->queued = true; r.status = COG_OK; }
        else r.status = cog_cli_app_queue(app, event->payload, event->payload_len);
        return r;
    }
    if (r.status != COG_OK) return r;
    if (app->shutdown || app->recovery) { r.status = COG_ERROR_INDETERMINATE; return r; }
    cog_message_t message = {.role = COG_MESSAGE_ROLE_USER, .content = event->payload,
        .content_len = event->payload_len};
    cog_session_node_t *active = cog_session_active(app->session);
    if (slot && slot->part_count) {
        message.content = NULL; message.content_len = 0;
        message.parts = slot->parts; message.part_count = slot->part_count;
        message.requested_outputs = slot->requested_outputs;
    }
    if (inbox) {
        if (app->continuation_required) return r;
        if (app->turn_prepared) app->turn_prepared = false;
        else {
            if (!app->ready_turn_events) return r;
            size_t appended;
            r.status = cli_append_ready_inputs(app, NULL, &appended);
        }
    } else if (app->fork_parent != NULL) {
        r.status = cog_session_add_message(app->session, app->fork_parent, &message, NULL);
        if (r.status == COG_OK) app->fork_parent = NULL;
    } else if (active != NULL && cog_node_data(active)->message->status != COG_MESSAGE_COMPLETE) {
        if (slot == NULL || !slot->continuation_authorized) {
            if (slot != NULL) slot->queued = true;
            else r.status = cog_cli_app_queue(app, event->payload, event->payload_len);
            return r;
        }
        cog_session_node_t *safe = cog_node_parent(active), *fork = NULL;
        if (safe == NULL) { r.status = COG_ERROR_INVALID_STATE; return r; }
        r.status = cog_session_fork(app->session, safe, &fork);
        if (r.status == COG_OK) r.status = cog_session_add_message(app->session, fork, &message, NULL);
    } else if (app->runtime_owner != NULL && slot != NULL && !slot->parent_followup) {
        size_t appended;
        r.status = cli_append_ready_inputs(app, slot, &appended);
    } else r.status = cog_session_append(app->session, &message, NULL);
    if (slot != NULL) {
        if (r.status == COG_OK) slot->used = false;
        else slot->queued = true;
    }
    if (r.status != COG_OK) return r;
    app->display_sequence++;
    app->continuation_required = false;
    app->compaction_at_turn_start = app->compaction.attempt;
    app->compaction.retried = false; app->compaction.force = false; app->diagnostic_followup = false;
    app->active = true; app->accepted = false; app->effects = false;
    app->cancelling = false; app->retries = 0U; app->rounds = 0U; app->observation_retry = false;
    if (app->now > UINT64_MAX - app->opts.max_turn_ms) { r.status = COG_ERROR_LIMIT; return r; }
    app->deferred_error = COG_OK; app->started_at = app->now;
    app->safe_ancestor = cog_session_active(app->session);
    r.status = cog_cli_save(app);
    if (r.status == COG_OK && app->headless != NULL) {
        reset_turn(app);
        if (app->headless->kind == COG_CLI_EXECUTION_LOCAL_CHILD ||
            app->headless->kind == COG_CLI_EXECUTION_REMOTE_CHILD) {
            r.status = cog_cli_begin_request(app, false, &r.transition);
        } else r.status = cli_execution_barrier(app, CLI_AFTER_USER_SAVE, CLI_MODEL, &r.transition);
    } else if (r.status == COG_OK) {
        r.status = cog_cli_begin_request(app, true, &r.transition);
    }
    if (r.status != COG_OK) app->active = false;
    return r;
}
static cog_handler_result_t advance(cog_core_t *core, const cog_event_t *event)
{
    cog_cli_app_t *app = cog_core_user(core);
    cog_handler_result_t r = {cog_core_state(core), COG_OK};
    if (event->source_id != app->request_serial) return (cog_handler_result_t){COG_TRANSITION_SELF, COG_OK};
    app->event_queued = false;
    if (app->headless != NULL && app->headless->publication_pending) {
        r.transition = CLI_PUBLICATION; return r;
    }
    if (r.transition == CLI_MODEL) {
        if (!app->delta_ready) return (cog_handler_result_t){COG_TRANSITION_SELF, COG_OK};
        r.status = accept_delta(app, &r.transition);
        app->delta_ready = false;
    } else if (r.transition == CLI_BACKOFF) {
        if (app->cancelling) {
            r.status = cog_cli_finish_partial(app, COG_ERROR_ABORTED); r.transition = CLI_IDLE;
            if (r.status == COG_OK) r.status = app->deferred_error;
            return r;
        }
        if (app->now < app->retry_at) return r;
        r.status = cog_cli_begin_request(app, true, &r.transition);
    } else {
        r.status = cog_cli_tools_step(app, &r.transition);
        if (r.status == COG_ERROR_AGAIN) r.status = COG_OK;
        if (r.transition == CLI_IDLE && r.status == COG_OK && app->deferred_error != COG_OK)
            r.status = app->deferred_error;
    }
    return r;
}
static cog_handler_result_t cancel(cog_core_t *core, const cog_event_t *event)
{
    cog_cli_app_t *app = cog_core_user(core);
    cog_handler_result_t r = {COG_TRANSITION_SELF, COG_OK};
    if (event->kind == COG_EVENT_SHUTDOWN) app->shutdown = true;
    if (!app->active) {
        if (app->shutdown) cog_core_stop(core);
        return r;
    }
    app->cancelling = true;
    if (app->provider_active) {
        r.status = cog_provider_cancel(app->provider);
        (void)cog_cli_observation_check(app, r.status);
    }
    if (app->execution != NULL) {
        cog_result_t tool = cog_cli_tools_cancel(app);
        if (r.status == COG_OK) r.status = tool;
    }
    if (cog_core_state(core) == CLI_BACKOFF) {
        r.status = cog_cli_finish_partial(app, COG_ERROR_ABORTED); r.transition = CLI_IDLE;
    }
    r.status = cog_cli_observation_check(app, r.status); return r;
}
static cog_handler_result_t resume_policy(cog_core_t *core, const cog_event_t *event)
{
    cog_cli_app_t *app = cog_core_user(core);
    if (event->source_id != app->request_serial || !app->resuming_policy)
        return (cog_handler_result_t){COG_TRANSITION_SELF, COG_OK};
    if (!app->active || cog_core_state(core) != CLI_IDLE)
        return (cog_handler_result_t){COG_TRANSITION_SELF, COG_ERROR_INVALID_STATE};
    app->event_queued = false; app->resuming_policy = false;
    return (cog_handler_result_t){CLI_POLICY, COG_OK};
}
static cog_handler_result_t stale(cog_core_t *core, const cog_event_t *event)
{
    cog_cli_app_t *app = cog_core_user(core);
    (void)event;
    app->event_queued = false; app->delta_ready = false;
    return (cog_handler_result_t){COG_TRANSITION_SELF, COG_OK};
}
static cog_handler_result_t config_changed(cog_core_t *core, const cog_event_t *event)
{
    cog_cli_app_t *app = cog_core_user(core);
    if (app->reload_notice_queued && event->source_id == app->reload_notice_generation) {
        app->reload_notice_pending = false; app->reload_notice_queued = false;
    }
    return (cog_handler_result_t){COG_TRANSITION_SELF, COG_OK};
}
static cog_handler_result_t publication(cog_core_t *core, const cog_event_t *event)
{
    cog_cli_app_t *app = cog_core_user(core); (void)event;
    cli_execution_state_t *h = app->headless;
    if (h == NULL) return (cog_handler_result_t){COG_TRANSITION_SELF, COG_ERROR_INVALID_STATE};
    h->publication_event_queued = false;
    if (h->publication_pending) return (cog_handler_result_t){CLI_PUBLICATION, COG_OK};
    cog_handler_result_t result = {h->resume_state, COG_OK};
    cli_after_publication_t after = h->after_publication; h->after_publication = CLI_AFTER_NONE;
    if (after == CLI_AFTER_USER_SAVE || after == CLI_AFTER_SUMMARY_SAVE) {
        if (app->cancelling || app->shutdown) {
            result.status = cog_cli_finish_partial(app, COG_ERROR_ABORTED); result.transition = CLI_IDLE;
        } else result.status = cog_cli_begin_request(app, after == CLI_AFTER_SUMMARY_SAVE && app->compaction.reset, &result.transition);
    }
    return result;
}
static const cog_state_t transitions[] = {CLI_IDLE, CLI_MODEL, CLI_BACKOFF, CLI_POLICY,
    CLI_TOOL, CLI_PUBLICATION, CLI_PREPARE, COG_TRANSITION_SELF, COG_TRANSITION_END};
#define ROW(state, event, handler) COG_DISPATCH_ENTRY(state, event, handler, transitions)
#define COMMON(state) ROW(state, COG_EVENT_USER_INPUT, input), ROW(state, COG_EVENT_CANCEL, cancel), ROW(state, COG_EVENT_SHUTDOWN, cancel), ROW(state, CLI_EVENT_RESUME_POLICY, resume_policy), ROW(state, COG_EVENT_CONFIG_CHANGED, config_changed), ROW(state, CLI_EVENT_PUBLICATION, publication)
static const cog_dispatch_entry_t cog_cli_dispatch[] = {
    ROW(CLI_IDLE, CLI_EVENT_INBOX, input),
    COMMON(CLI_IDLE), COMMON(CLI_MODEL), COMMON(CLI_BACKOFF), COMMON(CLI_POLICY), COMMON(CLI_TOOL), COMMON(CLI_PUBLICATION), COMMON(CLI_PREPARE),
    ROW(CLI_MODEL, COG_EVENT_LLM_CHUNK, advance), ROW(CLI_BACKOFF, COG_EVENT_RETRY, advance),
    ROW(CLI_PREPARE, COG_EVENT_TOOL_RESULT, advance),
    ROW(CLI_PUBLICATION, COG_EVENT_TOOL_RESULT, advance), ROW(CLI_PUBLICATION, COG_EVENT_LLM_CHUNK, advance),
    ROW(CLI_POLICY, COG_EVENT_TOOL_RESULT, advance), ROW(CLI_TOOL, COG_EVENT_TOOL_RESULT, advance),
    ROW(CLI_IDLE, COG_EVENT_LLM_CHUNK, stale), ROW(CLI_IDLE, COG_EVENT_RETRY, stale),
    ROW(CLI_IDLE, COG_EVENT_TOOL_RESULT, stale)};
const cog_dispatch_entry_t *cog_cli_dispatch_table(size_t *count)
{
    *count = sizeof(cog_cli_dispatch) / sizeof(cog_cli_dispatch[0]);
    return cog_cli_dispatch;
}

static cog_result_t schedule(cog_cli_app_t *app, cog_event_kind_t kind)
{
    if (app->event_queued) return COG_OK;
    cog_event_t event = {.id = (cog_event_id_t)kind, .kind = kind, .source_id = app->request_serial};
    cog_result_t rc = cog_core_enqueue(app->core, &event);
    if (rc == COG_OK) app->event_queued = true;
    return rc == COG_ERROR_OVERFLOW ? COG_OK : rc;
}
static cog_result_t drain_turn_one(cog_cli_app_t *app, bool ending, bool *done);
cog_result_t cli_read_signal(cog_cli_app_t *app)
{
    if (app->signal_fd < 0) return COG_OK;
    struct signalfd_siginfo info;
    ssize_t n = read(app->signal_fd, &info, sizeof(info));
    if (n == (ssize_t)sizeof(info)) {
        app->shutdown = true;
        cog_cli_app_stop(app);
    } else if (n < 0 && errno != EAGAIN && errno != EINTR) return COG_ERROR_IO;
    return COG_OK;
}
static cog_result_t flush_stream(cog_cli_app_t *app, uint64_t now, uint64_t *deadline)
{
    if (!app->provider_active || app->stream_flush_at == 0U) return COG_OK;
    if (now < app->stream_flush_at) {
        if (app->stream_flush_at < *deadline) *deadline = app->stream_flush_at;
        return COG_OK;
    }
    const cog_session_node_t *parent = cog_session_active(app->session);
    if (parent == NULL) return COG_ERROR_INVALID_STATE;
    cog_result_t rc = cog_store_stream_append(app->guard, cog_node_data(parent)->node_id,
        app->stream_flushed, app->text + app->stream_flushed, app->text_len - app->stream_flushed);
    if (rc == COG_OK) app->stream_flushed = app->text_len;
    else app->deferred_error = rc;
    app->stream_flush_at = 0U;
    return rc;
}

cog_result_t cog_cli_service(void *arg, uint64_t now, uint64_t *deadline)
{
    cog_cli_app_t *app = arg;
    app->now = now; *deadline = UINT64_MAX;
    if (atomic_load_explicit(&app->stop_requested, memory_order_acquire)) {
        cog_core_stop(app->core); return COG_OK;
    }
    cog_result_t rc = cli_read_signal(app);
    if (rc != COG_OK) return rc;
    rc = cog_cli_observation_check(app, COG_OK);
    if (rc != COG_OK) return rc;
    if (atomic_load_explicit(&app->stop_requested, memory_order_acquire)) return COG_OK;
    rc = cog_cli_reload_service(app);
    if (rc != COG_OK) return rc;
    rc = cog_cli_reload_activate(app);
    if (rc != COG_OK && rc != COG_ERROR_AGAIN) return rc;
    rc = flush_stream(app, now, deadline);
    if (rc != COG_OK) return rc;
    if (app->active && (now - app->started_at >= app->opts.max_turn_ms ||
        (app->headless != NULL && app->headless->absolute_deadline_ms != 0U &&
         now >= app->headless->absolute_deadline_ms)) && !app->cancelling) {
        app->deferred_error = COG_ERROR_TIMEOUT;
        app->cancelling = true;
        if (app->provider_active) {
            rc = cog_provider_cancel(app->provider);
            rc = cog_cli_observation_check(app, rc);
        }
        if (rc == COG_OK && app->execution != NULL) rc = cog_cli_tools_cancel(app);
        if (rc != COG_OK) return rc;
    }
    uint64_t next = UINT64_MAX;
    rc = cog_provider_poll(app->provider, now, &next);
    rc = cog_cli_observation_check(app, rc);
    if (rc != COG_OK) return rc;
    if (app->provider_active && next < *deadline) *deadline = next;
    if (app->active && app->started_at + app->opts.max_turn_ms < *deadline)
        *deadline = app->started_at + app->opts.max_turn_ms;
    cog_state_t state = cog_core_state(app->core);
    if (app->headless != NULL) {
        cli_execution_state_t *h = app->headless;
        if (h->newer_view_dirty && !h->publication_pending) {
            cog_state_t next_state;
            rc = cli_execution_barrier(app, h->after_publication, h->resume_state, &next_state);
            if (rc != COG_OK) return rc;
            h->newer_view_dirty = false;
        }
        if (h->absolute_deadline_ms != 0U && h->absolute_deadline_ms < *deadline) *deadline = h->absolute_deadline_ms;
        if (h->authority != CLI_AUTH_NORMAL) return COG_OK;
        if (h->publication_pending || state == CLI_PUBLICATION) {
            if (!h->publication_event_queued && (!h->publication_pending || state != CLI_PUBLICATION)) {
                cog_event_t event = {.id = CLI_EVENT_PUBLICATION, .kind = COG_EVENT_STATUS_UPDATE};
                rc = cog_core_enqueue(app->core, &event);
                if (rc == COG_OK) h->publication_event_queued = true;
                else if (rc != COG_ERROR_OVERFLOW) return rc;
                *deadline = now;
            }
            if (app->shutdown) cog_core_stop(app->core);
            else if (h->publication_pending && h->resume_state == CLI_TOOL &&
                     app->execution != NULL && !app->tool_done && !app->cancelling) {
                /* Keep draining output and enforcing the tool timeout while a
                   renderer holds its immutable preview. Commit after receipt. */
                rc = cog_toolkit_execution_poll(app->execution, now, &app->tool_done, &next);
                if (rc != COG_OK) return rc;
                if (next < *deadline) *deadline = next;
            }
            else if (h->publication_pending && app->active && app->cancelling) {
                /* Preserve the borrowed frame while servicing the interrupted turn. */
                bool done;
                rc = drain_turn_one(app, false, &done);
                if (!app->active) {
                    h->after_publication = CLI_AFTER_NONE;
                    h->resume_state = CLI_IDLE;
                    app->observation_draining = false;
                }
                if (rc == COG_ERROR_AGAIN) {
                    uint64_t next_tick = now == UINT64_MAX ? now : now + 1U;
                    if (next_tick < *deadline) *deadline = next_tick;
                } else if (rc != COG_OK) return rc;
            }
            return COG_OK;
        }
        if (app->resuming_policy && !app->event_queued) {
            cog_event_t event = {.id = CLI_EVENT_RESUME_POLICY, .kind = COG_EVENT_STATUS_UPDATE,
                .source_id = app->request_serial};
            rc = cog_core_enqueue(app->core, &event);
            if (rc == COG_OK) app->event_queued = true;
            return rc == COG_ERROR_OVERFLOW ? COG_OK : rc;
        }
    }
    if (state == CLI_MODEL && app->provider_active) {
        if (!app->delta_ready) {
            size_t required = 0U;
            rc = cog_provider_next(app->provider, &app->delta, app->delta_storage,
                app->delta_capacity, &required);
            if (rc == COG_OK) app->delta_ready = true;
            cog_result_t observed = cog_cli_observation_check(app,
                rc == COG_ERROR_AGAIN ? COG_OK : (rc == COG_ERROR_OVERFLOW ? COG_ERROR_LIMIT : rc));
            if (observed != COG_OK) return observed;
        }
        if (app->delta_ready) return schedule(app, COG_EVENT_LLM_CHUNK);
    } else if (state == CLI_BACKOFF && app->active) {
        if (app->cancelling) return schedule(app, COG_EVENT_RETRY);
        if (app->retry_at < *deadline) *deadline = app->retry_at;
        if (now >= app->retry_at) return schedule(app, COG_EVENT_RETRY);
    } else if ((state == CLI_POLICY || state == CLI_PREPARE) && app->active) {
        if (!app->policy_prompt || app->policy_decision != COG_TOOLKIT_POLICY_UNDECIDED || app->cancelling)
            return schedule(app, COG_EVENT_TOOL_RESULT);
    } else if (state == CLI_TOOL && app->execution != NULL) {
        rc = cog_toolkit_execution_poll(app->execution, now, &app->tool_done, &next);
        if (rc != COG_OK) return rc;
        if (next < *deadline) *deadline = next;
        if (app->tool_done || app->tool_preview_dirty) return schedule(app, COG_EVENT_TOOL_RESULT);
    }
    if (!app->active && !app->event_queued && !app->shutdown) {
        if (state == CLI_IDLE && (app->turn_prepared || app->ready_turn_events) && !app->continuation_required && !app->fork_route_pending &&
            !app->recovery && app->runtime_owner && !app->runtime_owner->future_selection) {
            cog_event_t event = {.id = CLI_EVENT_INBOX, .kind = COG_EVENT_STATUS_UPDATE};
            rc = cog_core_enqueue(app->core, &event);
            if (rc == COG_OK) app->event_queued = true;
            return rc == COG_ERROR_OVERFLOW ? COG_OK : rc;
        }
        /* A parent interrupt stops the turn, while keeping this attempt and its
           ordered follow-ups available inside the original launch deadline. */
        if (app->headless && app->headless->parent_paused) {
            uint64_t expiry = app->headless->absolute_deadline_ms;
            if (now >= expiry) {
                app->deferred_error = COG_ERROR_TIMEOUT;
                cog_core_stop(app->core);
                return COG_OK;
            }
            if (expiry < *deadline) *deadline = expiry;
            return COG_OK;
        }
        cli_input_t *oldest = NULL;
        bool outstanding = false, authorized = false, wake_pending = false;
        for (size_t i = 0U; i < CLI_INPUTS; i++) if (app->inputs[i].used) {
            outstanding = true;
            if (!app->inputs[i].queued) wake_pending = true;
            if (app->inputs[i].continuation_authorized) authorized = true;
            cli_input_t *slot = &app->inputs[i];
            if (slot->queued && (!app->continuation_required || slot->continuation_authorized) &&
                (oldest == NULL || (slot->steering && !oldest->steering) ||
                 (slot->steering == oldest->steering && slot->order < oldest->order)))
                oldest = slot;
        }
        if (oldest != NULL && (app->runtime_owner == NULL || (!wake_pending && !app->runtime_owner->future_selection))) {
            cog_event_t event = {.id = COG_EVENT_USER_INPUT, .kind = COG_EVENT_USER_INPUT,
                .payload = oldest->text, .payload_len = oldest->length};
            rc = cog_core_enqueue(app->core, &event);
            if (rc == COG_OK) oldest->queued = false;
            return rc == COG_ERROR_OVERFLOW ? COG_OK : rc;
        }
        size_t pending = 0U;
        rc = cog_core_pending_count(app->core, cog_session_id(app->session), &pending);
        if (rc != COG_OK) return rc;
        bool headless_primary = app->frontend == NULL && app->headless != NULL &&
            app->headless->kind != COG_CLI_EXECUTION_LOCAL_CHILD && app->headless->kind != COG_CLI_EXECUTION_REMOTE_CHILD;
        if (!headless_primary && ((!outstanding && pending == 0U && !app->reload_notice_pending && (!app->opts.interactive || app->stdin_eof)) ||
            (app->continuation_required && !authorized && !app->reload_notice_pending && (!app->opts.interactive || app->stdin_eof)))) {
            if (app->frontend != NULL && app->runtime_owner != NULL) app->shutdown = true;
            cog_core_stop(app->core);
        }
    }
    if (app->shutdown && !app->active) cog_core_stop(app->core);
    return COG_OK;
}
cog_result_t cog_cli_idle(void *arg,uint32_t wait_ms)
{
 cog_cli_app_t *app=arg;
 return app->frontend != NULL && app->frontend->idle != NULL ? app->frontend->idle(app,wait_ms) : COG_OK;
}
static cog_result_t drain_turn_one(cog_cli_app_t *app, bool ending, bool *done)
{
    if (app == NULL || done == NULL) return COG_ERROR_NULL_PTR;
    *done = false; app->observation_draining = true; app->observation_retry = false;
    if (!app->active && app->execution == NULL && !app->provider_active &&
        !app->assistant_pending && !app->terminal_result_pending) {
        *done = true; app->observation_draining = false;
        return cog_cli_observation_check(app, COG_OK);
    }
    if (ending) app->shutdown = true;
    app->cancelling = true; app->resuming_policy = false;
    cog_result_t rc = COG_OK;
    if (ending) {
        rc = cog_cli_clock(&app->now);
        if (rc != COG_OK) return rc;
    }
    if (app->provider_active) {
        if (ending) {
            rc = cog_provider_cancel(app->provider);
            if (rc != COG_OK) return cog_cli_observation_check(app, rc);
            uint64_t deadline;
            rc = cog_provider_poll(app->provider, app->now, &deadline);
            if (rc != COG_OK) return cog_cli_observation_check(app, rc);
        }
        if (!app->delta_ready) {
            size_t required;
            rc = cog_provider_next(app->provider, &app->delta, app->delta_storage, app->delta_capacity, &required);
            if (rc == COG_ERROR_AGAIN) return COG_ERROR_AGAIN;
            if (rc != COG_OK) {
                app->provider_active = false;
                cog_result_t saved = cog_cli_finish_partial(app, rc);
                return saved == COG_OK ? rc : saved;
            }
        }
        app->delta_ready = false; cog_state_t next = CLI_MODEL;
        rc = accept_delta(app, &next);
        if (rc != COG_OK) return rc;
        return COG_ERROR_AGAIN;
    }
    if (app->assistant_pending) {
        app->active = false; app->delta_ready = false; app->event_queued = false;
        *done = app->execution == NULL;
        return app->assistant_error;
    }
    if (app->terminal_result_pending) {
        /* Preserve the completed handle and its guard borrow as evidence until
           checked app disposal; failed durable save must remain inspectable. */
        app->active = false; *done = app->execution == NULL || app->tool_done;
        return app->tool_result_error;
    }
    if (app->execution != NULL) {
        rc = cog_cli_tools_cancel(app);
        if (rc != COG_OK) return rc;
        if (app->tool_execution_started && !app->tool_done) {
            uint64_t deadline;
            rc = cog_toolkit_execution_poll(app->execution, app->now, &app->tool_done, &deadline);
            if (rc != COG_OK || !app->tool_done) return rc == COG_OK ? COG_ERROR_AGAIN : rc;
        }
        cog_state_t next = CLI_POLICY;
        rc = cog_cli_tools_step(app, &next);
        return rc == COG_OK ? COG_ERROR_AGAIN : rc;
    }
    if (app->active && app->assistant == NULL) {
        rc = cog_cli_finish_partial(app, app->deferred_error != COG_OK ? app->deferred_error : COG_ERROR_ABORTED);
        if (rc != COG_OK) return rc;
    }
    if (app->active && app->assistant != NULL && app->tool_index < app->call_count && !app->recovery) {
        cog_state_t next = CLI_POLICY;
        rc = cog_cli_tools_step(app, &next);
        return rc == COG_OK ? COG_ERROR_AGAIN : rc;
    }
    app->active = false; app->event_queued = false; app->delta_ready = false;
    *done = true; app->observation_draining = false;
    return cog_cli_observation_check(app, COG_OK);
}
cog_result_t cli_turn_drain_one(cog_cli_app_t *app, bool *done)
{
    return drain_turn_one(app, true, done);
}
cog_result_t cog_cli_drain(cog_cli_app_t *app)
{
    cog_result_t primary = COG_OK; bool done = false;
    while (!done) {
        cog_result_t rc = cli_turn_drain_one(app, &done);
        if (rc != COG_OK && rc != COG_ERROR_AGAIN && primary == COG_OK) primary = rc;
        if (rc != COG_OK && rc != COG_ERROR_AGAIN && !done) break;
        if (!done) (void)poll(NULL, 0U, 1);
    }
    app->observation_draining = false;
    return primary;
}
