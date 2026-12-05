/**
 * @file session.h
 * @brief Hierarchical conversation tree with forking, timing, and billing.
 *
 * A session is a tree of conversation nodes. Each node represents a single
 * message exchange (user prompt, assistant response, tool call, tool result).
 * The tree structure makes forking trivial: create a new branch from any
 * existing node.
 *
 * The active path from root to leaf defines the current conversation context.
 * Multiple active paths are possible (parallel subagents, fan-out).
 *
 * Each node preserves low-level provider data, timing information, and
 * billing/cost data. Cumulative cost and timing can be computed up the tree.
 *
 * Threading model: a session is owned by exactly one core instance and is
 * not thread-safe. All access happens on the thread that runs
 * @c cog_core_run.
 */
#ifndef COG_SESSION_H
#define COG_SESSION_H

#include <cog/event.h>
#include <cog/message.h>
#include <cog/turn_event.h>
#include <cog/result.h>
#include <cog/tool_job.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* Opaque types                                                        */
/* ------------------------------------------------------------------ */

/**
 * @brief Opaque conversation session (tree).
 *
 * Created with @c cog_session_new and destroyed with @c cog_session_free.
 */
typedef struct cog_session cog_session_t;

/**
 * @brief Opaque conversation node.
 *
 * A node represents a single message exchange in the conversation tree.
 * Nodes are owned by the session and must not be freed directly.
 */
typedef struct cog_session_node cog_session_node_t;

/** @brief Persisted at-most-once execution ledger, keyed by assistant/call ID. */
typedef enum cog_tool_execution_state {
    COG_TOOL_EXECUTION_PROPOSED = 0,
    COG_TOOL_EXECUTION_STARTED,
    COG_TOOL_EXECUTION_SUCCEEDED,
    COG_TOOL_EXECUTION_FAILED,
    COG_TOOL_EXECUTION_DENIED,
    COG_TOOL_EXECUTION_CANCELLED,
    COG_TOOL_EXECUTION_INDETERMINATE,
    COG_TOOL_EXECUTION_ACKNOWLEDGED /**< Explicitly closed unknown outcome; never rerun. */
} cog_tool_execution_state_t;

/* ------------------------------------------------------------------ */
/* Configuration                                                       */
/* ------------------------------------------------------------------ */

/**
 * @brief Configuration passed to @c cog_session_new.
 */
typedef struct cog_session_config {
    /**
     * @brief Optional session identifier.
     *
     * May be NULL; if NULL the implementation generates a unique id.
     * The string is copied during initialisation.
     */
    const char *id;

    /**
     * @brief Maximum number of nodes retained in the tree.
     *
     * Zero selects 4096. At capacity insertion fails COG_ERROR_LIMIT without
     * pruning or changing the active branch; history is never silently lost.
     */
    size_t max_nodes;
    /** Constructor-reserved payload arena; zero selects 16 MiB. Covers all
     * nested message/tool/opaque/raw/ledger data; no allocation during append,
     * fork, ledger update or history building. Exhaustion fails LIMIT atomically. */
    size_t max_payload_bytes;
    size_t max_tool_calls_per_message; /**< Zero selects 16; fixed ledger slots.
       Constructor also reserves ledger/snapshot descriptors and four audit
       records per call slot with checked arithmetic; evidence uses payload arena. */
    /** Draft context reservations: zero disables contexts; all three must be
     * zero or positive together. No growth during insertion/publication. */
    size_t max_contexts;
    size_t max_context_bindings;
    size_t max_context_bytes; /**< Sum of copied namespace bytes including NUL
       and data bytes; context/binding descriptor arrays are reserved separately. */
    size_t max_tool_jobs; /**< Zero disables job storage; total retained slots,
       including terminal records. No eviction or reuse. */
    size_t max_tool_job_output_bytes; /**< Nonzero iff max_tool_jobs is nonzero.
       Excludes the terminator. Each slot also reserves up to 4095 evidence bytes;
       both products checked at construction, independent of message payload. */
    /** Optional canonical absolute directory selected at session creation.
     * Copied at construction. Hosts resolve and authorize the directory before
     * opening tools. NULL preserves an older session's unspecified directory. */
    const char *working_directory;
    /** Total retained inbox admissions. Zero disables ingress. Event payloads
     * are copied into the session payload arena, independently of instructions. */
    size_t max_turn_events;
} cog_session_config_t;

/* ------------------------------------------------------------------ */
/* Timing                                                              */
/* ------------------------------------------------------------------ */

/**
 * @brief Timing information for a single node.
 */
typedef struct cog_timing {
    /**
     * @brief When the request was sent (monotonic ms since session start).
     */
    uint64_t request_sent_ms;

    /**
     * @brief When the first token was received (monotonic ms).
     */
    uint64_t first_token_ms;

    /**
     * @brief When the last token was received (monotonic ms).
     */
    uint64_t last_token_ms;

    /**
     * @brief Total duration in milliseconds.
     */
    uint64_t duration_ms;

    /**
     * @brief Time to first token in milliseconds.
     */
    uint64_t ttft_ms;

    /**
     * @brief Tokens per second (output_tokens / duration_seconds).
     */
    double tokens_per_second;
} cog_timing_t;

/* ------------------------------------------------------------------ */
/* Billing                                                             */
/* ------------------------------------------------------------------ */

/**
 * @brief Cost information for a single node.
 */
typedef struct cog_cost {
    /**
     * @brief Input tokens consumed by this exchange.
     */
    uint64_t input_tokens;

    /**
     * @brief Output tokens produced by this exchange.
     */
    uint64_t output_tokens;

    /**
     * @brief Cost per input token (from endpoint config).
     */
    double cost_per_input_token;

    /**
     * @brief Cost per output token (from endpoint config).
     */
    double cost_per_output_token;

    /**
     * @brief Total cost for this exchange.
     */
    double total_cost;
    bool tokens_known; /**< False means unavailable, never assume counts are zero. */
    bool total_cost_known; /**< False means unknown, not a zero-cost exchange. */
} cog_cost_t;

/* ------------------------------------------------------------------ */
/* Node data                                                           */
/* ------------------------------------------------------------------ */

/**
 * @brief Role of the node in the conversation.
 */
typedef enum cog_node_role {
    COG_NODE_SYSTEM = 0,
    COG_NODE_USER,
    COG_NODE_ASSISTANT,
    COG_NODE_TOOL_CALL,
    COG_NODE_TOOL_RESULT,
} cog_node_role_t;

/**
 * @brief A conversation node with full context.
 *
 * This is a read-only view into a node. The session owns the data.
 */
