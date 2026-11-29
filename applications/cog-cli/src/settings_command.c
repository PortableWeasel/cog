#define _POSIX_C_SOURCE 200809L
#include "settings_command.h"
#include "../../../libraries/cog-runtime/src/runtime_internal.h"
#include <cog/settings.h>
#include <errno.h>
#include <time.h>
#include <curl/curl.h>
#include <cog/model_catalog.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static void usage(FILE *stream)
{
    fputs("Usage: cog config [--dir PATH] [--editor NAME] COMMAND\n"
          "  set PATH VALUE     Stage a schema field\n"
          "  delete PATH        Stage removal of a field or subtree\n"
          "  get PATH           Print a staged value\n"
          "  show [PATH]        Print staged fields and values\n"
          "  list [PATH]        List collections, instances, fields or reference targets\n"
          "  models discover PROVIDER   Print exact service model IDs from the committed connection\n"
          "  changes            Show staged assignments and deletions\n"
          "  commit             Validate and save this editor's draft\n"
          "  revert             Discard this editor's draft\n", stream);
}
static int make_directory(char *path)
{
    for (char *at = path + 1; ; ++at) {
        if (*at != '/' && *at) continue;
        char end = *at;
        *at = '\0';
        int rc = mkdir(path, 0700);
        *at = end;
        if (rc && errno != EEXIST) return -1;
        if (!end) return 0;
    }
}
enum operation { SET, DELETE, GET, SHOW, LIST, CHANGES, COMMIT, REVERT };
static const struct command { const char *name; int min, max; enum operation op; } commands[] = {
    {"set",2,2,SET}, {"delete",1,1,DELETE}, {"get",1,1,GET}, {"show",0,1,SHOW},
    {"list",0,1,LIST}, {"changes",0,0,CHANGES}, {"commit",0,0,COMMIT}, {"revert",0,0,REVERT}
};
static cog_result_t print_entry(void *opaque, const char *path, const char *value)
{
    const struct command *cmd = opaque;
    int n;
    if (cmd->op == LIST) n = puts(path);
    else if (!value) n = printf("- %s\n", path);
    else n = printf("%s%s = %s\n", cmd->op == CHANGES ? "+ " : "", path, value);
    return n < 0 ? COG_ERROR_IO : COG_OK;
}
static cog_result_t settings_directory(const char *dir, char directory[4096])
{
    const char *base = getenv("XDG_CONFIG_HOME");
    int n;
    if (dir && *dir) n = snprintf(directory, 4096U, "%s", dir);
    else if (!dir && base && *base == '/') n = snprintf(directory, 4096U, "%s/cog", base);
    else if (!dir && (base = getenv("HOME")) && *base == '/')
        n = snprintf(directory, 4096U, "%s/.config/cog", base);
    else return COG_ERROR_NOT_FOUND;
    return n > 0 && n < 4096 ? COG_OK : COG_ERROR_LIMIT;
}
#define CATALOG_BYTES (2U * 1024U * 1024U)
#define PARSER_BYTES (8U * CATALOG_BYTES)

static cog_result_t print_model(void *user, const char *name)
{
    (void)user;
    return puts(name) < 0 ? COG_ERROR_IO : COG_OK;
}

