#define _POSIX_C_SOURCE 200809L
/** @file terminal_runtime.c @brief Compose a saved standalone session. */
#include "terminal_runtime.h"
#include "session_config.h"
#include "../../../libraries/cog-runtime/src/composition_internal.h"
#include <stdlib.h>
#include <unistd.h>
#include "../../../libraries/cog-runtime/src/runtime_internal.h"
#include <cog/chat_completions.h>
#include <cog/openrouter.h>
#include <cog/proposal.h>
#include <cog/runtime_instructions.h>
#include <cog/workspace.h>
#include <string.h>
#include <errno.h>
#include <poll.h>
#include <limits.h>
#include <sys/stat.h>

enum { INSTRUCTION_BYTES = CLI_HOST_INSTRUCTION_BYTES, CONTEXT_SLOTS = 16U };

static cog_runtime_limits_t terminal_limits(const cog_cli_options_t *options)
{
    const size_t context = options->max_context_bytes;
    return (cog_runtime_limits_t){.max_input_bytes = context, .max_queued_inputs = CLI_INPUTS,
        .max_view_bytes = context * 16U, .max_context_bytes = context,
        .max_tool_output_bytes = options->max_tool_output_bytes, .max_instruction_bytes = INSTRUCTION_BYTES,
        .max_events = 64U, .max_dispatch_per_step = 1U,
        .max_output_tokens = options->max_output_tokens, .max_tool_rounds = options->max_tool_rounds,
        .max_turn_ms = options->max_turn_ms, .max_tool_ms = options->max_tool_ms,
        .max_retries = options->max_retries, .max_retry_elapsed_ms = options->max_retry_elapsed_ms};
}

cog_result_t cog_cli_terminal_recover(const cog_cli_configuration_t *startup, int signal_fd)
{
    const cog_cli_options_t *options = cog_cli_configuration_options(startup);
    const size_t context = options->max_context_bytes;
    if (context > (SIZE_MAX - 16U * INSTRUCTION_BYTES) / 32U) return COG_ERROR_LIMIT;
    const cog_runtime_config_t config = {.mode = COG_RUNTIME_RECOVER,
        .session_id = options->source_session_id, .previous_processes_fenced = options->previous_processes_fenced,
        .session = {.max_payload_bytes = context * 4U, .max_contexts = CONTEXT_SLOTS,
            .max_context_bindings = 2U * CONTEXT_SLOTS, .max_context_bytes = CONTEXT_SLOTS * INSTRUCTION_BYTES,
            .max_turn_events = CLI_NODES, .max_tool_jobs = 64U, .max_tool_job_output_bytes = 65536U},
        .store = {.base_dir = options->store_dir, .require_owner = true,
            .max_record_bytes = context * 16U + 2U * CONTEXT_SLOTS * INSTRUCTION_BYTES},
        .limits = terminal_limits(options)};
    cog_cli_configuration_t *resolved = NULL;
    cog_result_t rc = cog_cli_configuration_clone_new(&resolved, startup, NULL);
    if (rc != COG_OK) return rc;
    const cog_cli_execution_admission_t admission = {.kind = COG_CLI_EXECUTION_ROOT, .configuration = resolved};
    cog_runtime_t *runtime = NULL;
    rc = cli_runtime_new_admitted(&runtime, &config, &admission);
    if (rc == COG_OK) rc = cog_cli_terminal_recovery_dialog(runtime, options->interactive, signal_fd);
    return cog_runtime_close(&runtime, rc);
}

static const char *workspace_scope(const char *root, const char *directory)
{
    size_t length = strlen(root);
    if (strcmp(root, directory) == 0) return "";
    if (length == 1U && directory[0] == '/') return directory + 1U;
    if (strncmp(root, directory, length) == 0 && directory[length] == '/')
        return directory + length + 1U;
    return NULL;
}

