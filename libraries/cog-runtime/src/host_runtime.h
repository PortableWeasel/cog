/**
 * @file host_runtime.h
 * @brief Private installed-host coordinator and bounded executor composition.
 *
 * Design N pass1 subset; no bodies are authorized by this declaration. One
 * owner thread drives one stable coordinator, its UI fabric, the orchestrator's
 * separate worker fabric, and bounded local executors. No nested app_run/run,
 * hidden thread, mutable global, second endpoint reader or dynamic registration.
 * Only the existing core/app stop calls are cross-thread/signal-safe; this host
 * consumes signalfd readiness on its owner thread. See HEADLESS_CONTRACTS.
 */
#ifndef COG_CLI_HOST_RUNTIME_H
#define COG_CLI_HOST_RUNTIME_H
#include "legacy_api.h"
#include <cog/orchestrator.h>
#include <cog/runtime.h>
#include <cog/project.h>
#include "child_profile.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct cog_cli_host_runtime cog_cli_host_runtime_t;
enum { CLI_HOST_INSTRUCTION_BYTES = 256U * 1024U };

/** Fixed host reservations; zero selects the documented finite default. These
 * are startup/explicit host inputs, never model arguments or live reload keys.
 * No child profile may increase them or acquire resolver/caller callback power.
 */
/** @remark Draft job-enabled primary host. Resolve the ordinary CLI job
 * limits once at startup into the public runtime config. Validate live
 * primary ownership, V4 store, workspace, command policy and frame bounds.
 * Preserve the embedded launch/lookup identity, guarded checkpoints and
 * idle service contract. A detached host continues to step jobs after UI EOF.
 * Child profiles and remote root handoff cannot carry the live handle.
 */
/* Current branch-scoped requests eligible for reply_to_child. Views are
 * borrowed only through synchronous provider request construction. */
size_t cli_host_waiting_requests(cog_cli_host_runtime_t *host, const cog_cli_app_t *app,
    const char **ids, size_t capacity);

bool cli_host_has_children(cog_cli_host_runtime_t *host, const cog_cli_app_t *app);