static cog_result_t read_catalog(cog_net_ctx_t *net, cog_request_id_t id, char *body)
{
    size_t used = 0;
    uint64_t start = 0;
    for (;;) {
        struct timespec ts;
        if (clock_gettime(CLOCK_MONOTONIC, &ts)) return COG_ERROR_IO;
        uint64_t now = (uint64_t)ts.tv_sec * 1000U + (uint64_t)ts.tv_nsec / 1000000U;
        if (!start) start = now;
        if (now - start >= 15000U) return COG_ERROR_TIMEOUT;
        uint64_t deadline;
        cog_result_t rc = cog_net_service(net, now, &deadline);
        if (rc != COG_OK) return rc;
        cog_net_response_t item;
        rc = cog_net_peek_request(net, id, &item);
        if (rc == COG_ERROR_AGAIN) {
            const struct timespec delay = {0, 1000000};
            nanosleep(&delay, NULL);
            continue;
        }
        if (rc != COG_OK) return rc;
        if (item.http_status == 401 || item.http_status == 403) return COG_ERROR_DENIED;
        if (item.outcome != COG_OK) return item.outcome;
        if (item.http_status && item.http_status != 200) return COG_ERROR_UNAVAILABLE;
        if (item.chunk_len > CATALOG_BYTES - used) return COG_ERROR_LIMIT;
        if (item.chunk_len) memcpy(body + used, item.chunk, item.chunk_len);
        used += item.chunk_len;
        rc = cog_net_ack(net, id, item.sequence);
        if (rc != COG_OK) return rc;
        if (item.is_complete) {
            void *scratch = malloc(PARSER_BYTES);
            if (!scratch) return COG_ERROR_NOMEM;
            rc = cog_model_catalog_decode(body, used, scratch, PARSER_BYTES, print_model, NULL);
            free(scratch);
            return rc;
        }
    }
}

