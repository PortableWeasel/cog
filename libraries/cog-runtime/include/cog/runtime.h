/** @file runtime.h
 * @brief Frontend-neutral cooperative runtime with explicit ownership.
 * One owner thread; no recursive calls from callbacks, terminal IO, environment
 * discovery, signal mutation, implicit dependency init or mutable globals.
 * Constructors reserve bounded storage. Service never grows runtime pools.
 * Named instruction snapshot/catalog/prepare constructors run in a separate
 * owner preparation phase after source polling has yielded terminal data, never
 * inside reader/tool poll callbacks. Their finite configured reservations are
 * explicit allocation boundaries, with matching destructors on every path.
 * Existing explicit tool/provider/IPC constructors retain their documented
 * allocation boundaries. Required NULLs return NULL_PTR. Errors leave outputs
 * unchanged unless specified. All IDs are nonzero, nonreused and overflow-checked.
 * Snapshot identity is (owning session,catalog generation,snapshot ID). Child
 * sessions have separate domains. Coordinator allocates above complete durable
 * history high-water, never just selected branch. Live candidates burn IDs;
 * uncertain publication freezes rather than replay/reissue. Host prepare validates
 * supplied ID above high-water; model/native candidates use coordinator allocation.
 * No process-global catalog or snapshot allocator is introduced.
 */
#ifndef COG_RUNTIME_H
#define COG_RUNTIME_H
#include <cog/result.h>
#include <cog/session.h>
#include <cog/session_store.h>
#include <cog/provider.h>
#include <cog/net.h>
#include <cog/provider_prompt.h>
#include <cog/instructions.h>
#include <cog/tool.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct cog_runtime cog_runtime_t;
typedef struct cog_runtime_instruction_change cog_runtime_instruction_change_t;
/** @brief Explicit startup action; restore never implicitly continues work. */
typedef enum cog_runtime_mode {
    COG_RUNTIME_NEW = 0, COG_RUNTIME_RESUME, COG_RUNTIME_RECOVER, COG_RUNTIME_INSPECT
} cog_runtime_mode_t;

/** @brief Monotonic interval for syncing pending visible text with the owned
 * file store while the runtime is serviced. A durable RESUME promotes any
 * surviving draft to an INCOMPLETE assistant node before input admission.
 * The ordinary continuation rules keep this node out of provider input. */
#define COG_RUNTIME_STREAM_FLUSH_MS 1000U
/** @brief Explicit instruction compatibility policy; never inferred from files. */
typedef enum cog_runtime_instruction_mode {
    COG_RUNTIME_INSTRUCTIONS_DISABLED = 0, /**< Legacy context-free execution;
       instructions/sources/workspace_root_id/scopes NULL, scope_count0. Existing
       CGB1 profile remains valid. Null store/mock usage keeps existing limits:
       no durable workspace effects without a guarded store. No instruction tools. */
    COG_RUNTIME_INSTRUCTIONS_PINNED, /**< NEW requires an initial snapshot. An
       explicitly nondurable NEW retains it in memory without tool effects.
       Durable sessions require a guarded context-aware store.
       RESUME requires NULL snapshot and exact durable
       binding; missing context UNSUPPORTED. Offline inspect may view it without
       provider. Source-free resume allowed; any later scope/resource need lacking
       configured roots is DENIED before effect, not implicit discovery. */
    COG_RUNTIME_INSTRUCTIONS_ADOPT_LEGACY /**< Explicit NEW-like initial snapshot
       for RESUME of context-free safe history only. Owned/context-capable store
       and existing legacy fencing rules required; no pending/STARTED/uncertain
       calls or incomplete turn allowed. Commit initial binding before fresh
       input; no rebase of prior proposals, auto continuation or source scan.
       Already context-bound history returns INVALID_STATE. */
} cog_runtime_instruction_mode_t;
/** @brief Finite nonzero bounds, except max_retries may be zero. */
typedef struct cog_runtime_limits {
    size_t max_input_bytes, max_queued_inputs, max_view_bytes;
    size_t max_context_bytes, max_tool_output_bytes, max_instruction_bytes;
    size_t max_events, max_dispatch_per_step;
    uint32_t max_output_tokens, max_tool_rounds, max_turn_ms, max_tool_ms;
    uint32_t max_retries, max_retry_elapsed_ms;
} cog_runtime_limits_t;
/** @brief Resolved generation. Runtime constructs/owns connected provider.
 * Endpoint, ALL nested fields/config/transport and template remain immutable
 * borrows until runtime_close consumes runtime, even after superseding reload.
 * Caller clears secrets only then. No file/env/credential resolver callbacks.
 */