typedef struct cog_node_data_view {
    /**
     * @brief Node ID never reused in this object or for another committed node.
     * Live allocation high-water survives discard/reset and cannot wrap;
     * exhaustion returns LIMIT. Recreating an object with the same session ID
     * cannot reset its committed identity high-water or rebind an existing ID.
     */
    uint64_t node_id;

    /**
     * @brief Parent node identifier (0 for root).
     */
    uint64_t parent_id;

    /**
     * @brief Role of this node.
     */
    cog_node_role_t role;

    /**
     * @brief The message content (may be NULL for tool calls).
     */
    const char *content;

    /**
     * @brief Length of content in bytes.
     */
    size_t content_len;

    /**
     * @brief Tool call name (for COG_NODE_TOOL_CALL).
     */
    const char *tool_name;

    /**
     * @brief Tool call arguments JSON (for COG_NODE_TOOL_CALL).
     */
    const char *tool_args;

    /**
     * @brief Tool result content (for COG_NODE_TOOL_RESULT).
     */
    const char *tool_result;

    /**
     * @brief Raw provider request JSON (preserved for debugging).
     */
    const char *raw_request;

    /**
     * @brief Raw provider response JSON or a tagged, sanitized Cog turn diagnostic.
     * Read diagnostics with cog_node_turn_diagnostic().
     */
    const char *raw_response;

    /**
     * @brief Number of streaming chunks received.
     */
    size_t chunk_count;

    /**
     * @brief Timing information.
     */
    cog_timing_t timing;

    /**
     * @brief Cost information.
     */
    cog_cost_t cost;

    /**
     * @brief Model used for this exchange (e.g. "claude-sonnet-4-20250514").
     */
    const char *model;

    /**
     * @brief Provider name (e.g. "anthropic", "openai").
     */
    const char *provider;
    /** Complete structured message view (preferred over legacy text fields).
     * All nested storage is session-owned until reset/free or explicit discard.
     * One assistant node per turn; no durable node for each display delta. */
    const cog_message_t *message;
    /** Immutable binding that produced this node; zero means legacy/no context.
     * TOOL results retain the identified assistant binding, including recovery. */
    uint64_t context_binding_id;
} cog_node_data_t;

/** @brief One immutable audit transition; evidence is borrowed UTF-8 text. */
typedef struct cog_tool_audit_record {
    uint64_t sequence; /**< Nonzero session-wide unique, increasing audit identity. */
    cog_tool_execution_state_t previous;
    cog_tool_execution_state_t next;
    bool explicit_reconciliation; /**< True only for authorized INDETERMINATE closure. */
    const char *evidence; /**< NULL iff evidence_len=0; no credential/raw secrets. */
    size_t evidence_len;
} cog_tool_audit_record_t;
/** @brief Complete identified ledger entry for public persistence/restore. */
typedef struct cog_tool_ledger_record {
    uint64_t assistant_node_id;
    const char *call_id;
    cog_tool_execution_state_t state;
    const cog_tool_audit_record_t *audit; /**< Ordered immutable transition history. */
    size_t audit_count;
} cog_tool_ledger_record_t;
/** @brief Immutable generic context; core never interprets its payload.
 * IDs are nonzero, session-local and never reused. namespace_id is nonempty
 * ASCII [a-z0-9.-], at most 127 bytes; format is nonzero. data is NULL iff
 * data_bytes=0. Insertion copies all bytes into constructor reservations.
 * Unknown namespaces/formats survive inspection; their owner must validate
 * support before execution. Pointers/native structs are not a wire format.
 */
typedef struct cog_session_context {
    uint64_t context_id;
    const char *namespace_id;
    uint32_t format;
    const unsigned char *data;
    size_t data_bytes;
} cog_session_context_t;

/** @brief Immutable context revision anchored to a branch's idle leaf.
 * previous_binding_id is the selected cursor before publication, zero initially.
 * anchor_node_id is the then-active leaf, zero only for an empty session.
 * context_id references an existing record. IDs increase; predecessors have
 * smaller IDs. Repeated idle publications at one leaf form a linear chain.
 * Along a chain, each nonzero anchor is equal to or below the prior nonzero
 * anchor. Anchors remain in the tree until free; revisions never replace nodes.
 */
typedef struct cog_session_context_binding {
    uint64_t binding_id;
    uint64_t previous_binding_id;
    uint64_t anchor_node_id;
    uint64_t context_id;
} cog_session_context_binding_t;

/** Immutable producer admission. Sequence is its one-based inbox position.
 * Branch zero is the original branch. Forks use distinct owner-issued IDs. */
typedef struct cog_turn_admission {
    uint64_t branch_id;
    cog_turn_event_t event;
    uint64_t node_id; /**< Zero while pending, immutable once committed to history. */
} cog_turn_admission_t;

/**
 * @brief Version-neutral bounded session snapshot, never a native wire format.
 *
 * Every pointer is a borrowed immutable view; restore deep-copies it. Nodes
 * appear parent-before-child with exactly one root; siblings retain the order
 * in which their records appear in nodes (including stable order after restore),
 * with unique nonzero IDs.
 * node_id_high_water covers every committed ID plus any live issued/discarded
 * draft ID; audit_high_water covers audit identities. Neither may decrease.
 * active_node_id is an existing leaf, or zero iff node_count=0. Ledger keys are
 * unique (assistant_node_id,call_id), associated with exact structured messages.
 * All unresolved calls/results remain on that active path. inspection_only can
 * restrict access, never assert safety: validation always derives replay safety.
 * Each pointer/count pair permits NULL only for a zero count; strings are
 * NUL-terminated except explicit byte-length evidence/content. No use of these
 * in-memory pointer structs as a serialized representation.
 *
 * Context arrays have increasing, not necessarily contiguous IDs. Every binding
 * references an existing context and prior binding or zero. Node bindings exist
 * or are zero for legacy nodes. A child inherits its parent binding, or a
 * descendant binding whose intervening revisions are ALL anchored at that
 * parent. Roots use zero or a chain anchored at zero. TOOL result bindings
 * equal their identified assistant binding, including recovery results.
 * Selected binding equals the active node binding or a descendant through
 * revisions ALL anchored at that active leaf; empty-tree anchors are zero.
 * Zero selected binding requires zero active-node binding. High-water covers
 * issued IDs and never decreases. Restore rejects missing/cyclic/cross-branch
 * associations and invalid selected cursors with PROTOCOL. While any call or
 * result is unresolved, selected binding MUST equal the originating assistant
 * group binding; every result in that group retains that same binding. A forged
 * later idle revision cannot change restored pending-tool context. Nonzero context
 * reservations are required to restore context history. Payloads remain opaque.
 */