typedef struct cog_cli_host_runtime_config {
    /** Optional installed CLI startup configuration. Constructor takes ownership
     * by clearing the caller's slot. Used only for instruction-free roots. */
    cog_cli_configuration_t **prepared_root;
    /** Optional installed host's resolver. Returns an owned provider configuration
     * and trust path at reservation, before STARTED. Borrowed for host lifetime. */
    cog_result_t (*resolve_profile)(const char *name, uint64_t generation,
        const cog_cli_configuration_t *parent, const cog_cli_child_profile_t *ceiling,
        const cog_instruction_snapshot_t *inherited, cog_cli_configuration_t **selected,
        cog_instruction_snapshot_t **instructions, char *ca, size_t capacity);
    const cog_cli_options_t *root_options; /**< Borrowed until new returns;
       NEW/RESUME/FORK execution only, durable store required, socket_path=NULL.
       Resolve J precedence/credentials ONCE before constructing the root app.
       net must be NULL: this host constructs a separate transport per executor.
       LIST/RECOVER remain the existing offline single-process host path. */
    const cog_net_config_t *net_config; /**< Copied constructor template, required
       for REAL: host_runtime_initialized=true and explicit dependency memory
       profile. observer/user must be NULL; each executor owns its observation
       bridge beyond provider/net teardown. No curl global init/cleanup here. */
    cog_runtime_t *runtime_owner; /**< Constructor-only owner for root admission. */
    const cog_cli_configuration_t *resolved_root; /**< Optional constructor-only
       resolved standalone root to clone. Requires a runtime config, no workers
       and no UI socket. Its bound provider stays borrowed through host close. */
    struct cog_cli_observer *resolved_observer; /**< Optional borrowed root observer,
       valid through host close when resolved_root is supplied. */
    bool durable_child_results; /**< Parent can retrieve a bounded page from a saved child reply. */
    bool headless; /**< Explicit embedded host: no UI endpoint or automatic root-view ACK. */
    const cog_runtime_config_t *runtime_config; /**< Borrowed constructor override for resolved root admission; NULL for legacy host. */
    cog_project_t *project; /**< Optional CLI project; borrowed through host close. */
    const cog_instruction_snapshot_t *requested_resume; /**< Constructor-only explicit project preset selection. */
    cog_result_t (*validate_admission)(void *context); /**< CLI resume selection CAS after root guard acquisition. */
    void *admission_context;
    const char *settings_directory; /**< Optional borrowed committed profile catalog, through host close. */
    const char *project_profile; /**< Effective committed name or empty, borrowed through begin. */
    const char *ui_socket; /**< Required unless headless, then must be NULL. Copied local Unix path. One UI endpoint
       belongs to the coordinator core. Never aliases the worker socket. */
    const char *worker_socket; /**< Required iff workers>0; orchestrator-owned. */
    const char *executable; /**< Required iff workers>0; trusted explicit absolute
       installed executable path, copied. No shell, PATH search or model path. */
    size_t workers; /**< 0 disables worker processes; max8, no automatic failover. */
    size_t children; /**< Aggregate admitted child attempts: default4, max16.
       Includes running, draining and retained unacknowledged terminal slots.
       Child delegation depth is ONE; child models cannot delegate recursively. */
    uint64_t child_requests; /**< Optional aggregate request credit. Zero leaves each child bounded by its own limits.
       Reserve worst-case (rounds+1)*(retries+1) BEFORE child admission, checked
       arithmetic; no refund from unknown usage and no fan-out multiplication.
       Credit exhaustion refuses admission before STARTED/spawn, never truncates. */
    cog_cli_child_profile_t child_profile; /**< Immutable child ceiling. Zero
       tool mask disables workspace tools; admitted sibling messaging stays
       available under the same policy. CLI --child-tools explicitly selects
       read/search/edit/command subset; never enables anything parent forbids. */
    size_t ui_clients; /**< Default4, max16; one controller, others read-only. */
    uint32_t controller_reconnect_ms; /**< Default3000,max30000. Disconnected
       controller role lease expires independently of accepted command receipts;
       new client may claim role afterward, never inherit its old command IDs or
       queued answers. Old incarnation may query receipts as read-only only. */
    uint32_t client_receipt_ms; /**< Default30000,max300000. After disconnected/
       nonacknowledging client deadline, retire its logical lease+receipts. IDs
       are server-issued monotonically nonreused; stale lease is refused before
       dedup/admission, so reclamation cannot authorize replay. Active effects
       remain owned independently. New client must resync/fresh explicit input. */
    size_t command_records; /**< Default64, max1024; bounded accepted-command
       receipts. Saturation refuses new commands, not old duplicate lookup. */
    size_t replay_records; /**< Default64, max4096; existing CGR1 bounded ring. */
    size_t projection_bytes; /**< Default8MiB,max16MiB. Constructor proves full
       display≤5*context + tool output + node/row codec overhead, using checked
       arithmetic and actual status/result ceilings, fits this SINGLE frame. */
    size_t replay_bytes; /**< Default16MiB, max64MiB. A full replacement projection
       must fit ONE record and reserved resync/send storage; reject impossible
       combinations at construction, never publish partial view or drop text. */
    uint32_t shutdown_ms; /**< Default3000, finite; does not prove descendants
       stopped after forced worker death. Durable effects remain uncertain. */
    int signal_fd; /**< Borrowed nonblocking signalfd, -1 means none. Never close
       or modify its flags/mask. The host preserves original mask/dispositions. */
    void *diagnostic; /**< Borrowed checked host-output stream; NULL=stderr.
       No credentials/bootstrap/opaque/arguments/output in lifecycle diagnostics. */
} cog_cli_host_runtime_config_t;

/** One cooperative host slice, same monotonic clock as core driving. */
typedef struct cog_cli_host_runtime_step_info {
    bool done; /**< All local apps drained, child borrows returned and native
       owned lifetimes reaped or explicitly lost; NOT proof of success/effect undo. */
    size_t dispatched; /**< Sum of bounded context dispatch, overflow checked. */
    uint64_t next_deadline_ms;
    uint32_t max_wait_ms; /**< Finite minimum across all contexts/readiness;
       zero for retained actionable work. No caller sleep beyond this bound. */
} cog_cli_host_runtime_step_t;