static cog_result_t saved_session(cog_runtime_config_t *config, char *path, size_t capacity)
{
    cog_store_t *store = NULL;
    cog_session_t *session = NULL;
    cog_store_load_report_t report;
    cog_result_t rc = cog_store_new(&store, &config->store);
    if (rc == COG_OK)
        rc = cog_store_load_ex(store, config->session_id, COG_STORE_LOAD_INSPECT, &session, &report);
    cog_session_snapshot_t snapshot;
    if (rc == COG_OK) rc = cog_session_snapshot_view(session, &snapshot);
    if (rc == COG_OK && (snapshot.turn_event_count || snapshot.turn_branch_id || snapshot.turn_request_node_id))
        config->session.max_turn_events = CLI_NODES;
    if (rc == COG_OK) {
        const char *directory = cog_session_working_directory(session);
        if (directory == NULL) directory = ".";
        size_t bytes = strlen(directory) + 1U;
        if (bytes > capacity) rc = COG_ERROR_LIMIT;
        else memcpy(path, directory, bytes);
    }
    cog_session_free(session);
    cog_store_free(store);
    return rc;
}

/* Runtime provider endpoints are borrowed through runtime close, including
 * generations pinned by children. Keep each accepted endpoint with its net. */
struct session_endpoint {
    struct session_endpoint *next;
    cog_net_ctx_t *net;
    cog_cli_configuration_t *configuration;
    cog_endpoint_t endpoint;
    char provider[COG_SETTINGS_NAME_CAPACITY];
};
struct session_editor {
    cog_runtime_t *runtime;
    const cog_cli_options_t *startup;
    const cog_provider_limits_t *provider_limits;
    const cog_net_config_t *network;
    const cog_instruction_source_limits_t *reader_limits;
    cog_prompt_tool_policy_t policy;
    struct session_endpoint *endpoints;
    cli_session_selection_t selection;
    int dir, listener, peer;
};
static void release_endpoint(struct session_endpoint *e)
{
    cog_cli_configuration_free(e->configuration);
    cog_net_free(e->net);
    free(e);
}