typedef struct cog_session_snapshot {
    const char *session_id;
    const char *parent_session_id;
    uint64_t active_node_id;
    uint64_t node_id_high_water;
    uint64_t audit_high_water;
    const cog_node_data_t *nodes;
    size_t node_count;
    const cog_tool_ledger_record_t *ledger;
    size_t ledger_count;
    bool inspection_only;
    const cog_session_context_t *contexts;
    size_t context_count;
    const cog_session_context_binding_t *context_bindings;
    size_t context_binding_count;
    uint64_t context_high_water;
    uint64_t context_binding_high_water;
    uint64_t selected_context_binding_id;
    /** Job records in increasing ID order. Validate exact STARTED audit
     * sequence, originating call and receipt associations. A receipt is the
     * unique correlated COMPLETE TOOL node whose exact text is the canonical
     * compact JSON {"job_id":"job-HEX","state":"accepted"} (HEX is 16 digits).
     * With no receipt, INTENT pairs with STARTED, INDETERMINATE with the
     * uncertain launch, and terminal records with their closed launch ledger.
     * With receipt, the launch call is permanently SUCCEEDED. Unresolved
     * jobs must originate on the active path. No job rows in V1–V3 snapshots.
     */
    const cog_tool_job_record_t *tool_jobs;
    size_t tool_job_count;
    const char *working_directory; /**< Immutable, session-owned. NULL in V1–V4. */
    uint64_t turn_branch_id; /**< Selected inbox branch; zero for the original path. */
    uint64_t turn_fork_node_id; /**< Selected ancestor until the first branch input commits. An idle context revision may be anchored here. */
    uint64_t turn_request_node_id; /**< Prepared or in-flight exact history prefix. */
    bool turn_request_started; /**< Network delivery is uncertain until a response commits. */
    const cog_turn_admission_t *turn_events;
    size_t turn_event_count;
} cog_session_snapshot_t;

/* ------------------------------------------------------------------ */
/* Lifecycle                                                           */
/* ------------------------------------------------------------------ */

/**
 * @brief Create a new session.
 *
 * @param[out] out    Uninitialised pointer; set to the new session on success.
 * @param[in]  config Configuration; may be NULL for defaults.
 * @return COG_OK on success.
 * @return COG_ERROR_NULL_PTR if @p out is NULL.
 * @return COG_ERROR_NOMEM if allocation fails.
 *
 * @post On success, @p *out is a valid session and the caller owns it.
 * @post On failure, @p *out is NULL and no resources are held.
 *
 * Threading: not thread-safe.
 */
cog_result_t cog_session_new(cog_session_t **out,
                              const cog_session_config_t *config);

/**
 * @brief Explicit constructor restoring validated public snapshot records exactly.
 * @param[out] out Owned session on OK, NULL on any failure; match session_free.
 * @param[in] config Constructor capacities; NULL selects defaults. Non-NULL id
 * must equal snapshot.session_id, not silently rebind a persisted identity.
 * Explicit larger reservations are allowed without changing restored identity,
 * messages, ledger/audit or high-water; persisted old capacity is not a ceiling.
 * A recovery LIMIT may be retried by snapshot_view then a larger restore,
 * retaining the old session until construction succeeds; no in-place growth.
 * @param[in] snapshot Complete borrowed records/ledger/audit/active/high-water;
 * all transitive bytes (including job records) are copied before return into
 * constructor reservations. Nonempty jobs require explicit job reservations.
 * @return OK; NULL_PTR; INVALID_ARG invalid capacity/ID agreement; LIMIT capacity
 * or checked identity/audit exhaustion; NOMEM reservation; PROTOCOL malformed
 * IDs/parent order/cycles/duplicate keys/associations/audit chain/high-water or
 * off-active unresolved call or job; UNSUPPORTED unsafe legacy tools outside inspection.
 * @post Preserves sparse explicit node IDs, branch/sibling order, selected leaf,
 * every existing audit/evidence byte and allocator high-water. Job INTENT/
 * ACCEPTED restore as INDETERMINATE regardless of the launch call state.
 * Ordinary STARTED restores
 * conservatively as INDETERMINATE with an appended recovery audit transition;
 * it never authorizes a rerun. inspection_only permits forensic observation,
 * never provider history or effect admission. No private layout or dummy nodes.
 * @note Owner thread; no disk/wire/tool effects. Failure holds no resources.
 */
cog_result_t cog_session_restore(cog_session_t **out,
                                 const cog_session_config_t *config,
                                 const cog_session_snapshot_t *snapshot);
/**
 * @brief View complete public persistence records without allocation or mutation.
 * @param[in] session Session owner; one thread, outside callbacks/mutation.
 * @param[out] snapshot Borrowed view, unchanged on failure.
 * @return OK; NULL_PTR; LIMIT if constructor-reserved snapshot scratch cannot
 * represent the session (constructor must reserve for its configured maxima).
 * @note Includes exact nodes, ledger/audit, active leaf and high-water; not just
 * provider replay history. Arrays and all nested pointers remain session-owned
 * until next snapshot_view, mutation/reset/free. Custom backends encode/copy
 * before returning to service; no private header/global state or wire codec.
 */
cog_result_t cog_session_snapshot_view(const cog_session_t *session,
                                       cog_session_snapshot_t *snapshot);

/**
 * @brief Copy an immutable context into reserved session storage (draft).
 * @param[in,out] session Owner; single thread, outside callbacks.
 * @param[in] context Record with context_id strictly above high-water.
 * @return OK; NULL_PTR; INVALID_ARG namespace/format/ID; INVALID_STATE inspection
 * or unresolved calls/results; LIMIT capacity/arithmetic/identity exhaustion.
 * @post Failure changes nothing; success copies bytes and advances high-water.
 * Reusing an ID, even for equal bytes, fails. No allocation, I/O, selection or
 * execution grant. Contexts cannot be removed; free ends their lifetime.
 */
cog_result_t cog_session_context_add(cog_session_t *session,
    const cog_session_context_t *context);