typedef struct cog_runtime_provider_config {
    const cog_endpoint_t *endpoint;
    const char *model_id; /**< Copied exact registered model, no fallback. */
    const cog_provider_prompt_template_t *prompt_template; /**< Optional in DISABLED.
       When supplied there, an empty-fragment transient bundle uses identity
       (1,1) solely for compilation; it creates no durable context or adoption. */
    cog_provider_prompt_limits_t compiler_limits;
} cog_runtime_provider_config_t;
/** @brief Original static table/user borrows through close; bindings copied.
 * Prompt and execution use identical descriptor pointers; duplicate names or
 * descriptor mismatch fail construction. Async descriptors required. Bindings
 * reference members of table or the exact cog_runtime_activate_skill_tool and
 * cog_runtime_read_skill_resource_tool objects. Those two builtin controls use
 * internal singleton static tables; including them never grants a policy
 * implicitly. Copies of their descriptors do not preserve their identity.
 * The exact cog_runtime_delegation_tools members are also builtins; runtime
 * supplies their private bridge userdata and enforces parent/child roles.
 * Enabled background bindings use the exact workspace start and runtime status
 * singleton descriptors. The same resolved binding array drives declaration
 * and dispatch; scope/configuration checks cannot substitute another descriptor.
 * Validate configured schemas when preparing that array, before advertising. */
typedef struct cog_runtime_tool_config {
    const cog_tool_table_t *table;
    void *user;
    const cog_prompt_tool_binding_t *bindings;
    size_t binding_count;
} cog_runtime_tool_config_t;

/** @brief Exact builtin for model status queries, with no new external effects.
 * Name background_status. Strict schema has one required bounded string
 * job_id; the runtime additionally enforces the token grammar in tool_job.h.
 * Lookup shares the active-context visibility check used by cog_runtime_job.
 * It returns compact JSON with job_id and state (running, completed, failed,
 * cancelled, or unknown_outcome for an explicitly acknowledged unknown).
 * FINISHED maps OK to completed, ABORTED to cancelled and other failures
 * (including TIMEOUT) to failed. Terminal verified results include status,
 * text, truncation, possible effects and optional exit status. Unknown or inaccessible IDs yield the
 * same identified NOT_FOUND, with no branch existence disclosure. The
 * query's own call ID receives one result. Exact descriptor identity grants
 * no policy; the host supplies explicit effective bindings for both tools.
 */
extern const cog_tool_t cog_runtime_background_status_tool;
/** @brief Static mapping from original descriptor to declared scope property.
 * Paths are top-level JSON string fields checked by ordinary strict validation.
 * A descriptor may have several rows for multiple targets; V1 requires all
 * resolved directory scopes equal or returns UNSUPPORTED before effects. Unmapped external
 * tools are refused when instruction scope enforcement is configured. The
 * instruction controls and exact background status descriptor are exempt. NULL path_key uses explicit default_scope.
 */
typedef struct cog_runtime_scope_binding {
    const cog_tool_t *descriptor;
    const char *path_key;
    const char *default_scope; /**< Used only for absent optional key or NULL key;
       NULL means a missing key is INVALID_ARG. Empty means workspace root. */
    bool file_target; /**< Strip final component; false directory/command cwd. */
} cog_runtime_scope_binding_t;
/**
 * @brief Original immutable delegation descriptors; runtime owns bridge userdata.
 * Parent-only delegate accepts {"tasks":[{"task":STRING,"agent":STRING?,
 * "skills":[STRING,...]?,"profile":STRING?},...]}, 1..16 tasks. The installed CLI
 * resolves an optional committed profile at group reservation. Omission inherits
 * the parent connection. Provider-facing declarations include profile only when
 * a resolver is available and background only when the parent accepts ordered
 * child events. The original descriptor remains the identity for grants and
 * persisted snapshots. Hosts without settings resolution return
 * UNSUPPORTED for an explicit profile. Role/skill names are exact, with no duplicate
 * keys or skills and no other properties. Model choices pass the same validated
 * child_select constructor as host choices; conflicting choices fail closed.
 * A local parent with session.max_turn_events configured may pass the optional
 * boolean background flag. True returns a correlated launch receipt after all
 * admitted children pin their configuration. Their messages and terminal
 * outcomes enter the launching branch in owner-observed order.
 * Child-only send_message accepts {"agent_id":STRING,"message":STRING,
 * "wait_for_reply":BOOL?}. A decimal agent ID addresses an admitted sibling.
 * The literal "parent" sends an ordered notification on the launching branch,
 * including for a foreground group. Only a background child may request a
 * reply. Its call stays pending until the coordinator admits the parent's
 * answer, the configured deadline expires, or the child is cancelled.
 * The local parent model with an ordered inbox and an effective delegate grant
 * receives the derived reply_to_child({"request_id":STRING,"message":STRING})
 * tool. With a background launch the receipt lists each decimal agent_id in task
 * order. The parent can call child_status({}) to list live children on its
 * launching branch, or child_status({"agent_id":ID}) for a bounded preview
 * of the last observed assistant text and tool output. A completed child
 * publishes its session ID for read_child_result. control_child accepts
 * {"agent_id":ID,"action":"queue"|"steer"|"interrupt"|"terminate","message":TEXT?}.
 * Queue adds a follow-up after the active turn. Steer interrupts the active
 * turn and submits new guidance after it drains. Interrupt pauses for further
 * input. Terminate ends the attempt. Message is required only for queue/steer.
 * Launch deadlines still apply and earlier effects survive interruption.
 * The ID in the question identifies one outstanding child request on the
 * current branch. Hosts without an ordered inbox support sibling messaging
 * and foreground join results. Child-only receive_messages accepts {}.
 * Child descriptors never permit recursive delegation. Merely including a
 * descriptor grants no policy; original pointers and effective bindings match.
 */