/**
 * @brief Reserve and construct a headless host without launching native children.
 * @param[out] out Owned runtime, NULL on every failure.
 * @param[in] config Inputs copied except documented borrows; one owner thread.
 * @return OK; NULL_PTR; INVALID_ARG conflicting modes/paths/bounds; LIMIT checked
 * reservation arithmetic/identities; NOMEM; UNSUPPORTED profile; J/G/net/app errors.
 * @post Stable coordinator owns its separate control session and every CGA1
 * registry entry. Explicit parent_session_id names the actual executing session;
 * a registry shadow is not remote execution history or a store authority.
 * Root executor retains its actual session/store guard. No fork occurs before
 * successful publication, so failed construction leaves no child to reap.
 * Constructor allocates fixed queues, slots, codecs, projection/resync arenas,
 * immutable command/receipt storage and all scalar identities. Explicit named
 * app/net/provider/IPC constructors remain bounded allocations at admission;
 * service never reallocs a table, grows a registry or duplicates an input string.
 */
cog_result_t cog_cli_host_runtime_new(cog_cli_host_runtime_t **out,
    const cog_cli_host_runtime_config_t *config);

/** @brief Start one drive; launch/service workers only while a published owner
 * exists. No wait/dispatch here. @param[in,out] runtime Constructed inactive host.
 * @return OK; NULL_PTR; INVALID_STATE already started/ended/shutdown/reentrant.
 * A pre-begin shutdown is done without a drive; it never launches workers or
 * admits the stored root prompt merely to make destruction possible. */
/** Explicit constructor helper: attach root's exact initial pinned bytes to
 * unpublished native mirror. No source reread/send. Called before host begin. */
cog_result_t cli_host_prepare_reload(cog_cli_host_runtime_t *runtime,
    const cog_cli_configuration_t *configuration,
    const cog_instruction_snapshot_t *snapshot, uint64_t generation);
cog_result_t cli_host_pin_instructions(cog_cli_host_runtime_t *runtime,
    const cog_instruction_snapshot_t *snapshot);

cog_result_t cog_cli_host_runtime_begin(cog_cli_host_runtime_t *runtime);

/**
 * @brief Advance each eligible context once in retained round-robin order.
 * @param[in,out] runtime Active owner; no call from its callback/dispatch stack.
 * @param[out] info Slice result, unchanged on invalid call.
 * @return OK; AGAIN if no progress; NULL_PTR; INVALID_STATE; first driver failure.
 * A failure freezes admission and requests cancel/drain, but does NOT release
 * the runtime. Continue step until info.done, preserving the first error through
 * later sink/kill/reap/cleanup failures. No wait, sleep or recursive run; each core
 * uses begin/step/end and the same checked clock. Full ordinary message queues
 * do not consume shutdown/receipt/final-update reservations. No stopped slot is
 * restarted because an execution borrow happened to become available again.
 */
cog_result_t cog_cli_host_runtime_step(cog_cli_host_runtime_t *runtime,
    cog_cli_host_runtime_step_t *info);

/** @brief Freeze admission and request all owned app/worker cancellation/drain.
 * @param[in,out] runtime Owner thread, also valid before begin.
 * @return OK; NULL_PTR. Idempotent, never extends any earlier absolute deadline;
 * pending/retained child results and effect ledgers survive shutdown arbitration.
 * Before begin, records done immediately (no work has been admitted/forked).
 * This is not a signal handler API and never waits for an ACK or process exit. */
cog_result_t cog_cli_host_runtime_request_shutdown(cog_cli_host_runtime_t *runtime);

/**
 * @brief Consume a quiescent runtime after all owned work has drained.
 * @param[in,out] runtime Pointer set NULL on consumption; NULL pointee is OK.
 * @param[in] primary Existing failure, preserved ahead of cleanup errors.
 * @return primary or first cleanup failure; NULL_PTR for NULL pointer argument;
 * INVALID_STATE leaves a begun/not-done runtime untouched for continued stepping.
 * A never-begun quiescent runtime may be consumed directly, with or without a
 * prior request_shutdown; do not begin it just to close it.
 * Close returns execution borrows only after app/core/provider/config/tool/guard
 * borrowers drain; all consumed provider handles are detached and disconnected
 * once on every return, then matching secret storage clears. Net callbacks end
 * before bridge destruction. No blocking waitpid, detached child, implicit task
 * replay, consumed-handle retry or whole-runtime leak is a cleanup strategy.
 */
cog_result_t cog_cli_host_runtime_close(cog_cli_host_runtime_t **runtime,
    cog_result_t primary);

/** Attach a complete exact snapshot only to an owned unpublished profile clone;
 * never mutate a profile retained for native duplicate comparison. */
cog_result_t cli_host_attach_instructions(cog_cli_configuration_t *profile,
    const cog_instruction_snapshot_t *snapshot, size_t capacity);

#ifdef __cplusplus
}
#endif
#endif
