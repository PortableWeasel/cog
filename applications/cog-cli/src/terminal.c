/** @file terminal.c @brief CLI-only terminal compatibility adapter. */
#define _POSIX_C_SOURCE 200809L
#include <cog_cli/cli.h>
#include <cog/chat_completions.h>
#include "app_internal.h"
#include "execution_internal.h"
#include "terminal_runtime.h"
#include "terminal_media.h"
#include "../../../libraries/cog-runtime/src/runtime_internal.h"
#include <stdio.h>
#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <poll.h>
#include <limits.h>
#include <sys/signalfd.h>
#include <unistd.h>
extern cog_result_t cli_read_signal(cog_cli_app_t *app);
typedef struct terminal_policy {
    cog_runtime_policy_t selected;
    char call_id[CLI_ID_BYTES], tool_name[CLI_ID_BYTES], arguments[CLI_ARGUMENT_BYTES];
} terminal_policy_t;
typedef struct terminal_runtime_state {
    terminal_policy_t policy;
    char *job_reply;
    size_t job_reply_capacity;
    uint64_t job_receipt;
} terminal_runtime_state_t;

static cog_result_t terminal_job_command(cog_cli_app_t *app, const char *line,
    terminal_runtime_state_t *state, bool *handled)
{
    const char *token;
    bool cancel;
    if (strncmp(line, "/job-status ", 12U) == 0 || strcmp(line, "/job-status") == 0) {
        token = line + 11U; cancel = false;
    } else if (strncmp(line, "/job-cancel ", 12U) == 0 || strcmp(line, "/job-cancel") == 0) {
        token = line + 11U; cancel = true;
    } else return COG_OK;
    *handled = true;
    cog_tool_job_id_t id;
    cog_result_t rc = cli_job_token_parse(*token == ' ' ? token + 1U : token, &id);
    if (rc == COG_OK && cancel) {
        rc = cog_cli_app_job_cancel(app, id);
        if (rc == COG_OK)
            return fputs("Job cancellation requested\n", app->out) >= 0 && fflush(app->out) == 0 ?
                COG_OK : COG_ERROR_IO;
    } else if (rc == COG_OK) {
        cog_tool_job_record_t job;
        rc = cog_cli_app_job(app, id, &job);
        if (rc == COG_OK) {
            if (!state || !state->job_reply) return COG_ERROR_INVALID_STATE;
            size_t bytes;
            rc = cli_job_status_json(&job, state->job_reply, state->job_reply_capacity, &bytes);
            if (rc == COG_OK)
                return fwrite(state->job_reply, 1U, bytes, app->out) == bytes &&
                    fputc('\n', app->out) != EOF && fflush(app->out) == 0 ? COG_OK : COG_ERROR_IO;
        }
    }
    return fprintf(stderr, "cog-cli: job command: %s\n", cog_cli_result_name(rc)) >= 0 &&
        fflush(stderr) == 0 ? COG_OK : COG_ERROR_IO;
}

static cog_result_t terminal_decision(cog_cli_app_t *app,
    const cog_runtime_policy_t *policy, bool allow)
{
    if (!app->runtime_owner) {
        app->policy_decision = allow ? COG_TOOLKIT_POLICY_ALLOW : COG_TOOLKIT_POLICY_DENY;
        return COG_OK;
    }
    cog_result_t rc = cog_runtime_answer(app->runtime_owner, policy, allow);
    if (rc == COG_ERROR_INVALID_STATE || rc == COG_ERROR_DENIED)
        return fprintf(stderr, "cog-cli: approval expired or unavailable\n") < 0 ? COG_ERROR_IO : COG_OK;
    return rc;
}