/**
 * @brief Publish an immutable branch binding in memory, pending durable save.
 * @param[in,out] session Owner; single thread, outside callbacks.
 * @param[in] binding ID above high-water, previous equals selected cursor,
 * anchor equals active leaf ID (zero iff empty), existing context_id.
 * @return OK; NULL_PTR; INVALID_ARG ID/anchor/previous; NOT_FOUND context;
 * INVALID_STATE inspection, unresolved calls/results/jobs or incomplete active path;
 * LIMIT reserved binding/identity capacity. Failure changes nothing.
 * @post Copies record and advances high-water/selected cursor atomically; no
 * node is rebound. No allocation, disk write or execution grant. Runtime must
 * preflight then publish then save before using the new cursor. Failed/uncertain
 * save freezes admission. Close old proposed groups with no-effect results,
 * then publish and save once to checkpoint results/ledger/context atomically.
 * An admitted STARTED effect never changes its original context.
 */
cog_result_t cog_session_context_publish(cog_session_t *session,
    const cog_session_context_binding_t *binding);

/**
 * @brief Explicitly select a safe leaf and its exact pending context revision.
 * @param[in,out] session Owner; single thread, outside callbacks.
 * @param[in] leaf Existing leaf, NULL only for an empty tree.
 * @param[in] binding_id Leaf's recorded binding or its descendant through
 * revisions ALL anchored at that exact leaf. Empty-tree anchors are zero.
 * Zero requires zero recorded binding; no latest-ID heuristic is used.
 * @return OK; NULL_PTR session; NOT_FOUND binding; INVALID_ARG foreign/nonleaf
 * node or cross-branch/older cursor; INVALID_STATE inspection, ANY unresolved
 * call/result/job or incomplete selected path. Failure changes nothing.
 * @post Selects leaf/cursor without node rebinding/allocation/disk effects.
 * To rebase to older context bytes, publish a NEW revision referencing that
 * context; selecting an ancestor of the leaf's recorded binding is refused.
 */
cog_result_t cog_session_context_select(cog_session_t *session,
    cog_session_node_t *leaf, uint64_t binding_id);

/**
 * @brief Borrow context by identity without allocation or interpretation.
 * @param[in] session Owner including inspection; single thread.
 * @param[in] context_id Nonzero identity.
 * @param[out] context Borrowed until mutation/reset/free; unchanged on failure.
 * @return OK; NULL_PTR; NOT_FOUND. No source parsing or effects.
 */
cog_result_t cog_session_context_view(const cog_session_t *session,
    uint64_t context_id, cog_session_context_t *context);

/**
 * @brief Destroy a session and all its nodes.
 *
 * @param[in,out] session Session to destroy; may be NULL (no-op).
 *
 * @post All storage owned by @p session is released.
 *
 * Threading: not thread-safe.
 */
void cog_session_free(cog_session_t *session);

/**
 * @brief Return the session identifier.
 *
 * @param[in] session Session to query; may be NULL.
 * @return Pointer to a NUL-terminated id string, or NULL if @p session
 *         is NULL.
 *
 * Threading: not thread-safe.
 */
const char *cog_session_id(const cog_session_t *session);
/** @brief Borrow the selected directory through session teardown; NULL when unspecified. */
const char *cog_session_working_directory(const cog_session_t *session);

/**
 * @brief Reset a session to its initial empty state.
 *
 * Only a purely uncommitted text/draft tree with no identified tool call,
 * result, ledger/audit evidence or fork-shared node may be reset. Refuse any
 * such retained state with INVALID_STATE, regardless of core running status.
 * The session retains its ID and node-ID high-water counter: reset never makes
 * an old identity available for reuse. Store save independently compares the
 * committed generation, so a replacement empty session cannot erase effects.
 *
 * @param[in,out] session Session to reset.
 * @return COG_OK on success.
 * @return COG_ERROR_NULL_PTR if @p session is NULL.
 * @return COG_ERROR_INVALID_STATE if active in a running core, non-draft,
 * identified/effect-bearing, or fork-shared; failure changes nothing.
 *
 * Context-bearing sessions refuse reset INVALID_STATE while any context or
 * binding is retained, even uncommitted. No context high-water rollback.
 * Threading: not thread-safe.
 */
cog_result_t cog_session_reset(cog_session_t *session);

/**
 * @brief Return true if the session has no nodes.
 *
 * @param[in] session Session to query; may be NULL.
 * @return true if the session is NULL or empty.
 *
 * Threading: not thread-safe.
 */
bool cog_session_is_empty(const cog_session_t *session);

/* ------------------------------------------------------------------ */
/* Tree navigation                                                     */
/* ------------------------------------------------------------------ */

/**
 * @brief Get the root node of the session.
 *
 * @param[in] session Session to query.
 * @return Root node, or NULL if the session is empty.
 *
 * Threading: not thread-safe.
 */
cog_session_node_t *cog_session_root(const cog_session_t *session);

/**
 * @brief Get the active leaf node (end of current conversation path).
 *
 * @param[in] session Session to query.
 * @return Active leaf node, or NULL if the session is empty.
 *
 * Threading: not thread-safe.
 */
cog_session_node_t *cog_session_active(const cog_session_t *session);

/**
 * @brief Get the parent of a node.
 *
 * @param[in] node Node to query.
 * @return Parent node, or NULL if @p node is the root.
 *
 * Threading: not thread-safe.
 */
cog_session_node_t *cog_node_parent(const cog_session_node_t *node);

/**
 * @brief Get the first child of a node.
 *
 * @param[in] node Node to query.
 * @return First child, or NULL if @p node is a leaf.
 *
 * Threading: not thread-safe.
 */
cog_session_node_t *cog_node_first_child(const cog_session_node_t *node);

/**
 * @brief Get the next sibling of a node.
 *
 * @param[in] node Node to query.
 * @return Next sibling, or NULL if @p node is the last child.
 *
 * Threading: not thread-safe.
 */
cog_session_node_t *cog_node_next_sibling(const cog_session_node_t *node);

/**
 * @brief Get the number of children of a node.
 *
 * @param[in] node Node to query.
 * @return Number of children.
 *
 * Threading: not thread-safe.
 */
size_t cog_node_child_count(const cog_session_node_t *node);

/* ------------------------------------------------------------------ */
/* Node data access                                                    */
/* ------------------------------------------------------------------ */

/**
 * @brief Get the data for a node.
 *
 * @param[in] node Node to query.
 * @return Pointer to node data, or NULL if @p node is NULL.
 *
 * @note The returned pointer is valid until the session is modified.
 *
 * Threading: not thread-safe.
 */
const cog_node_data_t *cog_node_data(const cog_session_node_t *node);

/* ------------------------------------------------------------------ */
/* Tree mutation                                                       */
/* ------------------------------------------------------------------ */

