/** @file runtime_instructions.h
 * @brief original static instruction-control tools and scope admission.
 * No dynamic registration or independent invocation: these descriptors use the
 * owning runtime's strict JSON, policy, ledger and publication machinery.
 */
#ifndef COG_RUNTIME_INSTRUCTIONS_H
#define COG_RUNTIME_INSTRUCTIONS_H
#include <cog/instructions.h>
#include <cog/session.h>
#include <cog/settings.h>
#include <cog/tool.h>
#ifdef __cplusplus
extern "C" {
#endif
/** @brief Explicit instruction sources selected from committed settings.
 * Files are relative to the same absolute settings directory. A legacy
 * agent file must declare the name in cog_instruction_selection_t.agent_name.
 * Profile agents instead use their committed settings record identity.
 */
typedef struct cog_runtime_settings_sources {
    const char *directory;
    const char *system_prompt_file;
    const char *agent_file;
    uint64_t catalog_generation;
    cog_instruction_source_limits_t reader_limits;
    /** Optional reader for the initial workspace AGENTS.md chain. The
     * selection supplies the workspace root identity and relative scope. */
    const cog_instruction_source_config_t *workspace_reader;
    /** Ordered settings-owned Markdown roles. Each becomes a separate
     * fragment after the prompt, with its optional YAML header removed.
     * These sources do not consult file metadata for authority. */
    const cog_settings_profile_agent_t *profile_agents;
    size_t profile_agent_count;
} cog_runtime_settings_sources_t;

/** @brief Prepare an owned startup or replacement snapshot from saved sources.
 * @param[out] out NULL on failure. Free a successful result with
 * cog_instruction_snapshot_free after the runtime has copied it.
 * @param sources Explicit settings directory, paths, identity and read bounds.
 * @param limits Catalog and snapshot bounds.
 * @param selection Host-selected model, template, snapshot ID and tool policy.
 * The runtime guide and prompt become distinct HOST fragments and the agent
 * uses the named-role catalog rules. Paths are opened under the bounded no-follow reader.
 * Inputs are borrowed for the call, except for retained static tool descriptors.
 * This preparation reads no credentials and changes no running session.
 * For a pinned resume, let the runtime restore the checkpoint instead.
 */
cog_result_t cog_runtime_settings_snapshot_new(cog_instruction_snapshot_t **out,
    const cog_runtime_settings_sources_t *sources,
    const cog_instruction_limits_t *limits, const cog_instruction_selection_t *selection);

/**
 * @brief Inspect the ordered instruction fragments pinned to a saved session.
 * @param[out] out NULL on failure, owned snapshot on success; free with
 * cog_instruction_snapshot_free. Views are valid for that snapshot's lifetime.
 * @param[in] session Loaded immutable session snapshot.
 * @param[in] node_id Zero selects the current binding. Otherwise use the
 * identified node's own binding, including on a historical branch.
 * @return OK, NOT_FOUND for absent node or unpinned history, UNSUPPORTED for
 * unknown instruction context format, or a decoder validation/reservation error.
 * @note A fixed inspection ceiling caps frame size at 4 MiB, source and
 * fragment counts at 1024 and individual metadata strings at 64 KiB.
 * This operation does not reread configuration or allow model/tool execution.
 */
cog_result_t cog_instruction_session_inspect(cog_instruction_snapshot_t **out,
    const cog_session_snapshot_t *session, uint64_t node_id);

/** @brief activate_skill, exact literal schema:
 * {"type":"object","properties":{"name":{"type":"string"}},
 * "required":["name"],"additionalProperties":false}
 * Catalog grammar applies. Must be eligible with current tools. Already active
 * is successful no-op, no new binding. Missing NOT_FOUND; metadata UNSUPPORTED;
 * inaccessible DENIED. Host explicitly binds ASK/ALLOW/DENY; skills cannot grant.
 */
extern const cog_tool_t cog_runtime_activate_skill_tool;
/** @brief read_skill_resource, exact literal schema:
 * {"type":"object","properties":{"skill":{"type":"string"},
 * "path":{"type":"string"}},"required":["skill","path"],
 * "additionalProperties":false}
 * Skill must be active. Path normalized strictly beneath its package directory;
 * no absolute/dot/dotdot/symlink traversal, script execution or automatic includes.
 * Coordinator reader supplies bounded bytes. Workers use authenticated logical
 * skill/path against pinned context; never reopen coordinator source paths.
 * Missing NOT_FOUND; escape DENIED; invalid UTF-8 PROTOCOL; capacity LIMIT.
 */
extern const cog_tool_t cog_runtime_read_skill_resource_tool;
/** @brief Existing delegate descriptor schema amendment for named roles.
 * Extend each tasks[] item with optional agent (string, exact catalog name) and
 * skills (array of unique strings). Retain required task, minItems1/maxItems16,
 * additionalProperties:false at item and outer levels. DISABLED rejects these
 * additions UNSUPPORTED; absent fields preserve old context-free CGB1 behavior.
 * PINNED resolves each via runtime_child_select before original delegate STARTED;
 * no new descriptor or duplicate child scheduler is introduced.
 */

/** @section runtime_instruction_admission Common control and scope contract
 * Both descriptors are original static pointers shared by prompt/dispatch.
 * Validate complete JSON/schema and policy before STARTED. Existing finite
 * request/tool/elapsed budgets apply; no recursive activation or reader callbacks.
 * Candidate preparation uses explicit async constructor/reader reservations;
 * bounded polling never allocates/grows. After a source read completes, yield
 * out of poll before the owner preparation phase invokes named catalog/snapshot
 * constructors and runtime_instruction_prepare. These explicit constructors may
 * allocate bounded storage and always have matching destruction; no allocator
 * runs hidden inside source/tool polling. Source bytes/host paths never diagnostics.
 * Successful controls return only bounded metadata (skill/resource identity and
 * selected snapshot IDs), not source bodies in UI-visible tool output. Loaded
 * resource bytes enter instruction fragments through the replacement snapshot.
 *
 * A context-changing control closes remaining unstarted calls in its assistant
 * group as identified no-effect DENIED results. Previously STARTED effects drain
 * under original context. Successful control result, terminal ledger rows and
 * replacement binding commit in ONE guarded checkpoint. Failed preparation
 * records failed identified result and keeps old context. Save failure freezes
 * admission. Next request is bounded continuation, never replay of old group.
 * Duplicate transport uses original receipts/call ID, never reinvokes operation.
 * Native operations stage a coordinator-validated candidate; the coordinator
 * assigns catalog/snapshot IDs and authenticates parent epoch/call/group identity.
 * Executor commits exact result/ledger/binding atomically and returns COMMIT;
 * coordinator verifies correlation before READY permits bounded continuation.
 * Partial transfer, stale candidate or cancellation never publishes/executes.
 * Detailed transport receipt lifetime follows worker capsule protocol; a hash
 * alone is integrity evidence, not authentication or durable commit proof.
 *
 * Before read/search/edit effects, read AGENTS chain for each declared target:
 * containing directory for files, target directory for directory/search; command
 * uses declared cwd. V1 multiple target rows must resolve to the SAME directory
 * scope; distinct scopes fail UNSUPPORTED before any effect rather than merging
 * sibling AGENTS chains into a single-scope manifest. No-follow bounded
 * reader compares retained exact source identities/bytes, not hash metadata alone.
 * Changed/new scope denies ENTIRE unstarted proposal group without STARTED,
 * prepares replacement, and checkpoints denials+binding before continuation.
 * Inaccessible/malformed scope fails closed, never treated as absent. External
 * changes after admission remain filesystem races; this is not OS confinement
 * or knowledge of arbitrary command paths. No silent restored-context reread:
 * explicit resumed operation scope checking precedes its new effects only.
 *
 * Host replacements share runtime_instruction_prepare/publish. Explicit catalog
 * refresh may discover new files; ordinary restore uses durable exact bytes.
 * Core generic context/worker capsule contracts still govern persistence/transfer.
 */
#ifdef __cplusplus
}
#endif
#endif
