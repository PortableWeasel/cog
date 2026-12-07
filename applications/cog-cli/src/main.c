/** @file main.c @brief Linux CLI host: explicit transport and signal lifecycle. */
#define _GNU_SOURCE
#include "app_internal.h"
#include "settings_command.h"
#include "proposal_command.h"
#include "tool_output_command.h"
#include "project_command.h"
#include "video_command.h"
#include "session_config.h"
#include "terminal_runtime.h"
#include <string.h>
#include "host_output.h"
#include "host_options.h"
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <curl/curl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/signalfd.h>
#include <unistd.h>

/* Installed role ownership remains explicit; only the host waits between slices. */
static cog_result_t host_wait(int signal_fd, uint32_t max_wait_ms)
{
    int wait_ms = max_wait_ms > (uint32_t)INT_MAX ? INT_MAX : (int)max_wait_ms;
    struct pollfd ready = {signal_fd, POLLIN, 0};
    int result = poll(signal_fd < 0 ? NULL : &ready, signal_fd < 0 ? 0U : 1U, wait_ms);
    return result < 0 && errno != EINTR ? COG_ERROR_IO : COG_OK;
}
static cog_result_t run_coordinator(cog_cli_host_options_t *options, int signal_fd,
    const cog_net_config_t *net_config)
{
    char executable[4096];
    if (options->runtime.workers != 0U) {
        ssize_t count = readlink("/proc/self/exe", executable, sizeof(executable) - 1U);
        if (count <= 0 || (size_t)count >= sizeof(executable) - 1U) return COG_ERROR_IO;
        executable[(size_t)count] = '\0'; options->runtime.executable = executable;
    }
    options->runtime.signal_fd = signal_fd; options->runtime.net_config = net_config;
    options->runtime.diagnostic = stderr;
    cog_cli_host_runtime_t *host = NULL;
    cog_result_t primary = cog_cli_host_runtime_new(&host, &options->runtime);
    if (primary == COG_OK) {
        primary = cog_cli_host_runtime_begin(host);
        /* Begin may own a successfully spawned prefix even when a later
           startup operation fails. Keep that owner through bounded drain. */
        if (primary != COG_OK) (void)cog_cli_host_runtime_request_shutdown(host);
        bool done = false;
        while (!done) {
            cog_cli_host_runtime_step_t step = {0};
            cog_result_t rc = cog_cli_host_runtime_step(host, &step);
            if (rc != COG_OK && rc != COG_ERROR_AGAIN) {
                if (primary == COG_OK) primary = rc;
                (void)cog_cli_host_runtime_request_shutdown(host);
            }
            done = step.done;
            if (!done) {
                rc = host_wait(signal_fd, step.max_wait_ms);
                if (rc != COG_OK) {
                    if (primary == COG_OK) primary = rc;
                    (void)cog_cli_host_runtime_request_shutdown(host);
                }
            }
        }
    }
    if (primary != COG_OK) fputs("cog-cli: headless coordinator failed\n", stderr);
    return cog_cli_host_runtime_close(&host, primary);
}
static cog_result_t run_worker(cog_cli_host_options_t *options, int signal_fd,
    const cog_net_config_t *net_config)
{
    options->worker.signal_fd = signal_fd; options->worker.net_config = net_config;
    cog_cli_worker_host_t *host = NULL;
    cog_result_t primary = cog_cli_worker_host_new(&host, &options->worker);
    if (primary == COG_OK) {
        bool done = false;
        while (!done) {
            cog_cli_host_runtime_step_t step = {0};
            cog_result_t rc = cog_cli_worker_host_step(host, &step);
            if (rc != COG_OK && rc != COG_ERROR_AGAIN) {
                if (primary == COG_OK) primary = rc;
                (void)cog_cli_worker_host_request_shutdown(host);
            }
            done = step.done;
            if (!done) {
                rc = host_wait(signal_fd, step.max_wait_ms);
                if (rc != COG_OK) {
                    if (primary == COG_OK) primary = rc;
                    (void)cog_cli_worker_host_request_shutdown(host);
                }
            }
        }
    }
    return cog_cli_worker_host_close(&host, primary);
}
static cog_result_t run_client(cog_cli_host_options_t *options, int signal_fd,
    const cog_net_config_t *net_config)
{
    (void)net_config;
    options->client.signal_fd = signal_fd; options->client.output = stdout;
    options->client.diagnostic = stderr;
    options->client.terminal = isatty(STDOUT_FILENO) == 1;
    cog_cli_host_client_t *host = NULL;
    cog_result_t primary = cog_cli_host_client_new(&host, &options->client);
    if (primary == COG_OK) {
        bool done = false;
        while (!done) {
            cog_cli_host_runtime_step_t step = {0};
            cog_result_t rc = cog_cli_host_client_step(host, &step);
            if (rc != COG_OK && rc != COG_ERROR_AGAIN && primary == COG_OK) primary = rc;
            done = step.done;
            if (!done) {
                rc = host_wait(signal_fd, step.max_wait_ms);
                if (rc != COG_OK) { if (primary == COG_OK) primary = rc; break; }
            }
        }
    }
    return cog_cli_host_client_close(&host, primary);
}
typedef cog_result_t (*host_role_run_fn)(cog_cli_host_options_t *, int, const cog_net_config_t *);
static const host_role_run_fn host_roles[] = {
    NULL, run_coordinator, run_client, run_client, run_worker
};

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "proposal")) return cog_cli_proposal_command(argc - 2, argv + 2);
    if (argc > 1 && !strcmp(argv[1], "video")) return cog_cli_video_command(argc - 2, argv + 2);
    if (argc > 1 && strcmp(argv[1], "tool-output") == 0) return cog_cli_tool_output_command(argc - 2, argv + 2);
    if (argc > 1 && !strcmp(argv[1], "session-config")) return cog_cli_session_config(argc - 2, argv + 2);
    if (argc > 1 && strcmp(argv[1], "config") == 0) return cog_cli_settings_command(argc - 2, argv + 2);
    if (argc > 1 && strcmp(argv[1], "project") == 0) return cog_cli_project_command(argc - 2, argv + 2);
    cog_cli_project_launch_t launch = {0};
    cog_cli_options_t options;
    cog_cli_host_options_t host_options = {0};
    int status = 0, signal_fd = -1;
    bool runtime = false, masked = false;
    cog_cli_app_t *app = NULL;
    cog_net_ctx_t *net = NULL;
    cog_cli_observer_t *observer = NULL;
    cog_cli_configuration_t *candidate = NULL;
    cog_cli_host_output_t output = {0};
    cog_result_t written;
    sigset_t signals, old_mask;
    struct sigaction old_pipe, ignore_pipe = {0};
    ignore_pipe.sa_handler = SIG_IGN;
    (void)sigemptyset(&ignore_pipe.sa_mask);
    if (sigaction(SIGPIPE, &ignore_pipe, &old_pipe) != 0) return 1;
    cog_result_t rc = cog_cli_host_output_open(&output);
    if (rc != COG_OK) { (void)sigaction(SIGPIPE, &old_pipe, NULL); return 1; }
    rc = cog_cli_host_options_open(&host_options, argc, argv, &status);
    if (rc == COG_ERROR_ABORTED) { rc = COG_OK; goto done; }
    if (rc != COG_OK) { status = 2; goto done; }
    output.slots[0].wait_for_reader = host_options.client.json_input;
    bool explicit_selection = host_options.profile || host_options.agent ||
        (host_options.application.explicit_options & COG_CLI_OPT_MODEL);
    rc = cog_cli_project_select(&launch, &host_options);
    if (rc != COG_OK) goto done;
    options = host_options.application;
    cog_cli_saved_selection_t selection = {0};
    cli_session_selection_t stored = {0};
    cli_selection_guard_t guard = {0};
    if (launch.project && options.session_action == COG_CLI_SESSION_RESUME) {
        rc = cog_project_session_prepare(launch.project,options.source_session_id,host_options.folder_id,true,&launch.binding);
        if (rc != COG_OK) goto done;
        int dir = cli_selection_dir(launch.binding.store);
        if (dir < 0) { rc = COG_ERROR_IO; goto done; }
        rc = cli_selection_read(dir,launch.project,options.source_session_id,&stored);
        close(dir);
        if (rc != COG_OK && rc != COG_ERROR_NOT_FOUND) goto done;
        guard = (cli_selection_guard_t){launch.project,&launch.binding,stored};
        host_options.runtime.validate_admission = cli_selection_check_guard;
        host_options.runtime.admission_context = &guard;
        rc = COG_OK;
    }
    if (stored.revision && !explicit_selection) {
        rc = cli_selection_load(&stored,&options,&selection);
        selection.session_revision = stored.revision;
    } else if (host_options.profile || host_options.agent) {
        rc = cog_cli_load_selection(host_options.profile, host_options.agent, &options, &selection);
    } else if (host_options.role == COG_CLI_HOST_STANDALONE ||
        host_options.role == COG_CLI_HOST_HEADLESS) {
        const bool select_profile = options.session_action != COG_CLI_SESSION_LIST &&
            options.session_action != COG_CLI_SESSION_RECOVER && options.backend != COG_CLI_BACKEND_MOCK &&
            !(options.explicit_options & (COG_CLI_OPT_ENDPOINT | COG_CLI_OPT_BASE_URL | COG_CLI_OPT_CREDENTIAL));
        rc = cog_cli_load_defaults(&options, &selection, select_profile);
    }
    if (rc != COG_OK) {
        fputs(rc == COG_ERROR_NOT_FOUND ? "cog-cli: unknown saved profile, model, agent or required reference\n" :
            "cog-cli: could not resolve saved settings\n", stderr);
        goto done;
    }
    if (explicit_selection && stored.revision) {
        if (stored.revision == UINT64_MAX) { rc=COG_ERROR_LIMIT; goto done; }
        selection.session_revision = stored.revision+1;
        selection.replace_session = true;
    }
    if (launch.project) {
        host_options.runtime.project = launch.project;
        host_options.runtime.project_profile = selection.profile.provider_name[0] ?
            selection.profile.profile_name : "";
    }
    rc = cog_cli_project_enter(&launch, &host_options, &options);
    if (rc != COG_OK) goto done;
    bool pinned = selection.agent_file[0] || selection.profile.system_prompt_file[0] ||
        selection.profile.agent_count != 0U;
    bool composed_host = (pinned || options.restrict_workspace_tools) &&
        host_options.role == COG_CLI_HOST_HEADLESS;
    const char *review_mode = getenv("COG_AGENT_PROPOSALS");
    bool executes_agent = host_options.role != COG_CLI_HOST_ATTACH && host_options.role != COG_CLI_HOST_WATCH &&
        options.session_action != COG_CLI_SESSION_LIST && options.session_action != COG_CLI_SESSION_RECOVER;
    if (executes_agent && review_mode && *review_mode && strcmp(review_mode,"0")) {
        if (strcmp(review_mode,"1")) { rc=COG_ERROR_INVALID_ARG; goto done; }
        if (!composed_host || !host_options.runtime.project || host_options.runtime.workers ||
            !selection.profile.schema_version || !selection.directory[0]) {
            fputs("cog-cli: agent proposals require a local headless project with committed settings and controller review\n",stderr);
            rc=COG_ERROR_UNSUPPORTED;
            goto done;
        }
    }
    if (host_options.adopt_legacy && !pinned) { rc = COG_ERROR_INVALID_ARG; goto done; }
    host_options.application = options;
    if (host_options.role == COG_CLI_HOST_HEADLESS) {
        rc = cli_configuration_headless_new(&candidate, &options, 1U);
        if (rc != COG_OK) goto done;
        const cog_cli_options_t *effective = cog_cli_configuration_options(candidate);
        if (effective->store_mode != COG_CLI_STORE_DURABLE) { rc = COG_ERROR_INVALID_ARG; goto done; }
        const char *workspace = effective->workspace_root;
        if (!host_options.runtime.ui_socket) {
            int n = snprintf(host_options.default_ui, sizeof(host_options.default_ui), "%s/.cog.sock", workspace);
            if (n < 0 || (size_t)n >= sizeof(host_options.default_ui)) { rc = COG_ERROR_LIMIT; goto done; }
            host_options.runtime.ui_socket = host_options.default_ui;
        }
        if (host_options.runtime.workers && !host_options.runtime.worker_socket) {
            int n = snprintf(host_options.default_worker, sizeof(host_options.default_worker), "%s/.cog-worker.sock", workspace);
            if (n < 0 || (size_t)n >= sizeof(host_options.default_worker)) { rc = COG_ERROR_LIMIT; goto done; }
            host_options.runtime.worker_socket = host_options.default_worker;
        }
        host_options.runtime.resolve_profile = cog_cli_load_child_profile;
        host_options.runtime.settings_directory = *selection.directory ? selection.directory : NULL;
        if (!composed_host) host_options.runtime.prepared_root = &candidate;
    }
    if (host_options.role != COG_CLI_HOST_STANDALONE && !composed_host) {
        (void)sigemptyset(&signals);
        (void)sigaddset(&signals, SIGINT); (void)sigaddset(&signals, SIGTERM);
        if (sigprocmask(SIG_BLOCK, &signals, &old_mask) != 0) { rc = COG_ERROR_IO; goto done; }
        masked = true;
        signal_fd = signalfd(-1, &signals, SFD_CLOEXEC | SFD_NONBLOCK);
        if (signal_fd < 0) { rc = COG_ERROR_IO; goto done; }
        bool transport = host_options.role == COG_CLI_HOST_HEADLESS || host_options.role == COG_CLI_HOST_WORKER;
        if (transport) {
            if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) { rc = COG_ERROR_NOMEM; goto done; }
            runtime = true;
        }
        const cog_net_config_t template = {.host_runtime_initialized = transport,
            .dependency_memory = COG_NET_DEPENDENCY_MEMORY_DYNAMIC,
            .ca_bundle = selection.profile.ca_bundle[0] ? selection.profile.ca_bundle : NULL,
            .max_request_bytes = 8U * 16U * 1024U * 1024U, .max_connections = 4U};
        size_t role = (size_t)host_options.role;
        if (role >= sizeof(host_roles) / sizeof(host_roles[0]) || host_roles[role] == NULL)
            rc = COG_ERROR_INVALID_ARG;
        else rc = host_roles[role](&host_options, signal_fd, transport ? &template : NULL);
        goto done;
    }
    /* Resolve backend before creating a real transport: explicit/configured
       MOCK remains usable on hosts without the audited resolver profile. */
    if (!candidate) rc = cog_cli_configuration_new(&candidate, &options, 1U);
    if (rc != COG_OK) goto done;
    const cog_cli_options_t *effective = cog_cli_configuration_options(candidate);
    bool execution = effective->session_action != COG_CLI_SESSION_LIST &&
        effective->session_action != COG_CLI_SESSION_RECOVER;
    bool real = effective->backend == COG_CLI_BACKEND_REAL && execution;
    size_t context = cog_cli_configuration_options(candidate)->max_context_bytes;
    if (pinned && (!real || (effective->store_mode != COG_CLI_STORE_DURABLE &&
        (!options.settings_v1 || composed_host)))) {
        rc = COG_ERROR_UNSUPPORTED; goto done;
    }
    if (execution && !composed_host) {
        rc = cog_cli_observer_new(&observer, 4U);
        if (rc != COG_OK) goto done;
    }
    cog_net_config_t config = {0};
    if (real) {
        if (context > SIZE_MAX / 8U) { rc = COG_ERROR_LIMIT; goto done; }
        if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) { rc = COG_ERROR_NOMEM; goto done; }
        runtime = true;
        config = (cog_net_config_t){.host_runtime_initialized = true,
            .dependency_memory = COG_NET_DEPENDENCY_MEMORY_DYNAMIC,
            .max_request_bytes = cli_transport_request_bytes(context), .max_connections = 4U,
            .observer = observer ? cog_cli_observer_capture : NULL, .observer_user = observer,
            .ca_bundle = selection.profile.ca_bundle[0] ? selection.profile.ca_bundle : NULL};
        rc = cog_net_new(&net, &config);
        if (rc != COG_OK) goto done;
        options.net = net;
    }
    (void)sigemptyset(&signals);
    (void)sigaddset(&signals, SIGINT); (void)sigaddset(&signals, SIGTERM);
    if (sigprocmask(SIG_BLOCK, &signals, &old_mask) != 0) { rc = COG_ERROR_IO; goto done; }
    masked = true;
    signal_fd = signalfd(-1, &signals, SFD_CLOEXEC | SFD_NONBLOCK);
    if (signal_fd < 0) { rc = COG_ERROR_IO; goto done; }
    if (effective->session_action == COG_CLI_SESSION_RECOVER) {
        rc = cog_cli_terminal_recover(candidate, signal_fd);
        goto done;
    }
    bool local_children = !composed_host && (host_options.profile || options.restrict_workspace_tools) &&
        real && effective->workspace_root && !effective->model_tools_disabled &&
        effective->store_mode == COG_CLI_STORE_DURABLE &&
        effective->tool_policy != COG_CLI_TOOL_POLICY_DENY &&
        (effective->session_action == COG_CLI_SESSION_NEW ||
         effective->session_action == COG_CLI_SESSION_RESUME) &&
        effective->background_job_timeout_ms == 0U;
    if (pinned || composed_host || local_children || effective->background_job_timeout_ms != 0U) {
        if (composed_host && options.session_action != COG_CLI_SESSION_NEW && options.session_action != COG_CLI_SESSION_RESUME) {
            fputs("cog-cli: saved settings support new headless sessions and --resume\n", stderr);
            rc = COG_ERROR_UNSUPPORTED; goto done;
        }
        if (composed_host) {
            host_options.runtime.root_options = effective;
            host_options.runtime.net_config = &config;
            host_options.runtime.signal_fd = signal_fd;
            host_options.runtime.executable = "/proc/self/exe";
        }
        rc = cog_cli_terminal_run_saved(candidate, &selection, host_options.agent,
            host_options.adopt_legacy, local_children, net, observer, signal_fd,
            composed_host ? &host_options.runtime : NULL);
        goto done;
    }
    cog_cli_configuration_free(candidate); candidate = NULL;
    rc = cog_cli_app_new(&app, &options);
    if (rc != COG_OK) goto done;
    if (observer != NULL) {
        rc = cog_cli_observer_bind(observer, app->obs);
        if (rc != COG_OK) goto done;
        app->observer = observer;
    }
    app->signal_fd = signal_fd; /* Borrowed host descriptor, never global. */
    if (!cog_cli_metadata(app) && app->opts.interactive && app->store != NULL &&
        (fprintf(stderr, "Session: %s\n", cog_session_id(app->session)) < 0 || fflush(stderr) != 0)) {
        rc = COG_ERROR_IO; goto done;
    }
    rc = cog_cli_app_run(app);
done:
    written = cog_cli_host_output_close_stdout(&output);
    if (rc == COG_OK) rc = written;
    cog_cli_configuration_free(candidate);
    cog_cli_app_free(app);
    cog_cli_host_options_close(&host_options);
    cog_project_close(launch.project);
    if (observer != NULL) {
        cog_result_t observed = cog_cli_observer_status(observer);
        if (rc == COG_OK) rc = observed;
    }
    cog_net_free(net);
    cog_cli_observer_free(observer);
    if (runtime) curl_global_cleanup();
    if (signal_fd >= 0) {
        struct signalfd_siginfo info;
        while (read(signal_fd, &info, sizeof(info)) == (ssize_t)sizeof(info)) {}
        (void)close(signal_fd);
    }
    if (rc != COG_OK) {
        (void)fprintf(stderr, "cog-cli: %s\n", cog_cli_result_name(rc)); status = 1;
    }
    rc = cog_cli_host_output_close(&output, rc);
    if (rc != COG_OK) status = 1;
    if (masked) (void)sigprocmask(SIG_SETMASK, &old_mask, NULL);
    (void)sigaction(SIGPIPE, &old_pipe, NULL);
    return status;
}