extern const cog_tool_table_t cog_runtime_delegation_tools;

/** @brief Optional native child workers; NULL disables them. Strings copied.
 * The public runtime root remains local; this API does not expose root migration.
 * Existing authenticated bootstrap/receipt/handoff used; no shell/PATH search.
 * Only builtin serializable provider/tool profiles supported; arbitrary native
 * implementation_config/user pointers fail UNSUPPORTED before launching.
 * Native workers require the builtin guarded file store; custom stores cannot
 * be serialized by V1. Workers use the matching builtin OpenRouter or OpenAI Chat Completions template and STREAMING|TOOLS model profile.
 * Version overrides are unsupported; output ceiling must fit any known model
 * context window. Model display/cost metadata is not part of the worker profile.
 * Worker adapter reservations/service quantum use the fixed bounded profile
 * derived from transmitted context budgets, independently of root adapter
 * buffers; URL/resolved credential/model/template/effective policy and context,
 * output and round budgets remain exact and are preflighted before admission.
 * Native worker session ceilings are 1024 nodes / 16 calls,
 * payload 16 * limits.max_context_bytes, 16 contexts / 16 bindings, and context
 * arena 16 * instruction_bytes in PINNED mode. Parent session reservations must cover
 * these fixed ceilings (nodes/calls zero selects runtime maxima); smaller
 * ceilings fail UNSUPPORTED before launch. Native scope mapping is fixed:
 * read_file/edit_file use required path and strip filename; search uses path
 * default empty directory; run_command uses cwd default empty directory.
 * Enabled workspace bindings require matching explicit host scope rows;
 * alternate mappings fail UNSUPPORTED before launching.
 */
typedef struct cog_runtime_workers {
    const char *executable; /**< Trusted absolute worker-capable executable. */
    const char *socket_path; /**< Dedicated worker fabric, never UI listener. */
    const char *workspace_root; /**< Explicit trusted builtin workspace directory,
       copied and canonicalized without symlink traversal before worker launch.
       Required when tool_mask is nonzero or enabled root bindings use builtin
       workspace tools; NULL otherwise. No derivation from instruction roots,
       AGENTS paths, model arguments, environment or current working directory.
       Pinned directory identity is retained until all executors close. */
    const cog_net_config_t *net_config; /**< Explicit immutable transport template
       borrowed through close; initialized host dependencies and fixed memory
       profile, observer/user NULL. Each executor constructs its own transport. */
    size_t frame_bytes; /**< Trusted full CGL frame capacity. */
    size_t instruction_bytes; /**< Complete CGIM capacity per executor; zero only
       in DISABLED mode. Constructor proves CGB2 plus CGL fits frame_bytes and
       accounts every candidate/retained/codec copy multiplied by all slots. */
    size_t workers; /**< 1..8 physical slots, no automatic failover/replay. */
    size_t children; /**< 1..16 including retained terminal attempts. */
    uint64_t request_budget; /**< Optional aggregate child request ceiling. Zero uses the per-child round, retry and time limits alone. A positive ceiling reserves worst-case requests before dispatch. */
    uint32_t tool_mask; /**< read/search/edit/command bits 1/2/4/8; intersect parent. */
    uint32_t shutdown_ms; /**< Finite; timeout is not proof effects undone. */
} cog_runtime_workers_t;
/** @brief Explicit constructor inputs. Offline modes need no provider/tools,
 * sources/workers/dependency runtime. No frontend-derived defaults.
 * V1 max_queued_inputs is1..8 and max_input_bytes<=max_context_bytes; larger
 * unsupported reservations fail LIMIT before effects. store.backend explicitly
 * set to cog_store_null_backend selects nondurable DISABLED mode; NULL means
 * the default file backend, never implicit no-store. */
struct cog_proposal_scope;
/** Scoped agent tools: inspect_effective_settings and stage_proposal. Bind exact
 * entries with the usual per-tool ALLOW/ASK/DENY policy. The host supplies the
 * reviewing root scope; neither tool accepts a filesystem root or session ID. */
extern const cog_tool_table_t cog_runtime_proposal_tools;