static cog_result_t line(cog_cli_app_t *app, terminal_runtime_state_t *runtime)
{
    while (app->line_length != 0U && app->line[app->line_length - 1U] == '\r') app->line_length--;
    app->line[app->line_length] = '\0';
    if (!cog_cli_text_valid(app->line, app->line_length)) {
        app->line_length = 0U; return COG_ERROR_INVALID_ARG;
    }
    cog_result_t rc = COG_OK;
    bool reload_handled = false;
    rc = cog_cli_reload_command(app, app->line, &reload_handled);
    if (reload_handled || rc != COG_OK) { app->line_length = 0U; return rc; }
    bool job_handled = false;
    rc = terminal_job_command(app, app->line, runtime, &job_handled);
    if (job_handled || rc != COG_OK) { app->line_length = 0U; return rc; }
    const cog_runtime_policy_t *policy = runtime ? &runtime->policy.selected : NULL;
    if (app->policy_prompt) {
        if (strcmp(app->line, "allow") == 0) rc = terminal_decision(app, policy, true);
        else if (strcmp(app->line, "deny") == 0) rc = terminal_decision(app, policy, false);
        else if (fprintf(stderr, "Type allow or deny: ") < 0 || fflush(stderr) != 0)
            rc = COG_ERROR_IO;
    } else if (strcmp(app->line, "/quit") == 0 || strcmp(app->line, "/exit") == 0)
        rc = app->runtime_owner ? cog_runtime_shutdown(app->runtime_owner) : cog_cli_app_shutdown(app);
    else if (strcmp(app->line, "/cancel") == 0) rc = cog_cli_app_cancel(app);
    else if (app->line_length != 0U) {
        bool handled;
        rc = cli_terminal_media_command(app, app->line, &handled);
        if (handled && rc != COG_OK) {
            if (fprintf(stderr, "cog-cli: media command: %s\n", cog_cli_result_name(rc)) < 0)
                return COG_ERROR_IO;
            app->line_length = 0;
            return COG_OK;
        }
        if (!handled) rc = cog_cli_session_command(app, app->line, &handled);
        if (handled && (rc == COG_ERROR_INVALID_ARG || rc == COG_ERROR_INVALID_STATE ||
            rc == COG_ERROR_NOT_FOUND || rc == COG_ERROR_AGAIN || rc == COG_ERROR_DENIED)) {
            rc = fprintf(stderr, "cog-cli: command refused\n") < 0 ? COG_ERROR_IO : COG_OK;
        }
        if (rc == COG_OK && !handled) {
            rc = cli_terminal_media_submit(app, app->line, app->line_length);
            if (rc != COG_OK && cli_terminal_has_media_draft(app) && rc != COG_ERROR_INDETERMINATE) {
                if (fprintf(stderr, "cog-cli: submission: %s\n", cog_cli_result_name(rc)) < 0)
                    return COG_ERROR_IO;
                rc = COG_OK;
            }
        }
    }
    app->line_length = 0U;
    return rc;
}
static cog_result_t terminal_input(cog_cli_app_t *app, uint32_t max_wait_ms,
    terminal_runtime_state_t *runtime)
{
    struct pollfd fds[2];
    nfds_t count = 0U;
    if (app->opts.interactive && !app->stdin_eof && !app->shutdown)
        fds[count++] = (struct pollfd){STDIN_FILENO, POLLIN, 0};
    if (app->signal_fd >= 0) fds[count++] = (struct pollfd){app->signal_fd, POLLIN, 0};
    int ready = poll(fds, count, max_wait_ms > (uint32_t)INT_MAX ? INT_MAX : (int)max_wait_ms);
    if (ready < 0) return errno == EINTR ? COG_OK : COG_ERROR_IO;
    cog_result_t rc = cli_read_signal(app);
    if (rc != COG_OK) return rc;
    if (count != 0U && fds[0].fd == STDIN_FILENO && (fds[0].revents & (POLLIN | POLLHUP)) != 0) {
        char byte;
        ssize_t n = read(STDIN_FILENO, &byte, 1U);
        if (n == 0) {
            app->stdin_eof = true;
            if (app->policy_prompt) return terminal_decision(app, runtime ? &runtime->policy.selected : NULL, false);
            if (app->line_length != 0U) return line(app, runtime);
        } else if (n < 0) return errno == EINTR || errno == EAGAIN ? COG_OK : COG_ERROR_IO;
        else if (byte == '\n') return line(app, runtime);
        else if (app->line_length + 1U >= sizeof(app->line)) return COG_ERROR_LIMIT;
        else app->line[app->line_length++] = byte;
    }
    return COG_OK;
}
static cog_result_t terminal_idle(void *arg, uint32_t max_wait_ms)
{ return terminal_input(arg, max_wait_ms, NULL); }