static cog_result_t apply_selection(void *context, const cli_session_selection_t *next)
{
    struct session_editor *editor = context;
    cog_runtime_t *r = editor->runtime;
    cog_cli_saved_selection_t saved = {0};
    cog_cli_options_t options = {0};
    cog_result_t rc = cli_selection_load(next,&options,&saved);
    if (rc != COG_OK) return rc;
    options.backend = COG_CLI_BACKEND_REAL;
    options.store_mode = COG_CLI_STORE_DURABLE;
    options.store_dir = editor->startup->store_dir;
    options.workspace_root = editor->startup->workspace_root;
    options.tool_policy = editor->startup->tool_policy;
    options.explicit_options |= COG_CLI_OPT_BACKEND | COG_CLI_OPT_STORE_MODE |
        COG_CLI_OPT_STORE_DIR | COG_CLI_OPT_WORKSPACE | COG_CLI_OPT_POLICY;
    struct session_endpoint *e = calloc(1,sizeof(*e));
    if (!e) return COG_ERROR_NOMEM;
    cog_net_config_t network = *editor->network;
    network.ca_bundle = saved.profile.ca_bundle[0] ? saved.profile.ca_bundle : NULL;
    rc = cog_net_new(&e->net,&network);
    options.net = e->net;
    if (rc == COG_OK) rc = cog_cli_configuration_new(&e->configuration,&options,r->app->configuration_generation+1U);
    if (rc == COG_OK) rc = cog_cli_configuration_bind(e->configuration,&cog_openrouter_provider_vtable,NULL,NULL,editor->provider_limits);
    cog_instruction_snapshot_t *snapshot = NULL;
    char json[SESSION_SELECTION_BYTES];
    if (rc == COG_OK) rc = cli_selection_json(next,json,sizeof(json));
    if (rc == COG_OK) {
        strcpy(e->provider,saved.profile.provider_name);
        e->endpoint = *cog_cli_configuration_endpoint(e->configuration);
        e->endpoint.name = e->provider;
        cog_runtime_provider_config_t provider = r->config.provider;
        provider.endpoint = &e->endpoint;
        provider.model_id = options.model_id;
        provider.prompt_template = e->endpoint.vtable == &cog_chat_completions_provider_vtable ?
            &cog_chat_completions_prompt_template : &cog_openrouter_prompt_template;
        const cog_runtime_settings_sources_t sources = {.directory = saved.directory,
            .system_prompt_file = saved.profile.system_prompt_file[0] ? saved.profile.system_prompt_file : NULL,
            .catalog_generation = r->snapshot_high_water+1U,
            .reader_limits = *editor->reader_limits, .workspace_reader = r->config.sources,
            .profile_agents = saved.profile.agents,.profile_agent_count = saved.profile.agent_count};
        cog_prompt_tool_binding_t bindings[16];
        size_t count = r->config.tools.binding_count;
        if (count > sizeof(bindings)/sizeof(bindings[0])) { release_endpoint(e); return COG_ERROR_LIMIT; }
        for (size_t i=0; i<count; ++i) {
            bindings[i] = r->bindings[i];
            bool allowed = !options.model_tools_disabled;
            uint32_t proposal = cli_proposal_grant(bindings[i].descriptor->name);
            if (proposal) allowed = allowed && (options.workspace_tool_grants & proposal);
            for (size_t j=0; j<cog_workspace_tools.count; ++j)
                if (bindings[i].descriptor == &cog_workspace_tools.tools[j])
                    allowed = allowed && (options.workspace_tool_grants & (1U<<j));
            if (bindings[i].descriptor == &cog_workspace_start_background_tool ||
                bindings[i].descriptor == &cog_runtime_background_status_tool)
                allowed = allowed && (options.workspace_tool_grants & COG_CLI_CHILD_COMMAND);
            bindings[i].policy = allowed ? editor->policy : COG_PROMPT_TOOL_DENY;
        }
        const cog_cli_options_t *effective = cog_cli_configuration_options(e->configuration);
        cog_runtime_limits_t selected_limits = r->config.limits;
        selected_limits.max_context_bytes = effective->max_context_bytes < editor->startup->max_context_bytes ?
            effective->max_context_bytes : editor->startup->max_context_bytes;
        selected_limits.max_output_tokens = effective->max_output_tokens;
        selected_limits.max_tool_rounds = effective->max_tool_rounds;
        selected_limits.max_tool_output_bytes = effective->max_tool_output_bytes < editor->startup->max_tool_output_bytes ?
            effective->max_tool_output_bytes : editor->startup->max_tool_output_bytes;
        selected_limits.max_tool_ms = effective->max_tool_ms;
        selected_limits.max_turn_ms = effective->max_turn_ms;
        selected_limits.max_retries = effective->max_retries;
        selected_limits.max_retry_elapsed_ms = effective->max_retry_elapsed_ms;
        const cog_instruction_selection_t selection = {.snapshot_id = r->snapshot_high_water+1U,
            .workspace_root_id = r->config.workspace_root_id,.scope = r->config.tool_scope_base ? r->config.tool_scope_base : "",
            .provider_connection=e->endpoint.name,.model_id=options.model_id,
            .template_id=provider.prompt_template->id,.template_revision=provider.prompt_template->revision,
            .max_context_bytes=selected_limits.max_context_bytes,.max_output_tokens=selected_limits.max_output_tokens,
            .max_tool_rounds=selected_limits.max_tool_rounds,.bindings=bindings,.binding_count=count};
        rc = cog_runtime_settings_snapshot_new(&snapshot,&sources,&r->config.instruction_limits,&selection);
        if (rc == COG_OK) rc = cli_selection_stage(editor->dir,next,snapshot,false);
        if (rc == COG_OK) rc = cli_runtime_operator_selection(r,&provider,snapshot,&selected_limits);
    }
    cog_instruction_snapshot_free(snapshot);
    if (rc == COG_OK) {
        rc = cli_configuration_set_selection(r->host->future_mirror ? r->host->future_mirror :
            r->host->current_mirror,json);
    }
    if (rc == COG_OK || r->future.endpoint == &e->endpoint || r->config.provider.endpoint == &e->endpoint) {
        e->next = editor->endpoints;
        editor->endpoints = e;
    } else release_endpoint(e);
    return rc;
}