typedef struct cog_runtime_config {
    cog_runtime_mode_t mode;
    cog_runtime_instruction_mode_t instruction_mode;
    const char *session_id; /**< Copied 1..127 bytes, existing store ID grammar. */
    bool previous_processes_fenced; /**< Required for recovery/legacy adoption;
       operator assertion only, does not stop or independently verify writers. */
    cog_session_config_t session; /**< V1 execution reservation maxima: nodes1024,
       calls per message16; zero selects these runtime maxima. Larger values fail
       LIMIT. Smaller explicit reservations and payload/context arenas are honored. */
    cog_store_config_t store; /**< Runtime creates/frees store; custom context
       borrowed through close. PINNED/ADOPT require owned context-aware checkpoints;
       DISABLED preserves legacy null-store/no-tools and explicit fixture behavior. */
    cog_runtime_limits_t limits;
    cog_runtime_provider_config_t provider;
    cog_runtime_tool_config_t tools;
    const char *workspace_root_id; /**< Logical source root for scoped tool paths;
       NULL disables scoped tools, never disables checks for enabled workspace. */
    const cog_runtime_scope_binding_t *scopes; /**< Copied array/strings. */
    size_t scope_count;
    const cog_instruction_snapshot_t *instructions; /**< PINNED NEW required, deep-copy
       manifest at new. PINNED RESUME requires NULL; ADOPT requires candidate;
       DISABLED and offline modes require NULL. See instruction_mode rules. */
    const cog_instruction_source_config_t *sources; /**< Optional explicit roots,
       copied/opened by independent reader constructor. Required for configured
       workspace scope/resource access. No implicit home/source discovery. */
    cog_instruction_limits_t instruction_limits;
    const cog_runtime_workers_t *workers;
    /** Zero disables new background jobs. Positive is a launch-to-drain
     * timeout in monotonic milliseconds before cancellation is requested
     * (cleanup may take longer). V1 permits one active job on an embedded
     * root; explicitly enabled workspace commands, exact start/status
     * descriptors and cwd scope mapping, owned V4 store, and nonzero
     * session job reservations are required. Both original descriptors are
     * runtime-resolved singleton tables. No implicit policy or enablement
     * from instructions. The standalone CLI uses the same local owner.
     * Delegated workers cannot opt in. Startup proves bounded receipt and worst-case status
     * encoding fit the configured tool-result and provider history limits.
     * Recovery/inspection accept job reservations with no timeout or tools.
     */
    uint32_t background_job_timeout_ms;
    /** Publish transient incomplete TOOL rows (node_id zero) as foreground tools
     * run. The row starts empty and includes the newest observed workspace output
     * even when the terminal capture fills. A committed result replaces the preview.
     * Default off. */
    bool stream_tool_output;
    /** Reserve storage for host changes to tool availability on a local runtime. */
    bool mutable_tool_availability;
    /** Directory of session-relative tool arguments under workspace_root_id.
     * NULL or empty means the instruction reader root. Copied at construction. */
    const char *tool_scope_base;
    /** Optional controller-owned settings directory, workspace and root session ID.
     * The struct and its strings must remain valid through close. Local children
     * inherit the reviewing root scope only through a permitted tool binding.
     * The host must isolate agent workspace/command access from the settings
     * and review store. Native workers do not support these tools. */
    const struct cog_proposal_scope *proposal_scope;
} cog_runtime_config_t;
/** @brief Slice status, returned even after valid-call driver error. Continue
 * stepping to drain, preserve first failure. done does not imply effect undo. */
typedef struct cog_runtime_step_info {
    bool done, input_ready, publication_pending; /**< input_ready may coexist
       with a supervised job. done requires all owned jobs drained. */
    size_t dispatched;
    uint64_t next_deadline_ms; /**< UINT64_MAX if none. */
    uint32_t max_wait_ms; /**< Caller must not sleep beyond this finite bound. */
    cog_result_t outcome;
} cog_runtime_step_t;
/** @brief Visible row, excludes provider opaque state. */
typedef struct cog_runtime_view_item {
    uint64_t node_id;
    cog_message_role_t role;
    cog_message_status_t status;
    const char *text;
    size_t text_bytes;
    char source[COG_TURN_EVENT_NAME_BYTES]; /**< Attributed inbox producer, empty for ordinary input. */
    const cog_message_part_t *parts; /**< Ordered structured content retained until ack or close. */
    size_t part_count; /**< Zero for legacy text-only rows. */
    uint32_t requested_outputs; /**< Requested output modalities for user rows. */
} cog_runtime_view_item_t;
/** @brief Approval identity; echo exact copied fields when answering. */
typedef struct cog_runtime_policy {
    uint64_t serial, assistant_node_id, configuration_generation;
    uint64_t instruction_catalog_generation, instruction_snapshot_id, deadline_ms;
    const char *call_id, *tool_name, *arguments;
    size_t argument_bytes;
} cog_runtime_policy_t;
/** @brief Immutable publication borrows survive step/drain until ack or close.
 * Separate reserved arena retains later mutations. Optional ASK is not consent. */