static cog_result_t list_sessions(cog_cli_app_t *app)
{
    if (app->store == NULL) return COG_ERROR_INVALID_STATE;
    char **ids = NULL; size_t count = 0U, bytes = 0U;
    cog_result_t rc = cog_store_list(app->store, &ids, &count);
    if (rc != COG_OK) return rc;
    if (count > CLI_LIST_IDS) rc = COG_ERROR_LIMIT;
    for (size_t i = 0U; i < count && rc == COG_OK; i++) {
        size_t n = strlen(ids[i]);
        if (n == 0U || n > 127U || !cog_cli_text_valid(ids[i], n) ||
            strchr(ids[i], '/') != NULL || strchr(ids[i], '\\') != NULL ||
            strcmp(ids[i], ".") == 0 || strcmp(ids[i], "..") == 0) { rc = COG_ERROR_PROTOCOL; break; }
        for (size_t j = 0U; j < n; j++) if ((unsigned char)ids[i][j] < 32U || ids[i][j] == 127) rc = COG_ERROR_PROTOCOL;
        if (n + 1U > app->opts.max_context_bytes - bytes) rc = COG_ERROR_LIMIT;
        else bytes += n + 1U;
    }
    if (rc == COG_OK) for (size_t i = 0U; i < count; i++)
        if (fprintf(app->out, "%s\n", ids[i]) < 0) { rc = COG_ERROR_IO; break; }
    if (rc == COG_OK && fflush(app->out) != 0) rc = COG_ERROR_IO;
    for (size_t i = 0U; i < count; i++) free(ids[i]);
    free(ids);
    return rc;
}
static cog_result_t history(cog_cli_app_t *app)
{
    cog_cli_display_snapshot_t snapshot;
    cog_result_t rc = cog_cli_app_display_snapshot(app, &snapshot);
    if (rc != COG_OK) return rc;
    for (size_t i = 0U; i < snapshot.item_count; i++) {
        const cog_cli_display_item_t *item = &snapshot.items[i];
        static const char *const roles[] = {"system", "user", "assistant", "tool"};
        static const char *const states[] = {"complete", "incomplete", "cancelled", "failed"};
        const cog_session_node_t *node = item->node_id ? cog_cli_session_node(app, item->node_id) : NULL;
        if (node && cog_node_data(node)->message->part_count) {
            if (fprintf(app->out, "[node=%" PRIu64 " %s %s] ", item->node_id,
                        roles[item->role], states[item->status]) < 0) return COG_ERROR_IO;
            rc = cli_terminal_media_print(app, node, true);
            if (rc != COG_OK || fputc('\n', app->out) == EOF) return COG_ERROR_IO;
            continue;
        }
        if (fprintf(app->out, "[node=%" PRIu64 " %s %s] ", item->node_id,
            roles[item->role], states[item->status]) < 0 ||
            (item->text_len != 0U && fwrite(item->text, 1U, item->text_len, app->out) != item->text_len) ||
            fputc('\n', app->out) == EOF) return COG_ERROR_IO;
    }
    return fflush(app->out) == 0 ? COG_OK : COG_ERROR_IO;
}
cog_result_t cog_cli_usage(cog_cli_app_t *app, const cog_session_node_t *node,
    void *stream, bool explicit_request)
{
    if (node == NULL) return COG_ERROR_NOT_FOUND;
    const cog_node_data_t *data = cog_node_data(node);
    const cog_usage_t *usage = &data->message->usage;
    (void)app;
    if (!usage->tokens_known && !usage->reasoning_tokens_known && !usage->cost_known) {
        if (explicit_request && (fprintf(stream, "node=%" PRIu64 " usage unavailable\n", data->node_id) < 0 ||
            fflush(stream) != 0)) return COG_ERROR_IO;
        return COG_OK;
    }
    if (fprintf(stream, "node=%" PRIu64 " reported usage:", data->node_id) < 0) return COG_ERROR_IO;
    if (usage->tokens_known && fprintf(stream, " input=%" PRIu64 " output=%" PRIu64,
        usage->input_tokens, usage->output_tokens) < 0) return COG_ERROR_IO;
    if (usage->reasoning_tokens_known && fprintf(stream, " reasoning=%" PRIu64, usage->reasoning_tokens) < 0)
        return COG_ERROR_IO;
    if (usage->cost_known && fprintf(stream, " cost=%.17g %s", usage->cost, usage->currency) < 0)
        return COG_ERROR_IO;
    return fputc('\n', stream) != EOF && fflush(stream) == 0 ? COG_OK : COG_ERROR_IO;
}
static cog_result_t escaped_bytes(FILE *stream, const char *text, size_t bytes)
{
    if (fputc('"', stream) == EOF) return COG_ERROR_IO;
    const unsigned char *p = (const unsigned char *)text;
    for (size_t i = 0U; i < bytes; ++i, ++p) {
        if (*p == '"' || *p == '\\') {
            if (fputc('\\', stream) == EOF || fputc(*p, stream) == EOF) return COG_ERROR_IO;
        } else if (*p == '\n') {
            if (fputs("\\n", stream) < 0) return COG_ERROR_IO;
        } else if (*p == '\r') {
            if (fputs("\\r", stream) < 0) return COG_ERROR_IO;
        } else if (*p == '\t') {
            if (fputs("\\t", stream) < 0) return COG_ERROR_IO;
        } else if (*p < 32U || *p >= 127U) {
            if (fprintf(stream, "\\x%02x", (unsigned int)*p) < 0) return COG_ERROR_IO;
        } else if (fputc(*p, stream) == EOF) return COG_ERROR_IO;
    }
    return fputc('"', stream) == EOF ? COG_ERROR_IO : COG_OK;
}
static cog_result_t escaped_id(FILE *stream, const char *text)
{ return escaped_bytes(stream, text, strlen(text)); }
static cog_result_t tools(cog_cli_app_t *app)
{
    cog_session_snapshot_t snapshot;
    cog_result_t rc = cog_session_snapshot_view(app->session, &snapshot);
    if (rc != COG_OK) return rc;
    static const char *const states[] = {"proposed", "started", "succeeded", "failed", "denied", "cancelled", "indeterminate", "acknowledged"};
    for (size_t i = 0U; i < snapshot.ledger_count; i++) {
        const cog_tool_ledger_record_t *entry = &snapshot.ledger[i];
        cog_session_node_t *node = cog_cli_session_node(app, entry->assistant_node_id);
        if (node == NULL) return COG_ERROR_PROTOCOL;
        const cog_message_t *message = cog_node_data(node)->message;
        size_t ordinal = 0U;
        for (size_t j = 0U; j < message->tool_call_count; j++)
            if (strcmp(message->tool_calls[j].id, entry->call_id) == 0) { ordinal = j + 1U; break; }
        if (ordinal == 0U) return COG_ERROR_PROTOCOL;
        if (fprintf(app->out, "node=%" PRIu64 " ordinal=%zu call=",
            entry->assistant_node_id, ordinal) < 0) return COG_ERROR_IO;
        rc = escaped_id(app->out, entry->call_id);
        if (rc != COG_OK) return rc;
        if (fprintf(app->out, " state=%s\n", states[entry->state]) < 0) return COG_ERROR_IO;
    }
    return fflush(app->out) == 0 ? COG_OK : COG_ERROR_IO;
}
static bool decimal(const char *text, uint64_t *value)
{
    uint64_t result = 0U;
    if (*text == '\0') return false;
    for (const char *p = text; *p != '\0'; p++) {
        if (*p < '0' || *p > '9' || result > (UINT64_MAX - (uint64_t)(*p - '0')) / 10U) return false;
        result = result * 10U + (uint64_t)(*p - '0');
    }
    *value = result; return true;
}