static cog_result_t drive_socket_runtime(cog_runtime_t *runtime, int signal_fd, struct session_editor *editor)
{
    cog_result_t primary = cog_runtime_begin(runtime);
    if (primary != COG_OK) (void)cog_runtime_shutdown(runtime);
    while (runtime->begun) {
        if (editor->listener >= 0) cli_selection_serve(editor->dir,editor->listener,&editor->peer,
            runtime->host->runtime_incarnation,&editor->selection,apply_selection,editor);
        cog_runtime_step_t step = {0};
        cog_result_t rc = cog_runtime_step(runtime, &step);
        if (rc != COG_OK && rc != COG_ERROR_AGAIN) {
            if (primary == COG_OK) primary = rc;
            (void)cog_runtime_shutdown(runtime);
        }
        if (step.done) break;
        struct pollfd ready[] = {{signal_fd, POLLIN, 0},{editor->peer < 0 ? editor->listener : editor->peer, POLLIN, 0}};
        int timeout = step.max_wait_ms > INT_MAX ? INT_MAX : (int)step.max_wait_ms;
        if (poll(ready, 2U, timeout) < 0 && errno != EINTR) {
            if (primary == COG_OK) primary = COG_ERROR_IO;
            (void)cog_runtime_shutdown(runtime);
        }
    }
    return primary;
}