typedef struct cog_runtime_view_info {
    uint64_t serial, active_generation, published_generation;
    uint64_t instruction_catalog_generation, instruction_snapshot_id;
    const char *session_id;
    const cog_runtime_view_item_t *items;
    size_t item_count;
    const cog_runtime_policy_t *policy;
    cog_result_t outcome;
    bool continuation_required;
    /** Whole-session job records only in authorized offline INSPECT/RECOVER.
     * Same retained borrow lifetime as items. Live lookup uses runtime_job.
     */
    const cog_tool_job_record_t *offline_jobs;
    size_t offline_job_count;
    const char *working_directory; /**< Borrowed session identity; NULL for older sessions. */
    cog_result_t selection_error; /**< Last deferred provider selection failure; cleared on next accepted choice. */
} cog_runtime_view_t;

/** @brief Construct quiescent owner, without model/tool work.
 * @param[out] out Empty slot, NULL on failure. @param[in] config Explicit input.
 * @return OK; NULL_PTR; INVALID_ARG mode/IDs/bounds; NOT_FOUND model/session;
 * DENIED fencing/policy; UNSUPPORTED backend/template/native profile; LIMIT;
 * NOMEM; IO; PROTOCOL malformed context; AGAIN competing owner; INDETERMINATE.
 * PINNED NEW commits initial empty session+binding before publication. RESUME validates
 * retained context/template/tools without source reread. RECOVER is guard-fenced
 * offline recovery only; INSPECT never acquires execution authority. RECOVER
 * loads V4 uncertain jobs via INSPECT and refuses unsafe legacy history.
 * Validate the owned V4 snapshot before reconciliation and grant no replay. Failed
 * checkpoint freezes rather than guessing/retrying a new identity. Partial
 * resources unwind once. Offline modes expose retained view without begin.
 */
cog_result_t cog_runtime_new(cog_runtime_t **out, const cog_runtime_config_t *config);
/** @brief Begin cooperative drive, no dispatch/input/launch here.
 * @param[in,out] runtime Quiescent owner. @return OK; NULL_PTR; INVALID_STATE
 * begun/ended/offline/shutdown. An ended runtime cannot restart. */
cog_result_t cog_runtime_begin(cog_runtime_t *runtime);
/** @brief Fair bounded dispatch/service/drain without wait or terminal IO.
 * @param[in,out] runtime Begun owner. @param[out] step Slice status.
 * @return OK; AGAIN no progress; NULL_PTR; INVALID_STATE invalid drive; first
 * driver failure. Named candidate constructors may run at the documented owner
 * preparation boundary; reader/tool poll functions never allocate. Errors freeze admission and request drain: keep stepping
 * until done, then close. Publication backpressure never blocks cancel/deadlines
 * or overwrites retained output. Each executor gets its fixed round-robin quantum.
 * Service the owned job even with an idle foreground turn, provider backpressure,
 * pending view ACK or queued input. Merge its service deadline into step timing.
 * While a job is unresolved, additional workspace mutations, child admission
 * and scope-changing calls yield identified no-effect refusals. Read-only tools
 * and same-path model turns remain eligible under ordinary policy. Persist
 * terminal job output before exposing it to status; this never appends
 * a message or makes a provider request. A job save fault freezes admission and
 * drains ownership; only committed outcomes may be returned as durable.
 */
cog_result_t cog_runtime_step(cog_runtime_t *runtime, cog_runtime_step_t *step);
/** @brief Copy fresh explicit input exactly once; queue retains for later turn.
 * @param[in,out] runtime Owner. @param[in] text UTF-8/NUL-free.
 * @param[in] bytes 1..max_input_bytes. @param[in] queue Later-turn selection.
 * @return OK; NULL_PTR; INVALID_ARG text; LIMIT bytes; OVERFLOW queue; AGAIN
 * publication/context change; INVALID_STATE offline/shutdown; INDETERMINATE.
 * Ready inputs on a healthy current branch are appended in acceptance order
 * as separate messages for one request, after any required tool replies.
 * Prior queued input cannot authorize failed/cancelled continuation. Fresh
 * queue=false selects safe ancestor and retains original failed aggregate.
 * An ACCEPTED job alone permits fresh input on the current path. A submission
 * that would abandon its receipt's branch returns AGAIN until job closure.
 */
cog_result_t cog_runtime_submit(cog_runtime_t *runtime, const char *text, size_t bytes, bool queue);
/** @brief Submit ordered content. Up to 32 parts; metadata is copied before
 * return. Asset IDs must refer to finalized assets in this session. Zero
 * requested_outputs uses the default. The queue flag follows text submission. */
cog_result_t cog_runtime_submit_parts(cog_runtime_t *app, const cog_message_part_t *parts,
    size_t part_count, uint32_t requested_outputs, bool queue);
/** @brief Stage a bounded upload scoped to the current session. Finish and
 * release the writer before closing the app. Disabled persistence uses a
 * transient store with the same read/write semantics. */
cog_result_t cog_runtime_media_begin(cog_runtime_t *app, const char *mime_type,
    size_t max_bytes, cog_media_writer_t **out);