static cog_result_t recovery_jobs(cog_cli_app_t *app)
{
    if (!app->runtime_owner) return COG_ERROR_UNSUPPORTED;
    cog_runtime_view_t view;
    cog_result_t rc = cog_runtime_view(app->runtime_owner, &view);
    if (rc != COG_OK) return rc;
    static const char *const states[] = {"intent", "accepted", "finished", "indeterminate", "acknowledged"};
    for (size_t i = 0U; i < view.offline_job_count; ++i) {
        const cog_tool_job_record_t *job = &view.offline_jobs[i];
        if (fprintf(app->out, "job-%016" PRIx64 " %s\n", job->id, states[job->state]) < 0)
            return COG_ERROR_IO;
    }
    if (fflush(app->out) != 0) return COG_ERROR_IO;
    return cog_runtime_ack(app->runtime_owner, view.serial);
}

static cog_result_t recovery_job(cog_cli_app_t *app, const char *arguments)
{
    if (!app->runtime_owner) return COG_ERROR_UNSUPPORTED;
    const char *space = strchr(arguments, ' ');
    char token[21];
    if (!space || (size_t)(space - arguments) != sizeof(token) - 1U) return COG_ERROR_INVALID_ARG;
    memcpy(token, arguments, sizeof(token) - 1U);
    token[sizeof(token) - 1U] = '\0';
    cog_tool_job_id_t id;
    cog_result_t rc = cli_job_token_parse(token, &id);
    if (rc != COG_OK) return rc;
    static const struct { const char *name; cog_result_t status; } outcomes[] = {
        {"succeeded ", COG_OK}, {"failed ", COG_ERROR_UNAVAILABLE},
        {"cancelled ", COG_ERROR_ABORTED}, {"acknowledged ", COG_ERROR_INDETERMINATE}};
    const char *selection = space + 1U;
    for (size_t i = 0U; i < sizeof(outcomes) / sizeof(outcomes[0]); ++i) {
        size_t length = strlen(outcomes[i].name);
        if (strncmp(selection, outcomes[i].name, length) != 0) continue;
        const char *evidence = selection + length;
        cog_tool_output_t outcome = {.status = outcomes[i].status, .output = "", .side_effects_possible = true};
        return cog_runtime_job_reconcile(app->runtime_owner, id,
            outcome.status == COG_ERROR_INDETERMINATE ? NULL : &outcome, evidence, strlen(evidence));
    }
    return COG_ERROR_INVALID_ARG;
}

