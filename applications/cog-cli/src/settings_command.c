#define _POSIX_C_SOURCE 200809L
#include "settings_command.h"
#include "session_config.h"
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
          "  limits [--profile NAME] [--model ALIAS] [--offline] [limit options]   Report JSON limits\n"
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

static cog_result_t read_catalog(cog_net_ctx_t *net, cog_request_id_t id, char *body,
    const char *selected, cog_model_catalog_limits_t *limits, uint32_t *modalities)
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
            rc = selected ? cog_model_catalog_details(body, used, scratch, PARSER_BYTES, selected, limits, modalities)
                          : cog_model_catalog_decode(body, used, scratch, PARSER_BYTES, print_model, NULL);
            free(scratch);
            return rc;
        }
    }
}

static cog_result_t prefixed_path(const char *directory, const char *path, char *out, size_t capacity)
{
    int n = snprintf(out, capacity, "%s/%s", directory, path);
    return n < 0 || (size_t)n >= capacity ? COG_ERROR_LIMIT : COG_OK;
}

static cog_result_t expand_path(const char *prefix, const char *suffix, char *path)
{
    if (prefix == NULL || !*prefix)
        return COG_ERROR_NOT_FOUND;
    char result[COG_SETTINGS_VALUE_CAPACITY];
    cog_result_t rc = prefixed_path(prefix, suffix, result, sizeof(result));
    if (rc == COG_OK) memcpy(path, result, strlen(result) + 1U);
    return rc;
}