/**
 * @brief Add a message as a child of the given parent node.
 *
 * Deep-copies the complete structured message, including call IDs, JSON,
 * opaque bytes and usage into constructor-reserved storage. Validates message
 * structure and branch-local result associations before changing the tree.
 * Each identified assistant call starts a PROPOSED execution ledger entry.
 * While any identified call has PROPOSED/STARTED/INDETERMINATE state or lacks
 * exactly one matching final TOOL result, all unresolved calls must remain on
 * the current active path. Only an associated TOOL result extending the active
 * leaf may be inserted; any ancestor/sibling/other parent, new user/assistant
 * work or implicit branch switch returns INVALID_STATE. INDETERMINATE requires
 * atomic reconcile_tool instead of ordinary insertion. This also binds append.
 * An ACCEPTED job permits ordinary extension of the current active leaf.
 * While any job is INTENT/ACCEPTED, an insertion that switches branch is
 * INVALID_STATE. INDETERMINATE jobs prevent ordinary insertion and history
 * building even when all provider calls/results are closed.
 * Once all calls/results and jobs are final, ordinary safe branching is available.
 * Returns INVALID_ARG for invalid association/duplicate result, LIMIT if
 * reserved node/payload/ledger capacity is exhausted; failure is atomic.
 * Binding assignment is atomic with insertion. Extending the active leaf uses
 * selected_context_binding_id. Explicit insertion under another parent uses
 * that parent's recorded binding, never the old active sibling's pending
 * cursor. Empty root uses selected zero-anchor chain. TOOL results use their
 * assistant's binding. Success selects the new node and its assigned binding.
 * Creates a new node and appends it to the parent's children. If @p parent
 * is NULL, the message is added as a child of the root (or becomes the root
 * if the session is empty).
 *
 * @param[in,out] session Session to modify.
 * @param[in]     parent  Parent node; may be NULL for root.
 * @param[in]     msg     Message to add; must be non-NULL.
 * @param[out]    out_node Receives the new node; may be NULL.
 * @return COG_OK on success.
 * @return COG_ERROR_NULL_PTR if @p session or @p msg is NULL.
 * @return COG_ERROR_NOMEM if allocation fails.
 *
 * Threading: not thread-safe.
 */
cog_result_t cog_session_add_message(cog_session_t *session,
                                      cog_session_node_t *parent,
                                      const cog_message_t *msg,
                                      cog_session_node_t **out_node);

/**
 * @brief Append a message to the active branch.
 *
 * Convenience wrapper that adds a message as a child of the current
 * active node. Equivalent to:
 * @code
 * cog_session_add_message(session, cog_session_active(session), msg, out_node);
 * @endcode
 *
 * @param[in,out] session Session to modify.
 * @param[in]     msg     Message to append; must be non-NULL.
 * @param[out]    out_node Receives the new node; may be NULL.
 * @return COG_OK on success.
 * @return COG_ERROR_NULL_PTR if @p session or @p msg is NULL.
 * @return COG_ERROR_NOMEM if allocation fails.
 *
 * Threading: not thread-safe.
 */
cog_result_t cog_session_append(cog_session_t *session,
                                 const cog_message_t *msg,
                                 cog_session_node_t **out_node);

/** Mark the active history prefix before calling the provider, then checkpoint.
 * A restored started request requires explicit recovery. Committing an assistant
 * reply or explicitly selecting a new fork retires the marker. */
cog_result_t cog_session_start_turn_request(cog_session_t *session);

/** Select an immutable ancestor for a fresh inbox branch. Allocate its
 * identity even when forking twice at the same node. Checkpoint before use. */
cog_result_t cog_session_select_turn_fork(cog_session_t *session, cog_session_node_t *parent);
/** Identify the suspended inbox with pending inputs at this exact branch tip.
 * Returns NOT_FOUND for a historical prefix, a selected branch or an empty inbox. */
cog_result_t cog_session_suspended_branch(const cog_session_snapshot_t *snapshot,
    uint64_t node_id, uint64_t *branch_id);
/** Resume a suspended branch at its validated tip. Existing admitted keys and
 * immutable node IDs retain their original branch and sequence. */
cog_result_t cog_session_resume_turn_branch(cog_session_t *session, cog_session_node_t *tip);


/** Reserve one result descriptor and its maximum text size before launching
 * a child. The reservation consumes no admission sequence. Matching admission
 * consumes it. Cancelling an unstarted task releases it. Owner thread only. */
cog_result_t cog_session_reserve_child_result(cog_session_t *session, uint64_t branch_id,
    uint64_t child_id, size_t max_bytes);
void cog_session_release_child_result(cog_session_t *session, uint64_t branch_id, uint64_t child_id);

/** Copy an attributed event into the session inbox and return its sequence.
 * A producer retry with identical bytes returns its original sequence. A
 * conflicting retry returns PROTOCOL. Full reservations return AGAIN. The
 * owner must checkpoint before acknowledging a producer or dispatching.
 * This operation preserves the selected history, including during a stream.
 * For a paged key whose identity requires sealed history this entry point
 * returns UNSUPPORTED. Use cog_store_admit_page_event with its owning store. */
cog_result_t cog_session_admit_turn_event(cog_session_t *session, uint64_t branch_id,
    const cog_turn_event_t *event, uint64_t *sequence);

/** Commit all ready admissions for one branch as an indivisible ordered
 * history suffix. NULL parent selects the active leaf. An explicit parent
 * must have been selected with cog_session_fork. Returns the number committed
 * (zero is valid). Checkpoint the nodes and memberships together before send. */
cog_result_t cog_session_commit_ready_turn_events(cog_session_t *session, uint64_t branch_id,
    cog_session_node_t *parent, size_t *committed);

/** @brief Append a nonempty, already ordered batch to the current active leaf.
 * Each input becomes one distinct, attributed USER message in array order.
 * Deep-copies all entries or leaves the session unchanged on failure.
 * Rejects incomplete history and unresolved tool groups. The owner assigns
 * acceptance order and checkpoints the complete batch before dispatch.
 * Owner thread only; input bytes must remain valid through return.
 */
cog_result_t cog_session_append_turn_events(cog_session_t *session,
    const cog_turn_event_t *events, size_t count);

/**
 * @brief Legacy unidentified tool node for inspection only.
 *
 * New code appends one assistant message with identified tool_calls. This
 * helper cannot invent a provider call ID; its history is not replay-safe.
 *
 * @param[in,out] session   Session to modify.
 * @param[in]     parent    Parent node; may be NULL for root.
 * @param[in]     tool_name Name of the tool being called.
 * @param[in]     tool_args Arguments as JSON string.
 * @param[out]    out_node  Receives the new node; may be NULL.
 * @return COG_OK on success.
 *
 * Threading: not thread-safe.
 */