cog_result_t cog_cli_session_command(cog_cli_app_t *app, const char *text, bool *handled)
{
    *handled = true;
    bool recovery = app->opts.session_action == COG_CLI_SESSION_RECOVER;
    if (strcmp(text, "/history") == 0) return history(app);
    if (strcmp(text, "/tools") == 0) return tools(app);
    if (recovery && strcmp(text, "/jobs") == 0) return recovery_jobs(app);
    if (recovery && strncmp(text, "/job-reconcile ", 15U) == 0) return recovery_job(app, text + 15U);
    if (strcmp(text, "/help") == 0) {
        const char *help = recovery ? "/tools /history /reconcile NODE CALL OUTCOME EVIDENCE /reconcile-index NODE ORDINAL OUTCOME EVIDENCE /quit\n" :
            "/sessions /history /tools /fork NODE /usage /attach MIME PATH /output TYPE /send /clear-media /save-media ID PATH /cancel /quit\n";
        return fputs(help, app->out) >= 0 && fflush(app->out) == 0 ? COG_OK : COG_ERROR_IO;
    }
    bool indexed = strncmp(text, "/reconcile-index ", sizeof("/reconcile-index ") - 1U) == 0;
    if (indexed || strncmp(text, "/reconcile ", sizeof("/reconcile ") - 1U) == 0) {
        if (!recovery) return COG_ERROR_INVALID_STATE;
        const char *arguments = text + (indexed ? sizeof("/reconcile-index ") - 1U : sizeof("/reconcile ") - 1U);
        char copy[4096]; size_t n = strlen(arguments);
        if (n >= sizeof(copy)) return COG_ERROR_LIMIT;
        memcpy(copy, arguments, n + 1U);
        char *node = copy, *call = strchr(node, ' ');
        if (call == NULL) return COG_ERROR_INVALID_ARG;
        *call++ = '\0'; char *outcome = strchr(call, ' ');
        if (outcome == NULL) return COG_ERROR_INVALID_ARG;
        *outcome++ = '\0'; char *evidence = strchr(outcome, ' ');
        if (evidence == NULL) return COG_ERROR_INVALID_ARG;
        *evidence++ = '\0'; uint64_t id;
        if (!decimal(node, &id)) return COG_ERROR_INVALID_ARG;
        cog_tool_execution_state_t state;
        if (strcmp(outcome, "succeeded") == 0) state = COG_TOOL_EXECUTION_SUCCEEDED;
        else if (strcmp(outcome, "failed") == 0) state = COG_TOOL_EXECUTION_FAILED;
        else if (strcmp(outcome, "cancelled") == 0) state = COG_TOOL_EXECUTION_CANCELLED;
        else if (strcmp(outcome, "acknowledged") == 0) state = COG_TOOL_EXECUTION_ACKNOWLEDGED;
        else return COG_ERROR_INVALID_ARG;
        const char *call_id = call;
        if (indexed) {
            uint64_t ordinal;
            if (!decimal(call, &ordinal) || ordinal == 0U) return COG_ERROR_INVALID_ARG;
            cog_session_node_t *assistant = cog_cli_session_node(app, id);
            if (assistant == NULL) return COG_ERROR_NOT_FOUND;
            const cog_message_t *message = cog_node_data(assistant)->message;
            if (message->role != COG_MESSAGE_ROLE_ASSISTANT || ordinal > message->tool_call_count)
                return COG_ERROR_NOT_FOUND;
            call_id = message->tool_calls[(size_t)ordinal - 1U].id;
        }
        return cog_cli_app_reconcile(app, id, call_id, state, evidence, strlen(evidence));
    }
    if (recovery) return COG_ERROR_INVALID_STATE;
    if (strcmp(text, "/sessions") == 0) return list_sessions(app);
    if (strncmp(text, "/fork ", 6U) == 0) {
        uint64_t id;
        if (!decimal(text + 6, &id)) return COG_ERROR_INVALID_ARG;
        return app->runtime_owner && app->runtime_config.session.max_turn_events ?
            cog_runtime_fork(app->runtime_owner, id) : cog_cli_app_fork(app, id);
    }
    if (strcmp(text, "/usage") == 0) {
        bool found = false;
        for (cog_session_node_t *node = cog_session_active(app->session); node != NULL; node = cog_node_parent(node))
            if (cog_node_data(node)->message->role == COG_MESSAGE_ROLE_ASSISTANT) {
                found = true; cog_result_t rc = cog_cli_usage(app, node, app->out, true);
                if (rc != COG_OK) return rc;
            }
        return found ? COG_OK : COG_ERROR_NOT_FOUND;
    }
    *handled = text[0] == '/' && strcmp(text, "/quit") != 0 && strcmp(text, "/exit") != 0 && strcmp(text, "/cancel") != 0;
    return *handled ? COG_ERROR_INVALID_ARG : COG_OK;
}
static cog_result_t unresolved(cog_cli_app_t *app)
{
    cog_session_snapshot_t snapshot;
    cog_result_t rc = cog_session_snapshot_view(app->session, &snapshot);
    if (rc != COG_OK) return rc;
    for (size_t i = 0U; i < snapshot.ledger_count; i++)
        if (snapshot.ledger[i].state == COG_TOOL_EXECUTION_INDETERMINATE ||
            snapshot.ledger[i].state == COG_TOOL_EXECUTION_STARTED) return COG_ERROR_INDETERMINATE;
    for (size_t i = 0U; i < snapshot.tool_job_count; ++i)
        if (snapshot.tool_jobs[i].state == COG_TOOL_JOB_INDETERMINATE ||
            snapshot.tool_jobs[i].state == COG_TOOL_JOB_INTENT ||
            snapshot.tool_jobs[i].state == COG_TOOL_JOB_ACCEPTED) return COG_ERROR_INDETERMINATE;
    return COG_OK;
}
cog_result_t cog_cli_metadata_run(cog_cli_app_t *app)
{
    if (app->opts.session_action == COG_CLI_SESSION_LIST) {
        if (atomic_load_explicit(&app->stop_requested, memory_order_acquire)) return COG_OK;
        return list_sessions(app);
    }
    if (!app->opts.interactive) return COG_ERROR_INDETERMINATE;
    if (app->recovery_write_failed) return COG_ERROR_INVALID_STATE;
    if (fputs("Recovery is offline. Your --fenced assertion does not stop old processes.\n"
        "Use /tools, /history, /reconcile NODE CALL OUTCOME EVIDENCE, or /quit.\n"
        "For escaped IDs use /reconcile-index NODE ORDINAL OUTCOME EVIDENCE (1-based original call order).\n", stderr) < 0 ||
        fflush(stderr) != 0) return COG_ERROR_IO;
    if (app->runtime_owner && (fputs(
        "For background jobs use /jobs and /job-reconcile TOKEN OUTCOME EVIDENCE.\n", stderr) < 0 ||
        fflush(stderr) != 0)) return COG_ERROR_IO;
    cog_result_t rc = COG_OK;
    while (!atomic_load_explicit(&app->stop_requested, memory_order_acquire)) {
        struct pollfd fds[2] = {{STDIN_FILENO, POLLIN, 0}, {app->signal_fd, POLLIN, 0}};
        int ready = poll(fds, app->signal_fd < 0 ? 1U : 2U, 10);
        if (ready < 0) { if (errno == EINTR) continue; rc = COG_ERROR_IO; break; }
        if ((fds[0].revents & (POLLERR | POLLNVAL)) != 0 ||
            (app->signal_fd >= 0 && (fds[1].revents & (POLLERR | POLLNVAL | POLLHUP)) != 0)) {
            rc = COG_ERROR_IO; break;
        }
        if (app->signal_fd >= 0 && (fds[1].revents & POLLIN) != 0) {
            struct signalfd_siginfo info;
            ssize_t got = read(app->signal_fd, &info, sizeof(info));
            if (got == (ssize_t)sizeof(info)) break;
            if (got < 0 && (errno == EAGAIN || errno == EINTR)) continue;
            rc = COG_ERROR_IO; break;
        }
        if ((fds[0].revents & (POLLIN | POLLHUP)) == 0) continue;
        char byte; ssize_t n = read(STDIN_FILENO, &byte, 1U);
        if (n == 0) break;
        if (n < 0) { if (errno == EINTR || errno == EAGAIN) continue; rc = COG_ERROR_IO; break; }
        if (byte != '\n') {
            if (app->line_length + 1U >= sizeof(app->line)) { rc = COG_ERROR_LIMIT; break; }
            app->line[app->line_length++] = byte; continue;
        }
        while (app->line_length != 0U && app->line[app->line_length - 1U] == '\r') app->line_length--;
        app->line[app->line_length] = '\0';
        bool valid = cog_cli_text_valid(app->line, app->line_length);
        app->line_length = 0U;
        if (!valid) { rc = COG_ERROR_INVALID_ARG; break; }
        if (strcmp(app->line, "/quit") == 0 || strcmp(app->line, "/exit") == 0) break;
        bool handled;
        rc = cli_terminal_media_command(app, app->line, &handled);
        if (handled && rc != COG_OK) {
            if (fprintf(stderr, "cog-cli: media command: %s\n", cog_cli_result_name(rc)) < 0) {
                rc = COG_ERROR_IO;
                break;
            }
            rc = COG_OK;
            continue;
        }
        if (!handled) rc = cog_cli_session_command(app, app->line, &handled);
        if (rc == COG_ERROR_IO || rc == COG_ERROR_INDETERMINATE || app->recovery_write_failed) break;
        if (rc != COG_OK && fprintf(stderr, "cog-cli: recovery command refused: %s\n", cog_cli_result_name(rc)) < 0) { rc = COG_ERROR_IO; break; }
        rc = COG_OK;
    }
    atomic_store_explicit(&app->stop_requested, false, memory_order_release);
    return rc == COG_OK ? unresolved(app) : rc;
}