/** @brief Read immutable media scoped to the current session using byte ranges. */
cog_result_t cog_runtime_media_read(cog_runtime_t *app, const char *asset_id,
    size_t offset, void *buffer, size_t capacity, size_t *written, size_t *total);

/** @brief Cancel current turn, retaining accepted output/results.
 * @param[in,out] runtime Owner. @return OK; NULL_PTR; INVALID_STATE offline/ended;
 * OVERFLOW queue. No fresh input, automatic replay or promise of effect undo.
 * A pending view remains readable until acknowledged; turn cancellation can
 * drain work while that view is held and leaves the runtime available.
 * After its receipt is committed a background job survives a turn interrupt;
 * use job_cancel or runtime_shutdown to drain it. */
cog_result_t cog_runtime_cancel(cog_runtime_t *runtime);
/** @brief Freeze admission and request drain, also valid before begin.
 * @param[in,out] runtime Owner. @return OK; NULL_PTR. Idempotent, owner-thread
 * only, not signal-safe. Pre-begin shutdown completes without launching work.
 * Cancel/drain all owned jobs, including accepted work from prior turns. */
cog_result_t cog_runtime_shutdown(cog_runtime_t *runtime);
/** @brief Borrow retained complete view; no implicit approval.
 * @param[in] runtime Owner. @param[out] view Borrowed immutable data.
 * @return OK; NULL_PTR; AGAIN no publication; LIMIT view capacity. Caller must
 * copy/render successfully before ack; borrowed policy must be copied for answer.
 */
cog_result_t cog_runtime_view(const cog_runtime_t *runtime, cog_runtime_view_t *view);
/** @brief Acknowledge successful delivery to authorized host/controller.
 * @param[in,out] runtime Owner. @param[in] serial Exact retained view ID.
 * @return OK exact last duplicate idempotent; NULL_PTR; INVALID_STATE stale.
 * Retires borrow. Ordinary send/effect/next-input cannot cross this barrier until
 * ack; cancel/drain can. Ack is neither ALLOW nor durable checkpoint evidence.
 */
cog_result_t cog_runtime_ack(cog_runtime_t *runtime, uint64_t serial);
/** @brief Answer acknowledged ASK under exact immutable identity.
 * @param[in,out] runtime Owner. @param[in] policy Deep copy from acknowledged view.
 * @param[in] allow Explicit decision. @return OK; NULL_PTR; INVALID_STATE stale,
 * unpublished or cancelled; DENIED expired/child; INDETERMINATE unsafe ledger.
 * Compare all fields/bytes; enforce original descriptor policy and guard, then
 * persist STARTED before effects. No matching by name or input-text inference.
 */
cog_result_t cog_runtime_answer(cog_runtime_t *runtime, const cog_runtime_policy_t *policy, bool allow);
/** @brief Replace the host's disabled-tool set for a standalone local runtime.
 * Each descriptor must be an exact, distinct constructor binding. An empty
 * set restores the policies granted by the constructor and selected context.
 * The runtime copies the set; original descriptor lifetimes are unchanged.
 * Disabled tools are omitted from provider declarations and denied at dispatch.
 * Historical instructions, approvals and job receipts are preserved. Existing
 * background jobs continue and their host status/cancellation APIs remain usable.
 * Owner thread only. Valid before begin or between turns with no queued input,
 * active approval, unacknowledged view or pending configuration change.
 * @return OK; NULL_PTR; INVALID_ARG unknown/duplicate binding; AGAIN busy;
 * INVALID_STATE offline/stopped; UNSUPPORTED without an opt-in or on a
 * runtime with native workers; local children inherit the current restrictions. LIMIT if declarations cannot fit the reserved buffer.
 * Failure leaves the previous disabled set effective.
 */
cog_result_t cog_runtime_set_disabled_tools(cog_runtime_t *runtime,
    const cog_tool_t *const *tools, size_t count);
/** @brief Explicit constructor operation preparing resolved future generation.
 * @param[in,out] runtime Owner. @param[in] provider Immutable new settings.
 * @param[in] instructions Optional matching future snapshot, deep-copied during
 * preparation. Required in PINNED mode if model/template ID/revision changes;
 * DISABLED requires NULL. Same-model/template refresh may reuse current context.
 * Candidate may not increase tool permissions, budgets or source-root authority.
 * @return OK; NULL_PTR; INVALID_ARG nonincreasing generation; AGAIN future pending;
 * INVALID_STATE offline/shutdown; LIMIT 64 eligible attempts/capacity; NOMEM;
 * UNSUPPORTED compatibility; provider preflight/cleanup errors. Failed candidate
 * leaves old generation unless cleanup failure freezes admission. Successful
 * candidate endpoint borrows persist until close; failed borrow ends at return.
 * Refuse AGAIN before preparing a candidate while a job is unresolved.
 * A pending candidate prevents new job admission. No reload wait gates
 * unrelated input on the active job's branch.
 * Current whole turn stays pinned. Prepare the provider and matching snapshot
 * as ONE candidate; pure preflight uses that pair, never current context with a
 * future model. At safe idle, checkpoint the replacement context binding first,
 * then switch provider/context/core references together and disconnect old once.
 * Failed/uncertain checkpoint freezes admission and retains evidence; no send
 * uses a mismatched pair. This call only prepares/publishes the future candidate;
 * it performs no input/send/store/policy/source mutation itself. Deferred owner
 * activation performs the guarded checkpoint before exposing the new pair.
 */