cog_result_t cog_session_add_tool_call(cog_session_t *session,
                                        cog_session_node_t *parent,
                                        const char *tool_name,
                                        const char *tool_args,
                                        cog_session_node_t **out_node);

/**
 * @brief Legacy tool result for inspection only.
 *
 * New code appends a TOOL message with explicit tool_call_id. This helper
 * does not invent missing identity and cannot authorize execution/replay.
 *
 * The new node deep-copies the parent node's tool name (when the parent
 * carries one, e.g. a tool-call node) so history messages retain tool
 * identity.  When the parent has no tool name, the result node's
 * tool_name is NULL.  The tool name is owned by the node and released by
 * cog_session_free / cog_session_reset / discard / prune.
 *
 * @param[in,out] session     Session to modify.
 * @param[in]     parent      Parent node (the tool call); must be non-NULL.
 * @param[in]     tool_result Result content.
 * @param[out]    out_node    Receives the new node; may be NULL.
 * @return COG_OK on success.
 *
 * Threading: not thread-safe.
 */
cog_result_t cog_session_add_tool_result(cog_session_t *session,
                                          cog_session_node_t *parent,
                                          const char *tool_result,
                                          cog_session_node_t **out_node);

/**
 * @brief Fork the conversation from a given node.
 *
 * Refuses INVALID_STATE while ANY session call/result is unresolved, even if
 * the selected target is an older safe sibling/ancestor. Unresolved calls stay
 * on one active path until their results/reconciliation finish; branching away
 * cannot strand recovery. Also refuses any unresolved job or an incomplete selected path. Text-only
 * incomplete turns without identified ledger may explicitly fork from their
 * last safe ancestor. Forking never authorizes repeating ancestor effects.
 * Marks @p node and its ancestors immutable and returns that same shared fork
 * point without copying node/effect identity or allocating. A selected leaf
 * becomes active. Selecting a nonleaf preserves the current active leaf;
 * add_message(parent=*out_node) explicitly creates and selects a divergent
 * child. append() continues the current active leaf, so callers branching from
 * a nonleaf must use add_message with the returned fork point. Snapshot views
 * immediately after either fork operation always retain an existing active leaf.
 * Leaf fork selects its recorded binding (historical context), not an inferred
 * pending revision. Restore a pending revision explicitly with context_select.
 * Nonleaf fork leaves active leaf/cursor unchanged; divergent insertion inherits
 * the fork-point binding. All context history remains in snapshot_view.
 *
 * @param[in,out] session Session to modify.
 * @param[in]     node    Node to fork from.
 * @param[out]    out_node Receives the fork point node on the new branch.
 * @return COG_OK on success.
 * @return COG_ERROR_NULL_PTR if @p session or @p node is NULL.
 * @return COG_ERROR_INVALID_STATE for unresolved/unsafe selected history.
 * No allocation or constructor-capacity consumption occurs.
 *
 * Threading: not thread-safe.
 */
cog_result_t cog_session_fork(cog_session_t *session,
                               cog_session_node_t *node,
                               cog_session_node_t **out_node);

/* ------------------------------------------------------------------ */
/* History / context building                                          */
/* ------------------------------------------------------------------ */

/**
 * @brief Get the conversation history from root to a given node.
 *
 * Returns the path of messages that should be sent to the LLM as context.
 * Legacy scratch array is constructor-reserved and owned by the session;
 * no allocation occurs here. Views remain valid until next history query,
 * mutation/reset/free. Prefer cog_session_copy_history for caller ownership.
 * Incomplete/unsafe legacy tool history returns INVALID_STATE; no truncation.
 *
 * @param[in]  session  Session to query.
 * @param[in]  node     Leaf node (end of conversation path).
 * @param[out] out_msgs Receives pointer to the message array.
 * @param[out] out_count Receives the number of messages.
 * @return COG_OK on success.
 * @return COG_ERROR_NULL_PTR if any argument is NULL.
 *
 * Threading: not thread-safe.
 */
cog_result_t cog_session_get_history(const cog_session_t *session,
                                      const cog_session_node_t *node,
                                      const cog_message_t **out_msgs,
                                      size_t *out_count);

/**
 * @brief Copy active-path message views into caller-provided array.
 * @param[in] session Session owner; non-NULL.
 * @param[in] node Leaf in this session; NULL selects current active leaf.
 * @param[out] messages Destination array; NULL iff capacity=0.
 * @param[in] capacity Number of message entries available.
 * @param[out] out_count Required entries on success/OVERFLOW.
 * @return COG_OK; OVERFLOW writes count only and no entries; NULL_PTR;
 * INVALID_ARG for foreign node; INVALID_STATE for incomplete/uncorrelated
 * history, unresolved/indeterminate calls, or any indeterminate job. An
 * ACCEPTED job under the live intact owner does not block ordinary history.
 * No implicit context pruning.
 * @note No allocation. Array caller-owned; nested views session-owned until
 * mutation/reset/free. Owner thread only. Empty history succeeds with count 0.
 */
cog_result_t cog_session_copy_history(const cog_session_t *session,
                                      const cog_session_node_t *node,
                                      cog_message_t *messages, size_t capacity,
                                      size_t *out_count);



/**
 * @brief Compare-and-transition one identified tool's durable intent state.
 * @param[in,out] session Session with the assistant node.
 * @param[in] assistant Assistant message node in session.
 * @param[in] call_id Nonempty ID belonging to that assistant node.
 * @param[in] expected Required previous state.
 * @param[in] next New state: PROPOSED->STARTED/DENIED, STARTED->SUCCEEDED/
 * FAILED/CANCELLED/INDETERMINATE; final states immutable through this API.
 * Only explicit reconcile_tool may close INDETERMINATE without execution.
 * @return COG_OK; NULL_PTR; NOT_FOUND for unknown ID; INVALID_STATE on stale
 * expected, illegal transition or mutation of a fork-shared ancestor.
 * @note Each successful transition appends one immutable ordered audit record
 * and advances audit high-water atomically; LIMIT leaves both unchanged. Audit
 * slots are constructor-reserved. Owner thread; no allocation/execution/save.
 * Application MUST durably
 * save STARTED before executing; save failure means do not execute. It saves
 * result+terminal state together before sending the next model request. This
 * is at-most-once admission, not an impossible exactly-once filesystem/process
 * transaction: a crash after STARTED resumes INDETERMINATE and NEVER reruns.
 */
