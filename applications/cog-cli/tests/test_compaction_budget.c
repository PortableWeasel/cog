/** @file test_compaction_budget.c @brief Exact synthetic token counter through a real HTTP transport. */
#include <cog_cli/cli.h>
#include "../../../libraries/cog-runtime/src/app_internal.h"
#include <cog/chat_completions.h>
#include <curl/curl.h>
#include <assert.h>
#include <string.h>
#include <inttypes.h>
#include <stdio.h>

static cog_result_t count(void *context, const char *model, const char *wire, size_t bytes, uint64_t *out)
{
    (void)context;
    assert(!strcmp(model, "exact-model") && strlen(wire) == bytes);
    bool folding = strstr(wire, "Write the updated conversation summary") != NULL;
    uint64_t total = folding ? 54U : 0U;
    if (!folding) {
        assert(strstr(wire, "Pinned rules") && strstr(wire, "\"tools\"") &&
               strstr(wire, "child-7-message") && strstr(wire, "request_id=7:1") &&
               strstr(wire, "Current exact input"));
        total = 55U;
    }
    if (strstr(wire, "Old exchange A")) total += 24U;
    if (strstr(wire, "Old exchange B")) total += 24U;
    if (strstr(wire, "Old exchange C")) total += 24U;
    if (strstr(wire, "conversation_summary")) total += 8U;
    *out = total;
    return COG_OK;
}
static void row(cog_cli_app_t *app, cog_message_role_t role, const char *name, const char *text)
{
    cog_message_t m = {.role=role, .name=name, .content=text, .content_len=strlen(text)};
    assert(cog_session_append(app->session, &m, NULL) == COG_OK);
}
static void recorded_tool(cog_cli_app_t *app)
{
    cog_message_tool_call_t call = {.id="same-call", .name="run_command", .arguments="{}", .arguments_len=2};
    cog_message_t m = {.role=COG_MESSAGE_ROLE_ASSISTANT, .tool_calls=&call, .tool_call_count=1};
    cog_session_node_t *a = NULL;
    assert(cog_session_append(app->session, &m, &a) == COG_OK);
    uint64_t node = cog_node_data(a)->node_id;
    assert(cog_session_tool_transition(app->session, a, call.id,
                                      COG_TOOL_EXECUTION_PROPOSED, COG_TOOL_EXECUTION_STARTED) == COG_OK);
    assert(cog_store_tool_output_save(app->store, cog_session_id(app->session), node, 0, "raw", 3) == COG_OK);
    char text[240];
    int length = snprintf(text, sizeof(text), "status=ok; truncated=true; side_effects_possible=true; exit_status=0\n"
                          "artifact=tool-%" PRIu64 "-0; bytes=3; retained=3; full=true\nRAW_PREVIEW", node);
    assert(length > 0 && (size_t)length < sizeof(text));
    m = (cog_message_t){.role=COG_MESSAGE_ROLE_TOOL, .name=call.name, .tool_call_id=call.id,
                        .content=text, .content_len=(size_t)length};
    assert(cog_session_append(app->session, &m, NULL) == COG_OK);
    assert(cog_session_tool_transition(app->session, a, call.id,
                                      COG_TOOL_EXECUTION_STARTED, COG_TOOL_EXECUTION_SUCCEEDED) == COG_OK);
}
static void restart_phases(const char *path)
{
    cog_store_t *store = NULL;
    cog_store_config_t storage = {.base_dir=path};
    assert(cog_store_new(&store, &storage) == COG_OK);
    cog_session_t *s = NULL;
    cog_session_config_t config = {.id="crash-phases", .max_nodes=16, .max_turn_events=4};
    cli_summary_reserve(&config);
    assert(cog_session_new(&s, &config) == COG_OK);
    cog_message_t m = {.role=COG_MESSAGE_ROLE_USER,.content="old",.content_len=3};
    assert(cog_session_append(s, &m, NULL) == COG_OK);
    m.role = COG_MESSAGE_ROLE_ASSISTANT;
    assert(cog_session_append(s, &m, NULL) == COG_OK);
    cog_turn_event_t current = {.kind=COG_TURN_USER,.ordinal=1,.text="work",.text_bytes=4};
    uint64_t sequence; size_t inserted;
    assert(cog_session_admit_turn_event(s, 1, &current, &sequence) == COG_OK);
    assert(cog_session_commit_ready_turn_events(s,1,NULL,&inserted) == COG_OK && inserted == 1);
    for (int phase = 0; phase < 3; ++phase) {
        assert(cog_store_save(store, s) == COG_OK);
        cog_session_free(s);
        s = NULL;
        cog_session_t *loaded = NULL;
        assert(cog_store_load(store,"crash-phases",&loaded) == COG_OK);
        cog_session_snapshot_t snap;
        assert(cog_session_snapshot_view(loaded,&snap) == COG_OK);
        assert(cog_session_restore(&s,&config,&snap) == COG_OK);
        cog_session_free(loaded);
        assert(cog_session_snapshot_view(s,&snap) == COG_OK && snap.turn_request_node_id == 3 &&
               snap.node_count == 3 && snap.turn_request_started == (phase == 2));
        cog_session_summary_t summary;
        assert(cog_session_summary_view(s,NULL,&summary) == (phase ? COG_OK : COG_ERROR_NOT_FOUND));
        if (!phase) {
            summary = (cog_session_summary_t){.first_node_id=1,.last_node_id=2,.message_count=2,
                                              .text="notes",.text_bytes=5};
            assert(cog_session_summary_add(s,&summary) == COG_OK);
        } else if (phase == 1) {
            assert(!strcmp(summary.text, "notes") && cog_session_start_turn_request(s) == COG_OK);
        }
    }
    cog_session_free(s);
    cog_store_free(store);
}
int main(int argc, char **argv)
{
    assert(argc == 3 && curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK);
    cog_net_ctx_t *net = NULL;
    cog_net_config_t cfg = {.host_runtime_initialized=true, .dependency_memory=COG_NET_DEPENDENCY_MEMORY_DYNAMIC};
    assert(cog_net_new(&net, &cfg) == COG_OK);
    cog_cli_options_t opts = {.prompt="Current exact input", .backend=COG_CLI_BACKEND_REAL,
        .model_id="exact-model", .base_url=argv[1], .endpoint_name="openai.chat-completions",
        .model_context_window=100, .allow_unauthenticated=true, .net=net, .store_dir=argv[2], .store_mode=COG_CLI_STORE_DURABLE,
        .workspace_root=argv[2], .tool_policy=COG_CLI_TOOL_POLICY_ALLOW, .max_output_tokens=20,
        .explicit_options=COG_CLI_OPT_BACKEND|COG_CLI_OPT_MODEL|COG_CLI_OPT_BASE_URL|COG_CLI_OPT_ENDPOINT|
            COG_CLI_OPT_STORE_MODE|COG_CLI_OPT_STORE_DIR|COG_CLI_OPT_WORKSPACE|COG_CLI_OPT_POLICY|COG_CLI_OPT_OUTPUT_TOKENS};
    cog_cli_app_t *app = NULL;
    assert(cog_cli_app_new(&app, &opts) == COG_OK);
    assert(cog_chat_completions_set_counter(app->provider, count, NULL) == COG_OK);
    restart_phases(argv[2]);
    row(app, COG_MESSAGE_ROLE_SYSTEM, NULL, "Pinned rules");
    const char *old[] = {"Old exchange A", "Old exchange B", "Old exchange C"};
    for (size_t i = 0; i < 3; ++i) {
        row(app, COG_MESSAGE_ROLE_USER, NULL, old[i]);
        recorded_tool(app);
        row(app, COG_MESSAGE_ROLE_ASSISTANT, NULL, "decision recorded");
    }
    row(app, COG_MESSAGE_ROLE_USER, "child-7-message", "Waiting: request_id=7:1");
    assert(cog_cli_app_run(app) == COG_OK);
    assert(app->compaction.attempt == 3U && app->compaction.used.message_count == 12U);
    assert(strstr(app->compaction.used.text, "artifact=tool-3-0;") &&
           strstr(app->compaction.used.text, "artifact=tool-7-0;") &&
           strstr(app->compaction.used.text, "artifact=tool-11-0;"));
    cog_chat_request_budget_t b;
    assert(cog_chat_completions_last_budget(app->provider, &b) == COG_OK &&
           b.method == COG_CHAT_COUNT_MODEL_TOKENIZER && b.input_tokens == 63U &&
           b.allowed_output == 20U);
    size_t n = 0;
    assert(cog_session_copy_history(app->session, NULL, app->history, CLI_NODES, &n) == COG_OK);
    assert(n == 16 && !strcmp(app->history[13].name, "child-7-message"));
    for (size_t i = 0; i < 3; ++i) assert(!strcmp(app->history[1+4*i].content, old[i]));
    cog_cli_app_free(app);
    cog_net_free(net);
    curl_global_cleanup();
    return 0;
}