cog_result_t cog_runtime_reload(cog_runtime_t *runtime,
    const cog_runtime_provider_config_t *provider,
    const cog_instruction_snapshot_t *instructions);
/** Prepare a session-local provider/model selection using the pinned role,
 * workspace instructions, active skills, tools and budgets. The endpoint must
 * list the selected model. A model or template change creates a fresh snapshot
 * from the saved source bytes. Uses the ownership, error and activation
 * contract of cog_runtime_reload. A running background job permits preparation;
 * ordered sessions may activate after its launch receipt. A validated selection
 * supersedes a pending selection. Selections are rechecked
 * after the in-flight response and all its required tool replies. A host resuming
 * a pinned session must resolve its recorded connection and model. Validation uses the
 * resulting instruction context, committed history and dispatchable inputs. Queued inputs follow
 * the selected generation. A deferred rejection is exposed in selection_error. */
cog_result_t cog_runtime_select_provider(cog_runtime_t *runtime,
    const cog_runtime_provider_config_t *provider);

/** @brief Select safe same-session fork point and its historical context.
 * @param[in,out] runtime Owner. @param[in] node_id Existing ID,0 active leaf.
 * @return OK; NULL_PTR; NOT_FOUND; AGAIN active/queued/view/change/job; INVALID_STATE
 * unsafe/offline; INDETERMINATE. No ancestor rewrite or new branch until fresh input.
 */
cog_result_t cog_runtime_fork(cog_runtime_t *runtime, uint64_t node_id);
/** Explicitly resume delivery of retained inputs on the branch ending at node_id.
 * Uses the same idle owner and safety checks as cog_runtime_fork. */
cog_result_t cog_runtime_resume_branch(cog_runtime_t *runtime, uint64_t node_id);

/** @brief Recovery-only operator reconciliation, never executes tools.
 * @param[in,out] runtime RECOVER owner. @param[in] node_id Exact assistant ID.
 * @param[in] call_id Exact call. @param[in] outcome Verified SUCCEEDED/FAILED/
 * CANCELLED or ACKNOWLEDGED preserving uncertainty. @param[in] evidence UTF-8.
 * @param[in] bytes 1..4095. @return OK after durable result+audit; NULL_PTR;
 * INVALID_ARG; NOT_FOUND; INVALID_STATE closed/wrong mode; LIMIT; IO;
 * INDETERMINATE. Failure freezes reconciliation; later explicit RESUME required.
 */
cog_result_t cog_runtime_reconcile(cog_runtime_t *runtime, uint64_t node_id,
    const char *call_id, cog_tool_execution_state_t outcome, const char *evidence, size_t bytes);
/** @brief Read one committed job through the live authorized host.
 * @param[in] runtime Begun local owner.
 * @param[in] id Nonzero exact session-local identity.
 * @param[out] record Borrowed immutable data until next runtime mutation.
 * @return OK; NULL_PTR; INVALID_ARG zero ID; INVALID_STATE offline/ended;
 * NOT_FOUND absent or inaccessible; INDETERMINATE uncertain checkpoint.
 * @note Owner thread. Require the launch receipt on the active path, exact
 * origin context binding and an eligible current status descriptor. This
 * is an authorized host query; model queries must pass tool policy. No PID,
 * waiting, policy changes, allocations, new effects or implicit publication.
 */
cog_result_t cog_runtime_job(const cog_runtime_t *runtime, cog_tool_job_id_t id,
    cog_tool_job_record_t *record);

/** @brief Request cancellation of one existing job by authorized host.
 * @param[in,out] runtime Begun local owner.
 * @param[in] id Exact job ID visible to this owner.
 * @return OK (idempotent for an already requested or visible closed job);
 * NULL_PTR; INVALID_ARG zero ID; NOT_FOUND absent/inaccessible; INVALID_STATE
 * offline/ended. Owner thread, no wait. Poll continues through publication
 * backpressure; completion is durable only after verified drain and save.
 */
cog_result_t cog_runtime_job_cancel(cog_runtime_t *runtime, cog_tool_job_id_t id);

/** @brief Reconcile an uncertain job under the restricted offline owner.
 * @param[in,out] runtime RECOVER owner with prior processes fenced/reaped.
 * @param[in] id Exact ID from offline view.
 * @param[in] outcome Verified terminal data, or NULL to close as unknown.
 * @param[in] evidence UTF-8 evidence. @param[in] bytes Evidence length 1..4095.
 * @return OK after durable reconciliation; NULL_PTR; INVALID_ARG; NOT_FOUND;
 * INVALID_STATE wrong mode/phase; LIMIT; IO; INDETERMINATE.
 * @note Reconciles its unclosed launch in the same save if needed. No replay,
 * new authority, PID restoration, or effect. Resume remains explicit.
 */