cog_result_t cog_cli_reload_command(cog_cli_app_t *app, const char *text, bool *handled)
{
    if (app == NULL || text == NULL || handled == NULL) return COG_ERROR_NULL_PTR;
    *handled = strncmp(text, "/reload", 7U) == 0;
    if (!*handled) return COG_OK;
    cog_cli_reload_options_t options = {0};
    static const struct { const char *name; size_t length; unsigned field; } commands[] = {
        {"/reload model ", 14U, 0U}, {"/reload base-url ", 17U, 1U}, {"/reload credential-ref ", 23U, 2U}};
    for (size_t i = 0U; i < sizeof(commands) / sizeof(commands[0]); i++)
        if (strncmp(text, commands[i].name, commands[i].length) == 0) {
            const char *value = text + commands[i].length;
            if (commands[i].field == 0U) options.model_id = value;
            else if (commands[i].field == 1U) options.base_url = value;
            else options.credential_ref = value;
            break;
        }
    uint64_t generation = 0U;
    cog_result_t rc = cog_cli_app_reload(app, &options, &generation);
    if (app->reload_cleanup_error != COG_OK) return app->reload_cleanup_error;
    if (app->observation_error != COG_OK) return app->observation_error;
    int written = rc == COG_OK ? fprintf(stderr, "cog-cli: configuration published generation=%" PRIu64 "\n", generation) :
        fprintf(stderr, "cog-cli: reload refused: %s\n", cog_cli_result_name(rc));
    return written < 0 || fflush(stderr) != 0 ? COG_ERROR_IO : COG_OK;
}