cog_result_t cog_cli_terminal_run_saved(const cog_cli_configuration_t *startup,
    const cog_cli_saved_selection_t *saved, const char *agent, bool adopt_legacy,
    bool local_children, cog_net_ctx_t *net, cog_cli_observer_t *observer, int signal_fd,
    const cog_cli_host_runtime_config_t *host)
{
    const cog_cli_options_t *options = cog_cli_configuration_options(startup);
    const size_t context = options->max_context_bytes;
    const bool editable = host && host->project && saved->profile.schema_version;
    const bool pinned = (editable && (options->session_action == COG_CLI_SESSION_NEW || saved->session_revision)) || saved->agent_file[0] || saved->profile.system_prompt_file[0] ||
        saved->profile.agent_count != 0U;
    const char *legacy_agent = saved->agent_file[0] ? agent : NULL;
    const bool durable = options->store_mode == COG_CLI_STORE_DURABLE;
    const bool jobs = options->background_job_timeout_ms != 0U;
    if (context > (SIZE_MAX - INSTRUCTION_BYTES) / 32U) return COG_ERROR_LIMIT;
    if (adopt_legacy && !options->previous_processes_fenced) return COG_ERROR_DENIED;

    struct session_editor editor = {.dir=-1,.listener=-1,.peer=-1};
    cog_cli_configuration_t *configuration = NULL;
    cog_instruction_snapshot_t *snapshot = NULL;
    cog_runtime_t *runtime = NULL;
    cog_endpoint_t endpoint = {0};
    cog_model_t model;
    cog_model_table_t models;
    const cog_provider_limits_t provider_limits = {
        .request_bytes = cli_provider_request_bytes(context), .parser_bytes = context * 16U,
        .writer_bytes = context * 8U, .max_json_depth = 64U, .max_frame_bytes = context,
        .retained_delta_bytes = context + 65536U, .retained_delta_count = 16U,
        .max_text_bytes = context, .max_tool_calls = CLI_CALLS, .max_tool_id_bytes = CLI_ID_BYTES,
        .max_tool_name_bytes = CLI_ID_BYTES, .max_tool_arguments_bytes = CLI_ARGUMENT_BYTES,
        .max_opaque_bytes = context};
    const bool fresh = options->session_action == COG_CLI_SESSION_NEW;
    cog_runtime_config_t config = {
        .mode = fresh ? COG_RUNTIME_NEW : COG_RUNTIME_RESUME,
        .instruction_mode = adopt_legacy ? COG_RUNTIME_INSTRUCTIONS_ADOPT_LEGACY :
            pinned ? COG_RUNTIME_INSTRUCTIONS_PINNED : COG_RUNTIME_INSTRUCTIONS_DISABLED,
        .session_id = fresh ? options->session_id : options->source_session_id,
        .previous_processes_fenced = options->previous_processes_fenced,
        .session = {.max_payload_bytes = context * 4U, .max_contexts = pinned ? CONTEXT_SLOTS : 0U,
            .max_context_bindings = pinned ? 2U * CONTEXT_SLOTS : 0U,
            .max_context_bytes = pinned ? CONTEXT_SLOTS * INSTRUCTION_BYTES : 0U,
            .max_turn_events = host ? CLI_NODES : 0U,
            .max_tool_jobs = jobs ? options->max_tool_jobs : 0U,
            .max_tool_job_output_bytes = jobs ? options->max_tool_job_output_bytes : 0U,
            .working_directory = options->working_directory},
        .store = {.base_dir = options->store_dir, .require_owner = durable,
            .backend = durable ? NULL : &cog_store_null_backend,
            .required_capabilities = pinned && durable ? COG_STORE_CAP_CONTEXT_V3 : 0U,
            .max_record_bytes = context * 16U + CONTEXT_SLOTS * INSTRUCTION_BYTES},
        .limits = terminal_limits(options),
        .instruction_limits = {64U, 32U, 4096U, 65536U, 8192U, 131072U, 128U, 16U, 16U, 16U},
        .provider = {.endpoint = &endpoint, .model_id = options->model_id,
            .compiler_limits = {CLI_NODES + 1U, 128U, 16U, 64U, context,
                context * 8U + INSTRUCTION_BYTES, context + INSTRUCTION_BYTES}},
        .workspace_root_id = pinned ? "workspace" : NULL,
        .background_job_timeout_ms = options->background_job_timeout_ms
    };
    const cog_instruction_source_limits_t reader_limits = {1U, 4096U, 65536U, 131072U, 64U, 32U, 64U, 8192U};
    char root[4096], directory[4096], owner_directory[4096];
    const cog_instruction_source_root_t workspace = {config.workspace_root_id, root};
    const cog_instruction_source_config_t reader = {&workspace, 1U, reader_limits};
    cog_prompt_tool_binding_t bindings[16];
    cog_proposal_scope_t proposal_scope = {0};
    cog_runtime_scope_binding_t scopes[5];
    cog_result_t rc = COG_OK;
    const cog_prompt_tool_policy_t policy = options->tool_policy == COG_CLI_TOOL_POLICY_ALLOW ?
        COG_PROMPT_TOOL_ALLOW : options->tool_policy == COG_CLI_TOOL_POLICY_ASK ?
        COG_PROMPT_TOOL_ASK : COG_PROMPT_TOOL_DENY;
    if (!fresh && durable) {
        rc = saved_session(&config, owner_directory, sizeof(owner_directory));
        if (rc != COG_OK) goto done;
    }
    if (options->workspace_root) {
        rc = cog_workspace_resolve_directory(options->workspace_root, ".", root, sizeof(root));
        if (rc != COG_OK) goto done;
        const char *selected = options->working_directory ? options->working_directory : ".";
        if (adopt_legacy || (host && !fresh)) selected = owner_directory;
        rc = cog_workspace_resolve_directory(root, selected, directory, sizeof(directory));
        if (rc != COG_OK) goto done;
        if (fresh) config.session.working_directory = directory;
        if (pinned) {
            config.tool_scope_base = workspace_scope(root, directory);
            if (!config.tool_scope_base) { rc = COG_ERROR_DENIED; goto done; }
            config.sources = &reader;
        }
    }
    if (options->workspace_root && durable) {
        config.tools.table = &cog_workspace_tools;
        config.tools.bindings = bindings;
        if (cog_workspace_tools.count > sizeof(scopes) / sizeof(scopes[0]) - 1U) {
            rc = COG_ERROR_LIMIT; goto done;
        }
        config.tools.binding_count = cog_workspace_tools.count;
        for (size_t i = 0; i < config.tools.binding_count; ++i) {
            const cog_tool_t *tool = &cog_workspace_tools.tools[i];
            const bool file = i == 0U || i == 2U;
            const bool granted = !options->model_tools_disabled &&
                (!options->restrict_workspace_tools || (options->workspace_tool_grants & (1U << i)));
            bindings[i] = (cog_prompt_tool_binding_t){tool, granted ? policy : COG_PROMPT_TOOL_DENY};
            scopes[i] = (cog_runtime_scope_binding_t){tool, i == 3U ? "cwd" : "path", file ? NULL : "", file};
        }
        if (pinned) {
            config.scopes = scopes;
            config.scope_count = cog_workspace_tools.count;
        }
        if (local_children)
            bindings[config.tools.binding_count++] = (cog_prompt_tool_binding_t){
                &cog_runtime_delegation_tools.tools[0], policy};
        if (jobs) {
            const bool command_granted = !options->model_tools_disabled &&
                (!options->restrict_workspace_tools || (options->workspace_tool_grants & COG_CLI_CHILD_COMMAND));
            const cog_prompt_tool_policy_t jobs_policy = command_granted ? policy : COG_PROMPT_TOOL_DENY;
            bindings[config.tools.binding_count++] = (cog_prompt_tool_binding_t){&cog_workspace_start_background_tool, jobs_policy};
            bindings[config.tools.binding_count++] = (cog_prompt_tool_binding_t){&cog_runtime_background_status_tool, jobs_policy};
            config.scopes = scopes;
            scopes[config.scope_count++] = (cog_runtime_scope_binding_t){&cog_workspace_start_background_tool, "cwd", "", false};
        }
    }
    cog_runtime_workers_t workers = {0};
    if (host) {
        config.tools.bindings = bindings;
        if (cog_runtime_delegation_tools.count > sizeof(bindings) / sizeof(bindings[0]) - config.tools.binding_count) return COG_ERROR_LIMIT;
        for (size_t i = 0; i < cog_runtime_delegation_tools.count; ++i)
            bindings[config.tools.binding_count++] = (cog_prompt_tool_binding_t){&cog_runtime_delegation_tools.tools[i],
                options->model_tools_disabled ? COG_PROMPT_TOOL_DENY : policy};
        if (host->workers) {
            workers = (cog_runtime_workers_t){.executable = host->executable, .socket_path = host->worker_socket,
                .workspace_root = options->workspace_root, .net_config = host->net_config,
                .workers = host->workers, .children = host->children ? host->children : 4U,
                .request_budget = host->child_requests,
                .tool_mask = host->child_profile.tools, .shutdown_ms = 3000U,
                .frame_bytes = 8U * 1024U * 1024U + 512U, .instruction_bytes = pinned ? INSTRUCTION_BYTES : 0U};
            config.workers = &workers;
            config.session.max_payload_bytes = context * 16U;
        }
    }
    if (pinned && durable && options->workspace_root && (editable || !options->model_tools_disabled)) {
        config.tools.bindings = bindings;
        bindings[config.tools.binding_count++] = (cog_prompt_tool_binding_t){&cog_runtime_activate_skill_tool, policy};
        bindings[config.tools.binding_count++] = (cog_prompt_tool_binding_t){&cog_runtime_read_skill_resource_tool, policy};
    }
    const char *review_mode = getenv("COG_AGENT_PROPOSALS");
    if (review_mode && !strcmp(review_mode,"1")) {
        if (!editable || !pinned || !durable || !options->workspace_root || !config.session_id ||
            !directory[0] || !saved->directory[0] || host->workers) { rc=COG_ERROR_UNSUPPORTED; goto done; }
        proposal_scope = (cog_proposal_scope_t){.settings_directory=saved->directory,
            .workspace=directory,.session_id=config.session_id};
        cog_project_info_t info;
        const char *scratch = getenv("COG_AGENT_SHELL_SCRATCH");
        rc = !scratch || !*scratch ? COG_ERROR_DENIED : cog_project_info(host->project,&info);
        const char *gui_settings = getenv("COG_GUI_SETTINGS_DIR");
        if (rc == COG_OK && gui_settings && *gui_settings) {
            struct stat review_dir, selected_dir;
            if (stat(gui_settings,&review_dir) || stat(saved->directory,&selected_dir) ||
                review_dir.st_dev != selected_dir.st_dev || review_dir.st_ino != selected_dir.st_ino)
                rc = COG_ERROR_DENIED;
        }
        if (rc == COG_OK) rc = cli_proposal_check_scope(&proposal_scope,root,directory,
            options->store_dir,scratch,info.path);
        if (rc != COG_OK) {
            fputs("cog-cli: agent proposals require disjoint workspace, settings, project state and private shell scratch directories\n",stderr);
            goto done;
        }
        config.proposal_scope = &proposal_scope;
        for (size_t i=0; i<cog_runtime_proposal_tools.count; ++i) {
            const cog_tool_t *tool = &cog_runtime_proposal_tools.tools[i];
            bool granted = !options->model_tools_disabled && (options->workspace_tool_grants & cli_proposal_grant(tool->name));
            bindings[config.tools.binding_count++] = (cog_prompt_tool_binding_t){tool,granted ? policy : COG_PROMPT_TOOL_DENY};
        }
    }
    rc = cog_cli_configuration_clone_new(&configuration, startup, net);
    if (rc == COG_OK)
        rc = cog_cli_configuration_bind(configuration, &cog_openrouter_provider_vtable, NULL, NULL, &provider_limits);
    if (rc != COG_OK) goto done;
    endpoint = *cog_cli_configuration_endpoint(configuration);
    if (*saved->profile.provider_name) endpoint.name = saved->profile.provider_name;
    if (host && !options->model_tools_disabled) {
        model = endpoint.models->models[0];
        model.capabilities |= COG_MODEL_CAPABILITY_TOOLS; /* The coordinator supplies delegation. */
        models = (cog_model_table_t){&model, 1U};
        endpoint.models = &models;
    }
    config.provider.prompt_template = endpoint.vtable == &cog_chat_completions_provider_vtable ?
        &cog_chat_completions_prompt_template : &cog_openrouter_prompt_template;
    if (pinned && (fresh || adopt_legacy || saved->replace_session)) {
        const cog_runtime_settings_sources_t sources = {.directory = saved->directory,
            .system_prompt_file = saved->profile.system_prompt_file[0] ? saved->profile.system_prompt_file : NULL,
            .agent_file = legacy_agent ? saved->agent_file : NULL, .catalog_generation = 1U,
            .reader_limits = reader_limits, .workspace_reader = config.sources,
            .profile_agents = saved->profile.agents, .profile_agent_count = saved->profile.agent_count};
        const cog_instruction_selection_t selection = {.snapshot_id = 1U,
            .workspace_root_id = config.workspace_root_id,
            .scope = config.tool_scope_base ? config.tool_scope_base : "", .agent_name = legacy_agent,
            .provider_connection = endpoint.name, .model_id = options->model_id,
            .template_id = config.provider.prompt_template->id,
            .template_revision = config.provider.prompt_template->revision,
            .max_context_bytes = context, .max_output_tokens = options->max_output_tokens,
            .max_tool_rounds = options->max_tool_rounds,
            .bindings = config.tools.bindings, .binding_count = config.tools.binding_count};
        rc = cog_runtime_settings_snapshot_new(&snapshot, &sources, &config.instruction_limits, &selection);
        if (rc != COG_OK) {
            if (host) fputs("cog-cli: could not prepare saved instructions for headless session\n", stderr);
            goto done;
        }
        if (fresh || adopt_legacy) config.instructions = snapshot;
    }
    /* Snapshots carry selected agent grants. The immutable host registry
     * describes the local operator ceiling used when restoring prior contexts. */
    if (editable && pinned)
        for (size_t i=0; i<config.tools.binding_count; ++i) bindings[i].policy = policy;
    const cog_net_config_t child_net = {.host_runtime_initialized = true,
        .dependency_memory = COG_NET_DEPENDENCY_MEMORY_DYNAMIC,
        .max_request_bytes = cli_transport_request_bytes(context), .max_connections = 4U,
        .ca_bundle = saved->profile.ca_bundle[0] ? saved->profile.ca_bundle : NULL};
    const cog_cli_execution_admission_t admission = {
        .kind = COG_CLI_EXECUTION_ROOT, .configuration = configuration, .observer = observer,
        .local_child_net = local_children ? &child_net : NULL};
    if (host) {
        cog_cli_host_runtime_config_t installed = *host;
        if (editable && !fresh && !saved->replace_session && saved->session_revision) {
            rc=cli_selection_deferred(host->project,options->store_dir,saved->session_revision,&config,&snapshot);
            if (rc!=COG_OK) goto done;
        }
        installed.requested_resume = !fresh && !adopt_legacy ? snapshot : NULL;
        rc = cli_runtime_new_saved(&runtime, &config, NULL, saved->explicit_profile_model, &installed);
        if (rc != COG_OK) fputs("cog-cli: could not open pinned headless session or initialize workers\n", stderr);
    } else {
        rc = cli_runtime_new_saved(&runtime, &config, &admission, saved->explicit_profile_model, NULL);
        configuration = NULL; /* Admission consumes the configuration on success and failure. */
    }
    if (rc == COG_ERROR_UNSUPPORTED && pinned && !fresh)
        fputs("cog-cli: resume with a compatible profile on the saved provider and prompt template, or start a new session\n", stderr);
    if (rc == COG_OK && pinned && !fresh && !adopt_legacy) {
        cog_instruction_manifest_t manifest;
        rc = cog_instruction_snapshot_view(runtime->instructions, &manifest);
        if (rc == COG_OK && ((legacy_agent == NULL) != (manifest.agent_name == NULL) ||
            (legacy_agent && strcmp(legacy_agent, manifest.agent_name) != 0))) rc = COG_ERROR_UNSUPPORTED;
        if (rc == COG_OK && agent && !legacy_agent) {
            char identity[sizeof("settings-agent.") + COG_SETTINGS_NAME_CAPACITY];
            int bytes = snprintf(identity, sizeof(identity), "settings-agent.%s", agent);
            bool found = false;
            if (bytes > 0 && (size_t)bytes < sizeof(identity))
                for (size_t i = 0; i < manifest.source_count; ++i)
                    found |= strcmp(manifest.sources[i].root_id, identity) == 0;
            if (!found) rc = COG_ERROR_UNSUPPORTED;
        }
        if (rc == COG_OK && options->workspace_root) {
            const char *working = cog_session_working_directory(runtime->app->session);
            rc = cog_workspace_resolve_directory(root, working ? working : ".", directory, sizeof(directory));
            if (rc == COG_OK) {
                const char *scope = workspace_scope(root, directory);
                if (scope == NULL) rc = COG_ERROR_DENIED;
                else runtime->config.tool_scope_base = scope;
            }
        }
    }
    if (rc == COG_OK && host) {
        runtime->app->opts.prompt = options->prompt;
        runtime->app->opts.queue_text = options->queue_text;
        if (saved->profile.schema_version) {
            char json[SESSION_SELECTION_BYTES];
            editor.selection.revision = saved->session_revision ? saved->session_revision : 1U;
            rc=cli_selection_from_profile(&editor.selection,saved);
            if (rc==COG_OK) rc=cli_selection_json(&editor.selection,json,sizeof(json));
            if (rc==COG_OK) rc=cli_configuration_set_selection(runtime->host->current_mirror,json);
        }
        if (rc == COG_OK && editable && pinned) {
            editor.runtime=runtime;
            editor.startup=options;
            editor.provider_limits=&provider_limits;
            editor.network=host->net_config;
            editor.reader_limits=&reader_limits;
            editor.policy=policy;
            if (rc == COG_OK && (editor.dir=cli_selection_dir(options->store_dir)) < 0) rc = COG_ERROR_IO;
            if (rc == COG_OK && runtime->resume_snapshot)
                rc=cli_selection_stage(editor.dir,&editor.selection,runtime->resume_snapshot,true);
            if (rc == COG_OK) rc = cli_selection_save(editor.dir,&editor.selection);
            if (rc == COG_OK) rc = cli_selection_listen(editor.dir,&editor.listener);
        }
        if (rc == COG_OK) rc = drive_socket_runtime(runtime, signal_fd,&editor);
    } else if (rc == COG_OK)
        rc = cog_cli_terminal_drive(runtime, options->interactive, options->show_usage, signal_fd);
done:
    if (editor.listener >= 0) { unlinkat(editor.dir,"selection.sock",0); close(editor.listener); }
    if (editor.peer >= 0) close(editor.peer);
    if (editor.dir >= 0) close(editor.dir);
    rc = cog_runtime_close(&runtime, rc);
    while (editor.endpoints) {
        struct session_endpoint *e=editor.endpoints;
        editor.endpoints=e->next;
        release_endpoint(e);
    }
    cog_instruction_snapshot_free(snapshot);
    cog_cli_configuration_free(configuration);
    return rc;
}
