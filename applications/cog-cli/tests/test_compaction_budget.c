/** @file test_compaction_budget.c @brief Exact synthetic token counter through a real HTTP transport. */
#include "../../../libraries/cog-runtime/src/app_internal.h"
#include <cog/chat_completions.h>
#include <curl/curl.h>
#include <assert.h>
#include <string.h>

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
    row(app, COG_MESSAGE_ROLE_SYSTEM, NULL, "Pinned rules");
    const char *old[] = {"Old exchange A", "Old exchange B", "Old exchange C"};
    for (size_t i = 0; i < 3; ++i) {
        row(app, COG_MESSAGE_ROLE_USER, NULL, old[i]);
        row(app, COG_MESSAGE_ROLE_ASSISTANT, NULL, "decision recorded");
    }
    row(app, COG_MESSAGE_ROLE_USER, "child-7-message", "Waiting: request_id=7:1");
    assert(cog_cli_app_run(app) == COG_OK);
    assert(app->compaction.attempt == 3U && app->compaction.used.message_count == 6U);
    cog_chat_request_budget_t b;
    assert(cog_chat_completions_last_budget(app->provider, &b) == COG_OK &&
           b.method == COG_CHAT_COUNT_MODEL_TOKENIZER && b.input_tokens == 63U &&
           b.allowed_output == 20U);
    size_t n = 0;
    assert(cog_session_copy_history(app->session, NULL, app->history, CLI_NODES, &n) == COG_OK);
    assert(n == 10 && !strcmp(app->history[7].name, "child-7-message"));
    for (size_t i = 0; i < 3; ++i) assert(!strcmp(app->history[1+2*i].content, old[i]));
    cog_cli_app_free(app);
    cog_net_free(net);
    curl_global_cleanup();
    return 0;
}