static cog_result_t terminal_open(cog_cli_app_t *app)
{
 app->out=stdout;
 if(cog_cli_metadata(app))return COG_OK;
 app->log_file=app->opts.log_path!=NULL ? fopen(app->opts.log_path,"a") : stderr;
 if(app->log_file==NULL) return COG_ERROR_IO;
 if(app->log_file!=stderr && setvbuf(app->log_file,app->log_buffer,_IOFBF,sizeof(app->log_buffer))!=0) return COG_ERROR_IO;
 return COG_OK;
}
static cog_result_t terminal_close(cog_cli_app_t *app)
{
 cog_result_t rc=COG_OK;
 if(app->log_file!=NULL && app->log_file!=stderr && fclose(app->log_file)!=0) rc=COG_ERROR_IO;
 free(app->frontend_media); app->frontend_media = NULL;
 app->log_file=NULL;return rc;
}
static cog_result_t terminal_log(cog_cli_app_t *app,const char *text,size_t bytes)
{
 if(fwrite(text,1U,bytes,app->log_file)==bytes && fputc('\n',app->log_file)!=EOF && fflush(app->log_file)==0) return COG_OK;
 if(app->observation_error==COG_OK) app->observation_error=COG_ERROR_IO;
 return COG_ERROR_IO;
}
static cog_result_t terminal_text(cog_cli_app_t *app,const char *text,size_t bytes)
{
 return (bytes==0U || fwrite(text,1U,bytes,app->out)==bytes) && fflush(app->out)==0 ? COG_OK : COG_ERROR_IO;
}
static cog_result_t terminal_usage(cog_cli_app_t *app,const cog_session_node_t *node)
{
    cog_chat_request_budget_t budget;
    if (cog_chat_completions_last_budget(app->provider, &budget) == COG_OK) {
        const char *method = budget.method == COG_CHAT_COUNT_MODEL_TOKENIZER ?
            "model tokenizer" : "wire estimate";
        if (fprintf(stderr, "node=%" PRIu64 " request budget (%s): input=%" PRIu64
            " requested-output=%" PRIu32 " allowed-output=%" PRIu32 " body-bytes=%zu\n",
            cog_node_data(node)->node_id, method, budget.input_tokens, budget.requested_output,
            budget.allowed_output, budget.body_bytes) < 0) return COG_ERROR_IO;
        return cog_cli_usage(app, node, stderr, true);
    }
    return cog_cli_usage(app, node, stderr, false);
}
static cog_result_t terminal_ask(cog_cli_app_t *app,const cog_message_tool_call_t *call)
{
 (void)app;
 if (fprintf(stderr, "\nAllow tool %s ", call->name) < 0) return COG_ERROR_IO;
 cog_result_t rc = escaped_bytes(stderr, call->arguments, call->arguments_len);
 if (rc != COG_OK) return rc;
 return fputs("? Type allow or deny: ", stderr) >= 0 && fflush(stderr) == 0 ? COG_OK : COG_ERROR_IO;
}
static void terminal_error(cog_cli_app_t *app,const char *label,cog_result_t error)
{ (void)app; (void)fprintf(stderr,"cog-cli: %s: %s\n",label,cog_cli_result_name(error)); }
static const cli_frontend_t terminal = { terminal_open,terminal_close,terminal_log,terminal_text,terminal_usage,terminal_ask,terminal_error,terminal_idle,cog_cli_metadata_run,cli_terminal_media_print };

cog_result_t cog_cli_terminal_recovery_dialog(cog_runtime_t *runtime, bool interactive,
    int signal_fd)
{
    cog_cli_app_t *app = runtime->app;
    app->frontend = &terminal;
    app->opts.interactive = interactive;
    app->signal_fd = signal_fd;
    cog_result_t rc = terminal_open(app);
    return rc == COG_OK ? cog_cli_metadata_run(app) : rc;
}

