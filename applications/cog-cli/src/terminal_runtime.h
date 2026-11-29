/** @file terminal_runtime.h @brief Installed standalone runtime adapter. */
#ifndef COG_CLI_TERMINAL_RUNTIME_H
#define COG_CLI_TERMINAL_RUNTIME_H
#include "configuration.h"
#include "host_runtime.h"
#include "observation.h"
#include "settings_command.h"

/** Drive and drain a standalone runtime using a named saved selection.
 * Optional coordinator settings select the socket-driven headless host.
 * Startup, selection, net and observer are borrowed through this call.
 * The caller has initialized the transport and installed the signal source.
 */
cog_result_t cog_cli_terminal_run_saved(const cog_cli_configuration_t *startup,
    const cog_cli_saved_selection_t *selection, const char *agent, bool adopt_legacy,
    bool local_children, cog_net_ctx_t *net, cog_cli_observer_t *observer, int signal_fd,
    const cog_cli_host_runtime_config_t *host);

/** Attach terminal presentation and drive a locally owned runtime to drain. */
cog_result_t cog_cli_terminal_drive(cog_runtime_t *runtime, bool interactive,
    bool usage, int signal_fd);
/** Run a guarded offline recovery through the runtime's recovery entry point. */
cog_result_t cog_cli_terminal_recover(const cog_cli_configuration_t *startup, int signal_fd);
cog_result_t cog_cli_terminal_recovery_dialog(cog_runtime_t *runtime, bool interactive,
    int signal_fd);
#endif