cog_result_t cog_session_tool_transition(cog_session_t *session,
                                         cog_session_node_t *assistant,
                                         const char *call_id,
                                         cog_tool_execution_state_t expected,
                                         cog_tool_execution_state_t next);
/**
 * @brief Explicitly reconcile an indeterminate call and append its result atomically.
 * @param[in,out] session Session containing a private, unshared assistant node.
 * @param[in] assistant Private assistant node on the active branch whose
 * identified call is INDETERMINATE. Result appends at that branch's active leaf,
 * preserving earlier results for other calls in the same assistant turn.
 * @param[in] call_id Exact nonempty call ID.
 * @param[in] resolution SUCCEEDED/FAILED/CANCELLED only with externally verified
 * outcome, or ACKNOWLEDGED when an operator explicitly accepts unknown effects.
 * @param[in] result COMPLETE TOOL message with matching tool_call_id. Its text
 * must explain observed evidence or unresolved outcome; ACKNOWLEDGED must not
 * claim the effect did not occur. No tool execution or implicit retry occurs.
 * @param[out] out_node Appended result; NULL allowed, unchanged on failure.
 * @return OK; NULL_PTR; INVALID_ARG mismatched result/resolution; NOT_FOUND;
 * INVALID_STATE non-indeterminate/shared node or an existing result; LIMIT.
 * @pre Application has explicitly authorized reconciliation and fenced/reaped
 * every old execution/process group. Absence of output is never proof of failure.
 * @post State+identified result change together in constructor-reserved storage;
 * failure changes neither. Caller must durably save under its recovery guard
 * before continuation. INDETERMINATE evidence remains in the persisted audit
 * record; ACKNOWLEDGED is replay-safe only as an explicitly uncertain tool result.
 * @note Owner thread; does not save, allocate, clear other calls or alter opaque data.
 */
cog_result_t cog_session_reconcile_tool(cog_session_t *session,
                                        cog_session_node_t *assistant,
                                        const char *call_id,
                                        cog_tool_execution_state_t resolution,
                                        const cog_message_t *result,
                                        cog_session_node_t **out_node);

/**
 * @brief Query the ledger for one assistant tool.
 * @param[in] session Session owner.
 * @param[in] assistant Assistant node.
 * @param[in] call_id Identified call.
 * @param[out] out_state Snapshot, unchanged on failure.
 * @return COG_OK; NULL_PTR; NOT_FOUND; INVALID_ARG for foreign node.
 * @note Owner thread, no allocation; fork ancestors retain execution identity.
 */
cog_result_t cog_session_tool_state(const cog_session_t *session,
                                    const cog_session_node_t *assistant,
                                    const char *call_id,
                                    cog_tool_execution_state_t *out_state);

/** @brief Reserve one job and transition its launch PROPOSED -> STARTED atomically.
 * @param[in,out] session Owner with job slots reserved.
 * @param[in] assistant Exact private assistant on the active path.
 * @param[in] call_id Exact launch call in that group.
 * @param[out] id New job ID, unchanged on failure.
 * @return OK; NULL_PTR; NOT_FOUND; INVALID_STATE stale/off-path/already admitted
 * or another job unresolved; LIMIT slots/audit capacity. No execution or save.
 * @pre Strict validation and policy completed. This mutation reserves the
 * required result node, bounded result payload and launch audit tail for
 * success, known failure or reconciliation. Later writes cannot consume these
 * reservations. Caller proves store-codec capacity and saves before effects.
 * @note Owner thread. Ordinary call transition/result APIs refuse to mutate a
 * job-associated launch; all launch mutations use the matching job transaction.
 */
cog_result_t cog_session_tool_job_intent(cog_session_t *session,
    cog_session_node_t *assistant, const char *call_id, cog_tool_job_id_t *id);

/** @brief Append the canonical launch receipt and close the call atomically.
 * @param[in,out] session Owner at the launch group's active leaf.
 * @param[in] id The INTENT job.
 * @return OK; NULL_PTR; NOT_FOUND; INVALID_STATE wrong phase/path; LIMIT
 * receipt node/payload/audit capacity. No mutation on failure.
 * @pre A live supervisor accepted the execution. Atomically append its
 * correlated receipt, transition the launch to SUCCEEDED and job to ACCEPTED.
 * Caller saves all three before exposing the receipt or continuing. A fast
 * worker can already have terminated; the receipt still means accepted.
 */
cog_result_t cog_session_tool_job_accept(cog_session_t *session, cog_tool_job_id_t id);

/** @brief Record an owned job outcome without another launch receipt.
 * @param[in,out] session Owner.
 * @param[in] id The ACCEPTED or INTENT job.
 * @param[in] outcome Verified bounded final result after owned cleanup.
 * AGAIN and INDETERMINATE are invalid terminal status values.
 * @param[in] launch_failure COMPLETE correlated TOOL failure, required for
 * INTENT with verified no invocation and NULL for ACCEPTED.
 * @return OK; NULL_PTR; NOT_FOUND; INVALID_ARG payload/status; INVALID_STATE
 * wrong phase or missing proof; LIMIT reserved storage. Failure is atomic.
 * @note Owner thread. INTENT closure appends the failure and transitions the
 * call to FAILED/CANCELLED in the same mutation. ACCEPTED closure changes
 * the job and, when the inbox is enabled, admits its reserved outcome event.
 * The caller saves both before exposing the outcome. An indeterminate
 * disposition uses cog_session_tool_job_mark_uncertain instead.
 */
cog_result_t cog_session_tool_job_finish(cog_session_t *session, cog_tool_job_id_t id,
    const cog_tool_output_t *outcome, const cog_message_t *launch_failure);

/** @brief Conservatively mark unresolved work uncertain, without execution.
 * @param[in,out] session Owner.
 * @param[in] id The INTENT or ACCEPTED job.
 * @return OK (same uncertain ID is idempotent); NULL_PTR; NOT_FOUND;
 * INVALID_STATE terminal phase; LIMIT reserved call audit.
 * @note INTENT also changes the STARTED launch to INDETERMINATE atomically;
 * ACCEPTED preserves the receipt and its terminal launch state. Store restore
 * applies this projection to every persisted INTENT/ACCEPTED before replay.
 * Current owner must still drain every live handle; uncertainty halts admission.
 */
cog_result_t cog_session_tool_job_mark_uncertain(cog_session_t *session, cog_tool_job_id_t id);