static cog_result_t terminal_job_receipts(cog_cli_app_t *app, uint64_t *latest, bool render)
{
    cog_session_snapshot_t snapshot;
    cog_result_t rc = cog_session_snapshot_view(app->session, &snapshot);
    if (rc != COG_OK) return rc;
    uint64_t high = *latest;
    for (size_t i = 0U; i < snapshot.tool_job_count; ++i) {
        const cog_tool_job_record_t *job = &snapshot.tool_jobs[i];
        if (job->receipt_node_id <= *latest) continue;
        if (render && (fprintf(stderr, "Job job-%016" PRIx64 " accepted\n", job->id) < 0 ||
            fflush(stderr) != 0)) return COG_ERROR_IO;
        if (job->receipt_node_id > high) high = job->receipt_node_id;
    }
    *latest = high;
    return COG_OK;
}

static cog_result_t terminal_publish(cog_runtime_t *runtime, terminal_policy_t *policy)
{
    cog_runtime_view_t view;
    cog_result_t rc = cog_runtime_view(runtime, &view);
    if (rc == COG_ERROR_AGAIN) return COG_OK;
    if (rc != COG_OK) return rc;
    cog_cli_app_t *app = runtime->app;
    if (view.policy == NULL) policy->selected.serial = 0U;
    else if (policy->selected.serial != view.policy->serial) {
        policy->selected = *view.policy;
        strcpy(policy->call_id, view.policy->call_id);
        strcpy(policy->tool_name, view.policy->tool_name);
        memcpy(policy->arguments, view.policy->arguments, view.policy->argument_bytes);
        policy->selected.call_id = policy->call_id;
        policy->selected.tool_name = policy->tool_name;
        policy->selected.arguments = policy->arguments;
        if (app->opts.interactive && !app->stdin_eof) {
            const cog_message_tool_call_t call = {.name = policy->tool_name, .arguments = policy->arguments,
                .arguments_len = policy->selected.argument_bytes};
            rc = terminal_ask(app, &call);
            if (rc != COG_OK) return rc;
        }
    }
    rc = cog_runtime_ack(runtime, view.serial);
    if (rc == COG_OK && view.policy && (!app->opts.interactive || app->stdin_eof))
        rc = terminal_decision(app, &policy->selected, false);
    return rc;
}

cog_result_t cog_cli_terminal_drive(cog_runtime_t *runtime, bool interactive,
    bool usage, int signal_fd)
{
    cog_cli_app_t *app = runtime->app;
    app->frontend = &terminal;
    app->opts.interactive = interactive;
    app->opts.show_usage = usage;
    app->signal_fd = signal_fd;
    cog_result_t primary = terminal_open(app);
    if (primary == COG_OK && interactive &&
        (fprintf(stderr, "Session: %s\n", cog_session_id(app->session)) < 0 || fflush(stderr) != 0))
        primary = COG_ERROR_IO;
    if (primary != COG_OK) return primary;
    terminal_runtime_state_t state = {0};
    if (runtime->config.background_job_timeout_ms) {
        state.job_reply_capacity = 256U + runtime->config.session.max_tool_job_output_bytes * 6U;
        state.job_reply = malloc(state.job_reply_capacity);
        if (!state.job_reply) return COG_ERROR_NOMEM;
        primary = terminal_job_receipts(app, &state.job_receipt, false);
    }
    if (primary != COG_OK) { free(state.job_reply); return primary; }
    primary = cog_runtime_begin(runtime);
    if (primary != COG_OK && !runtime->begun) { free(state.job_reply); return primary; }
    if (primary != COG_OK) cog_cli_app_stop(app);
    cog_runtime_step_t step = {0};
    while (!step.done) {
        cog_result_t rc = cog_runtime_step(runtime, &step);
        if (rc == COG_ERROR_AGAIN) rc = COG_OK;
        if (rc == COG_OK) rc = step.outcome;
        if (rc == COG_OK && primary == COG_OK && state.job_reply)
            rc = terminal_job_receipts(app, &state.job_receipt, true);
        if (rc == COG_OK && primary == COG_OK && !step.done) rc = terminal_publish(runtime, &state.policy);
        if (rc == COG_OK && primary == COG_OK && !step.done)
            rc = terminal_input(app, step.max_wait_ms, &state);
        if (rc != COG_OK && primary == COG_OK) {
            primary = rc;
            app->shutdown = true;
            cog_cli_app_stop(app);
        }
    }
    free(state.job_reply);
    return primary;
}

cog_result_t cog_cli_app_new(cog_cli_app_t **out,const cog_cli_options_t *options)
{ return cli_app_new_frontend(out,options,&terminal); }

void cog_cli_app_free(cog_cli_app_t *app)
{
 if(app==NULL)return;
 cog_result_t rc=app->headless==NULL ? cli_app_dispose(&app,COG_OK) : cog_cli_execution_close(&app,COG_OK);
 if(rc!=COG_OK)terminal_error(NULL,"application cleanup",rc);
}