static cog_result_t discover(const char *directory, const char *name)
{
    cog_settings_profile_t connection;
    cog_result_t rc = cog_settings_resolve_provider(directory, name, &connection);
    if (rc != COG_OK) return rc;
    if (!*connection.credential_ref) return COG_ERROR_DENIED;
    if (strncmp(connection.credential_ref, "env:", 4)) return COG_ERROR_UNSUPPORTED;
    const char *env_name = connection.credential_ref + 4;
    const char *letters = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_";
    if (!*env_name || !strchr(letters, *env_name) ||
        env_name[strspn(env_name, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_0123456789")])
        return COG_ERROR_INVALID_ARG;
    const char *token = getenv(env_name);
    if (!token || !*token) return COG_ERROR_DENIED;
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) return COG_ERROR_UNAVAILABLE;
    cog_net_config_t config = {.max_connections = 1, .host_runtime_initialized = true,
        .dependency_memory = COG_NET_DEPENDENCY_MEMORY_DYNAMIC,
        .ca_bundle = *connection.ca_bundle ? connection.ca_bundle : NULL};
    cog_net_ctx_t *net = NULL;
    rc = cog_net_new(&net, &config);
    cog_request_id_t id;
    if (rc == COG_OK) rc = cog_model_catalog_request(net, connection.contract,
        connection.base_url, token, &id);
    if (rc == COG_OK) {
        char *body = malloc(CATALOG_BYTES);
        rc = body ? read_catalog(net, id, body) : COG_ERROR_NOMEM;
        free(body);
        cog_result_t released = cog_net_request_release(net, id);
        if (rc == COG_OK) rc = released;
    }
    cog_net_free(net);
    curl_global_cleanup();
    return rc;
}

int cog_cli_settings_command(int argc, char **argv)
{
    const char *dir = NULL, *editor = "default";
    while (argc >= 2) {
        if (!strcmp(argv[0], "--dir")) dir = argv[1];
        else if (!strcmp(argv[0], "--editor")) editor = argv[1];
        else break;
        argc -= 2;
        argv += 2;
    }
    if (!argc || (argc == 1 && (!strcmp(argv[0], "--help") || !strcmp(argv[0], "help")))) {
        usage(stdout);
        return 0;
    }
    if (!strcmp(argv[0], "models")) {
        if (argc != 3 || strcmp(argv[1], "discover")) { usage(stderr); return 2; }
        char directory[4096];
        cog_result_t rc = settings_directory(dir, directory);
        if (rc == COG_OK) rc = discover(directory, argv[2]);
        if (rc == COG_OK && fflush(stdout)) rc = COG_ERROR_IO;
        if (rc == COG_OK) return 0;
        const char *reason = "catalog unavailable";
        if (rc == COG_ERROR_DENIED) reason = "authentication failed";
        if (rc == COG_ERROR_LIMIT) reason = "catalog exceeds capacity";
        if (rc == COG_ERROR_PROTOCOL) reason = "invalid catalog response";
        if (rc == COG_ERROR_UNSUPPORTED) reason = "unsupported provider or credential reference";
        fprintf(stderr, "cog config models discover: %s (%d)\n", reason, (int)rc);
        return 1;
    }
    const struct command *cmd = NULL;
    for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); ++i)
        if (!strcmp(argv[0], commands[i].name)) cmd = &commands[i];
    if (!cmd || argc-1 < cmd->min || argc-1 > cmd->max) { usage(stderr); return 2; }
    char directory[4096];
    if (settings_directory(dir, directory) != COG_OK || make_directory(directory)) {
        fputs("cog config: cannot open settings directory\n", stderr); return 1;
    }
    cog_settings_t *s = NULL;
    cog_result_t rc = cog_settings_open(&s, directory, editor);
    const char *path = argc >= 2 ? argv[1] : "", *value = NULL;
    if (rc == COG_OK) {
        switch (cmd->op) {
        case SET: rc = cog_settings_set(s, path, argv[2]); break;
        case DELETE: rc = cog_settings_delete(s, path); break;
        case GET:
            rc = cog_settings_get(s, path, &value);
            if (rc == COG_OK && puts(value) < 0) rc = COG_ERROR_IO;
            break;
        case SHOW: rc = cog_settings_show(s, path, print_entry, (void *)cmd); break;
        case LIST: rc = cog_settings_list(s, path, print_entry, (void *)cmd); break;
        case CHANGES: rc = cog_settings_changes(s, print_entry, (void *)cmd); break;
        case COMMIT: rc = cog_settings_commit(s); break;
        case REVERT: rc = cog_settings_revert(s); break;
        }
    }
    if (rc != COG_OK && cmd->op == COMMIT && *cog_settings_invalid_field(s))
        fprintf(stderr, "Check setting %s\n", cog_settings_invalid_field(s));
    cog_settings_close(s);
    if (rc == COG_OK && fflush(stdout)) rc = COG_ERROR_IO;
    if (rc == COG_OK) return 0;
    const char *reason = "settings operation failed";
    switch (rc) {
    case COG_ERROR_INVALID_ARG: reason = "invalid field, value or required reference"; break;
    case COG_ERROR_AGAIN: reason = "stale draft; inspect changes and revert before restaging"; break;
    case COG_ERROR_NOT_FOUND: reason = "path not found"; break;
    case COG_ERROR_INDETERMINATE: reason = "durability uncertain; read current settings before retrying"; break;
    case COG_ERROR_UNSUPPORTED: reason = "unsupported API contract or revision"; break;
    default: break;
    }
    fprintf(stderr, "cog config %s: %s (%d)\n", cmd->name, reason, (int)rc);
    return 1;
}