cog_result_t cog_runtime_job_reconcile(cog_runtime_t *runtime, cog_tool_job_id_t id,
    const cog_tool_output_t *outcome, const char *evidence, size_t bytes);

/** @brief Bind an explicit named role/skill choice to one proposed child task.
 * Requires the original runtime delegation descriptor and non-DENY effective
 * binding. ASK permits preparing a choice but never bypasses policy approval.
 * @param[in,out] runtime Parent owner, PINNED/ADOPT with pinned catalog.
 * @param[in] assistant_node_id Original delegate assistant group.
 * @param[in] call_id Exact unstarted delegate call ID.
 * @param[in] task_index Zero-based task ordinal in immutable validated arguments.
 * @param[in] agent_name Exact catalog role, NULL inherits parent role.
 * @param[in] skills Additional exact skill names, NULL iff count0.
 * @param[in] count Bounded number; duplicates INVALID_ARG.
 * @return OK copied once; NULL_PTR; NOT_FOUND call/role/skill; INVALID_ARG ordinal;
 * INVALID_STATE started/closed/non-delegate; PROTOCOL conflicting repeated choice;
 * DENIED unavailable capability; UNSUPPORTED model/template; LIMIT; NOMEM.
 * Explicit preparation constructor, no spawn or STARTED. Resolve from parent's
 * pinned catalog; intersect parent effective original bindings, role restrictions,
 * child ceiling and remaining deadlines/credits before admission. Child ASK denies
 * noninteractively; no recursive delegation. Model delegate task optional agent
 * and skills fields use the SAME path; a differing host/model choice is refused,
 * never overwritten. Resolve exact bytes locally and in native capsule, with
 * coordinator-assigned context IDs, before child launch. No child source reread.
 */
cog_result_t cog_runtime_child_select(cog_runtime_t *runtime,
    uint64_t assistant_node_id, const char *call_id, size_t task_index,
    const char *agent_name, const char *const *skills, size_t count);
/** @brief Explicit constructor for replacement instruction context.
 * @param[out] out Owned candidate, NULL on failure. @param[in,out] runtime Owner.
 * @param[in] snapshot Complete candidate deep copied; original static descriptors
 * remain borrowed through candidate, and after publish through runtime close.
 * @return OK; NULL_PTR; INVALID_STATE offline/frozen; INVALID_ARG nonfresh ID;
 * LIMIT; NOMEM; DENIED capability increase; UNSUPPORTED model/template/schema;
 * PROTOCOL. Successful prepare reserves/burns the fresh snapshot ID in the live
 * owner high-water and captures exact branch/context/generation. Failure burns
 * no ID. No store/source/provider IO; abandoned successful candidates do not
 * make their reserved IDs reusable in this live owner.
 * Refresh, activation and resource additions share this path. No file can grant
 * ALLOW. Explicit constructor may allocate; not a side effect or publication.
 */
cog_result_t cog_runtime_instruction_prepare(cog_runtime_instruction_change_t **out,
    cog_runtime_t *runtime, const cog_instruction_snapshot_t *snapshot);
/** @brief Publish prepared replacement after closing old proposal group.
 * @param[in,out] runtime Matching owner. @param[in,out] change Consumed/NULL on OK.
 * @return OK; NULL_PTR; AGAIN active effect/provider/unclosed group/view/job;
 * INVALID_STATE stale branch/generation/context; LIMIT; IO/INDETERMINATE freezes
 * admission. Validate before writes; terminal result/ledger/new context binding
 * save atomically. Admitted effects keep old context; next bounded continuation
 * uses replacement without replay. Publish/ack new view before next send.
 */
cog_result_t cog_runtime_instruction_publish(cog_runtime_t *runtime, cog_runtime_instruction_change_t **change);
/** @brief Discard unpublished candidate without changing runtime.
 * @param[in,out] change Owned slot, NULL pointee allowed. @return OK; NULL_PTR.
 * A valid candidate is always consumed and pointer cleared. */
cog_result_t cog_runtime_instruction_change_free(cog_runtime_instruction_change_t **change);
/** @brief Checked close after drain or before begin.
 * @param[in,out] runtime Owned slot, NULL pointee allowed; NULL on consumption.
 * @param[in] primary Prior failure preserved. @return primary/first cleanup error;
 * NULL_PTR; INVALID_STATE undrained. Late guard-release refusal can retain a
 * cleanup-only nonNULL owner, never executable. Detach consumed resources once;
 * all endpoint/transport/tool/store borrows end only at complete consumption.
 * Active or undrained jobs refuse close; shutdown and step first.
 * No blocking wait, replay, signal changes or logging to terminal.
 */
cog_result_t cog_runtime_close(cog_runtime_t **runtime, cog_result_t primary);
#ifdef __cplusplus
}
#endif
#endif