/** @brief Reconcile one uncertain job after fencing prior processes.
 * @param[in,out] session Session in explicit offline recovery.
 * @param[in] id Exact INDETERMINATE job.
 * @param[in] outcome Verified terminal result, or NULL to acknowledge unknown.
 * @param[in] evidence UTF-8 operator evidence, without credentials or secrets.
 * @param[in] bytes Exact evidence length, 1..4095.
 * @return OK; NULL_PTR; INVALID_ARG invalid evidence or outcome; NOT_FOUND;
 * INVALID_STATE phase/path; LIMIT reservation exhausted. No mutation on failure.
 * @pre Prior owned processes are fenced/reaped. Atomically close the job
 * with evidence and, if no receipt exists, close its indeterminate launch with
 * a bounded identified recovery summary. Store full evidence in the job
 * record; the matching launch audit/result may refer to that job ID. A
 * preexisting receipt and launch state survive unchanged. This does not
 * authorize execution. Caller durably saves using the recovery guard.
 */
cog_result_t cog_session_tool_job_reconcile(cog_session_t *session, cog_tool_job_id_t id,
    const cog_tool_output_t *outcome, const char *evidence, size_t bytes);

/** @brief Query a job for session owner/store inspection.
 * @param[in] session Owner.
 * @param[in] id Nonzero session-local identity.
 * @param[out] record Borrowed view until session mutation/reset/free.
 * @return OK; NULL_PTR; INVALID_ARG zero ID; NOT_FOUND absent; output unchanged
 * on failure. Owner thread; caller enforces branch and policy visibility.
 */
cog_result_t cog_session_tool_job(const cog_session_t *session, cog_tool_job_id_t id,
    cog_tool_job_record_t *record);

/* ------------------------------------------------------------------ */
/* Timing and billing                                                  */
/* ------------------------------------------------------------------ */

/**
 * @brief Set timing information for a node.
 *
 * Called by the provider layer after a request completes.
 *
 * @param[in,out] session Session containing the node.
 * @param[in]     node    Node to update.
 * @param[in]     timing  Timing data to set.
 * @return COG_OK on success.
 *
 * Threading: not thread-safe.
 */
cog_result_t cog_session_set_timing(cog_session_t *session,
                                     cog_session_node_t *node,
                                     const cog_timing_t *timing);

/**
 * @brief Set cost information for a node.
 *
 * Called by the provider layer after a request completes.
 *
 * @param[in,out] session Session containing the node.
 * @param[in]     node    Node to update.
 * @param[in]     cost    Cost data to set.
 * @return COG_OK on success.
 *
 * Threading: not thread-safe.
 */
cog_result_t cog_session_set_cost(cog_session_t *session,
                                   cog_session_node_t *node,
                                   const cog_cost_t *cost);

/**
 * @brief Get cumulative cost from root to a given node.
 *
 * Sums the cost of all nodes on the path from root to @p node.
 *
 * @param[in] session Session to query.
 * @param[in] node    Leaf node.
 * @return Cumulative cost, or 0.0 if @p node is NULL.
 *
 * Threading: not thread-safe.
 */
double cog_session_cumulative_cost(const cog_session_t *session,
                                    const cog_session_node_t *node);

/**
 * @brief Get cumulative timing from root to a given node.
 *
 * Sums the timing of all nodes on the path from root to @p node.
 *
 * @param[in]  session Session to query.
 * @param[in]  node    Leaf node.
 * @param[out] out     Receives cumulative timing.
 * @return COG_OK on success.
 *
 * Threading: not thread-safe.
 */
cog_result_t cog_session_cumulative_timing(const cog_session_t *session,
                                            const cog_session_node_t *node,
                                            cog_timing_t *out);

/* ------------------------------------------------------------------ */
/* Parent session                                                      */
/* ------------------------------------------------------------------ */

/**
 * @brief Return the parent session identifier.
 *
 * @param[in] session Session to query; may be NULL.
 * @return Parent session id, or NULL if this is a root session.
 *
 * Threading: not thread-safe.
 */
const char *cog_session_parent_id(const cog_session_t *session);

/**
 * @brief Set the parent session identifier.
 *
 * @param[in,out] session   Session to modify.
 * @param[in]     parent_id Parent session id; copied. May be NULL.
 * @return COG_OK on success.
 * @return COG_ERROR_NULL_PTR if @p session is NULL.
 * @return COG_ERROR_NOMEM if allocation fails.
 *
 * Threading: not thread-safe.
 */
cog_result_t cog_session_set_parent(cog_session_t *session,
                                     const char *parent_id);

/* ------------------------------------------------------------------ */
/* Node mutation (cancellation support)                                */
/* ------------------------------------------------------------------ */

/**
 * @brief Discard only a purely uncommitted text/draft leaf.
 *
 * Removes a transient no-effect text node and reclaims its reserved storage.
 * It is not an undo API for durable history or admitted effects. Real-client
 * cancellation preserves an explicit incomplete aggregate; this helper remains
 * available for safely abandoned text drafts before publication.
 *
 * @param[in,out] session Session containing the node.
 * @param[in]     node    Leaf node to discard.  Must have no children.
 * @return COG_OK on success.
 * @return COG_ERROR_NULL_PTR if @p session or @p node is NULL.
 * @return COG_ERROR_INVALID_STATE if non-leaf, fork-shared, identified-call/
 * result/ledger/audit-bearing, or otherwise not an uncommitted text draft.
 * An active draft also refuses INVALID_STATE if its parent would retain another
 * child: successful discard selects the parent, which must remain an active leaf.
 * Refusal preserves the draft, active leaf, sibling order and all identities.
 * An assistant with a saved STARTED call cannot be discarded even if no result
 * child exists. Reset/discard must never erase execution identity or evidence.
 * @return COG_ERROR_NOT_FOUND if @p node is not in this session.
 *
 * @pre @p node is a leaf (no children).
 * @pre @p node was created by @c cog_session_add_message on this session.
 *
 * @post On success, the draft is removed and its reserved storage reclaimed;
 * the node-ID high-water is never decreased or reused. Failure changes nothing.
 * Binding anchors cannot be discarded (INVALID_STATE), even if uncommitted.
 * If the discarded node was active, select its parent's recorded binding (zero
 * when empty), never an inferred pending revision. Discarding a nonactive leaf
 * preserves active leaf and selected cursor. Context records/high-water remain.
 * @post The active node is updated to the discarded node's parent if the
 *       discarded node was active.
 *
 * Threading: not thread-safe.
 */
cog_result_t cog_session_discard_node(cog_session_t *session,
                                       cog_session_node_t *node);

#ifdef __cplusplus
}
#endif

#endif /* COG_SESSION_H */