cog_result_t cog_cli_load_selection(const char *name, const char *agent,
    cog_cli_options_t *options, cog_cli_saved_selection_t *selection)
{
    if (options->explicit_options & (COG_CLI_OPT_BASE_URL | COG_CLI_OPT_ENDPOINT | COG_CLI_OPT_CREDENTIAL))
        return COG_ERROR_INVALID_ARG;
    cog_result_t rc = settings_directory(NULL, selection->directory);
    if (rc != COG_OK) return rc;
    const char *model = (options->explicit_options & COG_CLI_OPT_MODEL) ? options->model_id : NULL;
    cog_settings_profile_t *profile = &selection->profile;
    if (agent) {
        cog_settings_agent_t resolved;
        rc = cog_settings_resolve_agent(selection->directory, agent, name, model, &resolved);
        if (rc == COG_OK) {
            *profile = resolved.profile;
            memcpy(selection->agent_file, resolved.instructions_file, strlen(resolved.instructions_file) + 1U);
        }
    } else {
        rc = cog_settings_resolve_profile(selection->directory, name, model, profile);
    }
    if (rc != COG_OK) return rc;
    if (!profile->credential_ref[0]) return COG_ERROR_NOT_FOUND;
    options->endpoint_name = !strcmp(profile->contract, "openrouter.chat-completions")
        ? "openrouter" : profile->contract;
    options->model_id = profile->model;
    options->base_url = profile->base_url;
    options->credential_ref = profile->credential_ref;
#define SET_LIMIT(member, bit, present) do { \
    if ((present) && !(options->explicit_options & (bit))) { \
        options->member = profile->limits.member; \
        options->saved_limit_options |= (bit); \
    } \
} while (0)
    SET_LIMIT(max_output_tokens, COG_CLI_OPT_OUTPUT_TOKENS, profile->limits.max_output_tokens);
    SET_LIMIT(max_tool_rounds, COG_CLI_OPT_TOOL_ROUNDS, profile->limits.max_tool_rounds);
    SET_LIMIT(max_turn_ms, COG_CLI_OPT_TURN_MS, profile->limits.max_turn_ms);
    SET_LIMIT(max_tool_ms, COG_CLI_OPT_TOOL_MS, profile->limits.max_tool_ms);
    SET_LIMIT(max_tool_output_bytes, COG_CLI_OPT_TOOL_OUTPUT, profile->limits.max_tool_output_bytes);
    SET_LIMIT(max_context_bytes, COG_CLI_OPT_CONTEXT, profile->limits.max_context_bytes);
    SET_LIMIT(max_retries, COG_CLI_OPT_RETRIES, profile->limits.retries_set);
    SET_LIMIT(max_retry_elapsed_ms, COG_CLI_OPT_RETRY_MS, profile->limits.max_retry_elapsed_ms);
#undef SET_LIMIT
    options->parallel_tool_calls_set = profile->parallel_tool_calls_set;
    options->parallel_tool_calls = profile->parallel_tool_calls;
    options->explicit_options |= COG_CLI_OPT_MODEL | COG_CLI_OPT_BASE_URL |
        COG_CLI_OPT_ENDPOINT | COG_CLI_OPT_CREDENTIAL;
    return COG_OK;
}

cog_result_t cog_cli_load_child_profile(const char *name, uint64_t generation,
    const cog_cli_configuration_t *parent, const cog_cli_child_profile_t *ceiling,
    const cog_instruction_snapshot_t *inherited, cog_cli_configuration_t **out,
    cog_instruction_snapshot_t **instructions, char *ca, size_t capacity)
{
    cog_cli_options_t options = {0};
    cog_cli_saved_selection_t saved = {0};
    cog_result_t rc = cog_cli_load_selection(name, NULL, &options, &saved);
    if (rc != COG_OK) {
        fputs(rc == COG_ERROR_NOT_FOUND ? "cog-cli: unknown child profile or required reference\n" :
            "cog-cli: could not resolve child profile\n", stderr);
        return rc;
    }
    size_t bytes = strlen(saved.profile.ca_bundle) + 1U;
    if (bytes > capacity) return COG_ERROR_LIMIT;
    memcpy(ca, saved.profile.ca_bundle, bytes);
    options.backend = COG_CLI_BACKEND_REAL;
    options.store_mode = COG_CLI_STORE_DISABLED;
    options.explicit_options |= COG_CLI_OPT_BACKEND | COG_CLI_OPT_STORE_MODE;
    rc = cog_cli_configuration_new(out, &options, generation);
    if (rc == COG_OK && (inherited || saved.profile.system_prompt_file[0]))
        rc = cli_runtime_child_snapshot(instructions, inherited, saved.directory,
            &saved.profile, cog_cli_configuration_options(*out), parent, ceiling);
    return rc;
}