cog_result_t cog_cli_fetch_catalog(const char *directory, const cog_settings_profile_t *connection,
    const char *selected, cog_model_catalog_limits_t *limits, uint32_t *modalities)
{
    cog_result_t rc;
    const char *token = NULL;
    if (*connection->credential_ref) {
        if (strncmp(connection->credential_ref, "env:", 4)) return COG_ERROR_UNSUPPORTED;
        const char *env_name = connection->credential_ref + 4;
        const char *letters = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_";
        if (!*env_name || !strchr(letters, *env_name) ||
            env_name[strspn(env_name, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_0123456789")])
            return COG_ERROR_INVALID_ARG;
        token = getenv(env_name);
        if (!token || !*token) return COG_ERROR_DENIED;
    } else if (!connection->schema_version) {
        return COG_ERROR_DENIED;
    }
    char expanded_ca[COG_SETTINGS_VALUE_CAPACITY];
    const char *ca = *connection->ca_bundle ? connection->ca_bundle : NULL;
    if (connection->schema_version && *connection->ca_bundle && connection->ca_bundle[0] != '/') {
        rc = expand_path(directory, connection->ca_bundle, expanded_ca);
        ca = expanded_ca;
        if (rc != COG_OK) return rc;
    }
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) return COG_ERROR_UNAVAILABLE;
    cog_net_config_t config = {.max_connections = 1, .host_runtime_initialized = true,
        .dependency_memory = COG_NET_DEPENDENCY_MEMORY_DYNAMIC,
        .ca_bundle = ca};
    cog_net_ctx_t *net = NULL;
    rc = cog_net_new(&net, &config);
    cog_request_id_t id;
    if (rc == COG_OK) rc = cog_model_catalog_request(net, connection->contract,
        connection->base_url, token, &id);
    if (rc == COG_OK) {
        char *body = malloc(CATALOG_BYTES);
        rc = body ? read_catalog(net, id, body, selected, limits, modalities) : COG_ERROR_NOMEM;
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
    if (!strcmp(argv[0], "limits")) {
        char directory[4096];
        cog_result_t rc = settings_directory(dir, directory);
        if (rc == COG_OK) rc = cog_cli_limits_command(directory, argc - 1, argv + 1);
        if (rc == COG_OK) return 0;
        fprintf(stderr, "cog config limits: could not resolve limits (%d)\n", (int)rc);
        return 1;
    }
    if (!strcmp(argv[0], "models")) {
        if (argc != 3 || strcmp(argv[1], "discover")) { usage(stderr); return 2; }
        char directory[4096];
        cog_result_t rc = settings_directory(dir, directory);
        cog_settings_profile_t connection;
        if (rc == COG_OK) rc = cog_settings_resolve_provider(directory, argv[2], &connection);
        if (rc == COG_OK) rc = cog_cli_fetch_catalog(directory, &connection, NULL, NULL, NULL);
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

static cog_result_t apply_saved_options(cog_cli_options_t *options, cog_settings_profile_t *profile)
{
    options->settings_v1 = profile->schema_version != 0U;
#define SAVE(option, value, bit, present) do { \
    if ((present) && !(options->explicit_options & (bit))) { \
        options->option = (value); \
        options->saved_limit_options |= (bit); \
    } \
} while (0)
#define LIMIT(option, bit) SAVE(option, profile->limits.option, bit, profile->limits.option)
    LIMIT(max_output_tokens, COG_CLI_OPT_OUTPUT_TOKENS);
    LIMIT(max_tool_rounds, COG_CLI_OPT_TOOL_ROUNDS);
    LIMIT(max_turn_ms, COG_CLI_OPT_TURN_MS);
    LIMIT(max_tool_ms, COG_CLI_OPT_TOOL_MS);
    LIMIT(max_tool_output_bytes, COG_CLI_OPT_TOOL_OUTPUT);
    LIMIT(max_context_bytes, COG_CLI_OPT_CONTEXT);
    SAVE(max_retries, profile->limits.max_retries, COG_CLI_OPT_RETRIES, profile->limits.retries_set);
    LIMIT(max_retry_elapsed_ms, COG_CLI_OPT_RETRY_MS);
#undef LIMIT
    if (!options->settings_v1) return COG_OK;
    cog_result_t rc = COG_OK;
    const char *home = getenv("HOME");
    if (strncmp(profile->workspace, "~/", 2U) == 0 && !(options->explicit_options & COG_CLI_OPT_WORKSPACE))
        rc = expand_path(home, profile->workspace + 2U, profile->workspace);
    if (rc == COG_OK && strncmp(profile->store_directory, "~/", 2U) == 0 &&
        !(options->explicit_options & COG_CLI_OPT_STORE_DIR))
        rc = expand_path(home, profile->store_directory + 2U, profile->store_directory);
    if (rc != COG_OK) return rc;
    SAVE(workspace_root, profile->workspace, COG_CLI_OPT_WORKSPACE, *profile->workspace);
    SAVE(store_dir, profile->store_directory, COG_CLI_OPT_STORE_DIR, *profile->store_directory);
    cog_cli_store_mode_t mode = strcmp(profile->store_mode, "durable") == 0
        ? COG_CLI_STORE_DURABLE : COG_CLI_STORE_DISABLED;
    SAVE(store_mode, mode, COG_CLI_OPT_STORE_MODE, *profile->store_mode);
    cog_cli_tool_policy_t policy = strcmp(profile->tool_policy, "allow") == 0
        ? COG_CLI_TOOL_POLICY_ALLOW : strcmp(profile->tool_policy, "ask") == 0
            ? COG_CLI_TOOL_POLICY_ASK : COG_CLI_TOOL_POLICY_DENY;
    SAVE(tool_policy, policy, COG_CLI_OPT_POLICY, *profile->tool_policy);
    if (options->session_action == COG_CLI_SESSION_LIST || options->session_action == COG_CLI_SESSION_RECOVER)
        return COG_OK;
    SAVE(background_job_timeout_ms, profile->job_timeout_ms, COG_CLI_OPT_JOB_TIMEOUT, profile->job_timeout_set);
    SAVE(max_tool_jobs, profile->job_max_retained, COG_CLI_OPT_JOB_COUNT, profile->job_max_retained);
    SAVE(max_tool_job_output_bytes, profile->job_output_bytes, COG_CLI_OPT_JOB_OUTPUT, profile->job_output_bytes);
#undef SAVE
    return COG_OK;
}

static cog_result_t grant_workspace_tool(void *opaque, const char *path, const char *name)
{
    (void)path;
    uint32_t *grants = opaque;
    *grants |= cli_proposal_grant(name);
    for (size_t i = 0; i < cog_workspace_tools.count; ++i)
        if (strcmp(name, cog_workspace_tools.tools[i].name) == 0)
            *grants |= (uint32_t)(1U << i);
    return COG_OK;
}

cog_result_t cog_cli_load_overrides(const char *name, const char *agent, const cog_settings_overrides_t *overrides,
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
        rc = cog_settings_resolve_agent_selection(selection->directory, agent, name, model, &resolved, &selection->keys);
        if (rc != COG_OK) return rc;
        *profile = resolved.profile;
        if (!profile->schema_version) {
            memcpy(selection->agent_file, resolved.instructions_file, strlen(resolved.instructions_file) + 1U);
        } else {
            size_t i = 0;
            while (i < profile->agent_count && strcmp(profile->agents[i].name, agent) != 0)
                ++i;
            if (i == profile->agent_count) {
                if (i == COG_SETTINGS_PROFILE_AGENTS_MAX) return COG_ERROR_LIMIT;
                cog_settings_profile_agent_t *role = &profile->agents[profile->agent_count++];
                memcpy(role->name, agent, strlen(agent) + 1U);
                memcpy(role->instructions_file, resolved.instructions_file, strlen(resolved.instructions_file) + 1U);
                memcpy(role->tools, resolved.tools, strlen(resolved.tools) + 1U);
            }
        }
    } else {
        cog_settings_overrides_t from_cli = {.model = model};
        rc = cog_settings_resolve_selection(selection->directory, name, overrides ? overrides : &from_cli, profile, &selection->keys);
        if (rc != COG_OK) return rc;
    }
    selection->explicit_profile_model = name && !model && profile->schema_version;
    if (!profile->schema_version && !profile->credential_ref[0]) return COG_ERROR_NOT_FOUND;
    options->endpoint_name = !strcmp(profile->contract, "openrouter.chat-completions")
        ? "openrouter" : profile->contract;
    options->model_id = profile->model;
    options->base_url = profile->base_url;
    options->credential_ref = *profile->credential_ref ? profile->credential_ref : NULL;
    options->allow_unauthenticated = profile->schema_version && options->credential_ref == NULL;
    options->model_modalities = profile->model_modalities;
    if (profile->model_modalities) options->explicit_options |= COG_CLI_OPT_MODEL_MODALITIES;
    else options->explicit_options &= ~(uint32_t)COG_CLI_OPT_MODEL_MODALITIES;
    options->parallel_tool_calls_set = profile->parallel_tool_calls_set;
    options->parallel_tool_calls = profile->parallel_tool_calls;
    if (profile->schema_version) {
        options->model_context_window = profile->context_window_tokens;
        options->model_output_ceiling = profile->max_model_output_tokens;
        options->single_tool_call = profile->tool_calls == COG_SETTINGS_TOOL_CALLS_SINGLE;
        options->parallel_tool_calls = profile->tool_calls == COG_SETTINGS_TOOL_CALLS_PARALLEL;
        options->parallel_tool_calls_set = options->single_tool_call || options->parallel_tool_calls;
        options->model_tools_disabled = !options->parallel_tool_calls_set;
        options->restrict_workspace_tools = true;
        for (size_t i = 0; i < profile->agent_count; ++i) {
            if (*profile->agents[i].tools) {
                rc = cog_settings_visit_array(profile->agents[i].tools, grant_workspace_tool, &options->workspace_tool_grants);
                if (rc != COG_OK) return rc;
            }
        }
        if (*profile->ca_bundle && profile->ca_bundle[0] != '/') {
            rc = expand_path(selection->directory, profile->ca_bundle, profile->ca_bundle);
            if (rc != COG_OK) return rc;
        }
    }
    options->explicit_options |= COG_CLI_OPT_MODEL | COG_CLI_OPT_BASE_URL |
        COG_CLI_OPT_ENDPOINT | COG_CLI_OPT_CREDENTIAL;
    return apply_saved_options(options, profile);
}

cog_result_t cog_cli_load_selection(const char *name, const char *agent,
    cog_cli_options_t *options, cog_cli_saved_selection_t *selection)
{
    return cog_cli_load_overrides(name, agent, NULL, options, selection);
}

cog_result_t cog_cli_load_defaults(cog_cli_options_t *options, cog_cli_saved_selection_t *selection,
    bool select_profile)
{
    cog_result_t rc = settings_directory(NULL, selection->directory);
    if (rc == COG_OK) rc = cog_settings_resolve_defaults(selection->directory, &selection->profile);
    if (rc == COG_ERROR_NOT_FOUND) return COG_OK;
    if (rc != COG_OK) return rc;
    if (select_profile && *selection->profile.profile_name)
        return cog_cli_load_selection(NULL, NULL, options, selection);
    return apply_saved_options(options, &selection->profile);
}

cog_result_t cog_cli_load_child_profile(const char *name, uint64_t generation,
    const cog_cli_configuration_t *parent, const cog_cli_child_profile_t *ceiling,
    const cog_instruction_snapshot_t *inherited, cog_cli_configuration_t **out,
    cog_instruction_snapshot_t **instructions, char *ca, size_t capacity)
{
    cog_cli_options_t options = {0};
    cog_cli_saved_selection_t saved = {0};
    cli_session_selection_t selected = {0};
    const char *patch = strchr(name,'\n');
    cog_result_t rc;
    if (!patch) rc = cog_cli_load_selection(name, NULL, &options, &saved);
    else {
        size_t n = (size_t)(patch-name);
        if (n >= sizeof(selected.preset)) return COG_ERROR_INVALID_ARG;
        if (n) {
            char preset[65];
            memcpy(preset,name,n);
            preset[n]=0;
            rc=cog_cli_load_selection(preset,NULL,&options,&saved);
            if (rc==COG_OK) rc=cli_selection_from_profile(&selected,&saved);
            options=(cog_cli_options_t){0};
        } else {
            const char *base=cli_configuration_selection(parent);
            rc=base ? cli_selection_parse(base,strlen(base),&selected,true) : COG_ERROR_UNSUPPORTED;
        }
        if (rc==COG_OK) rc=cli_selection_parse(patch+1,strlen(patch+1),&selected,false);
        if (rc==COG_OK) rc=cli_selection_load(&selected,&options,&saved);
    }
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
    if (rc == COG_OK && saved.profile.schema_version) {
        char json[SESSION_SELECTION_BYTES];
        selected.revision=1;
        rc=cli_selection_from_profile(&selected,&saved);
        if (rc==COG_OK) rc=cli_selection_json(&selected,json,sizeof(json));
        if (rc==COG_OK) rc=cli_configuration_set_selection(*out,json);
    }
    if (rc == COG_OK && (inherited || saved.profile.system_prompt_file[0] || saved.profile.agent_count))
        rc = cli_runtime_child_snapshot(instructions, inherited, saved.directory,
            &saved.profile, cog_cli_configuration_options(*out), parent, ceiling);
    return rc;
}
