/**
 * @file session_store.h
 * @brief Pluggable session persistence backend.
 *
 * Defines the interface for long-term storage of conversation sessions.
 * Sessions are trees of nodes with messages, timing, billing, and provider
 * data. The store is responsible for persisting and loading sessions.
 *
 * Version 2 writes structured messages, exact opaque bytes, known/unknown
 * usage and tool execution ledger. v1 text-only sessions migrate losslessly in
 * memory; v1 tool records lack stable call IDs and are inspection-only, never
 * assigned invented IDs or executed/replayed. Unknown versions fail UNSUPPORTED.
 * No on-disk rewrite during load. Explicit save starts an atomic journal.
 * The backend is selected via a static dispatch table. The default
 * implementation is file-based (JSONL + index).
 *
 * Threading model: a store is owned by exactly one core instance and is
 * not thread-safe. All access happens on the thread that runs
 * @c cog_core_run.
 */
#ifndef COG_SESSION_STORE_H
#define COG_SESSION_STORE_H

#include <cog/result.h>
#include <cog/session.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Current structured store version; v1 remains a legacy read format. */
#define COG_STORE_FORMAT_V2 2u
/** @brief Draft context-bearing snapshot format; v1/v2 remain readable. */
#define COG_STORE_FORMAT_V3 3u
/** V5 writes the canonical working directory after session/parent identity,
 * then all V4 sections, allowing zero jobs. Older identities remain readable. */
#define COG_STORE_FORMAT_V5 5u
#define COG_STORE_FORMAT_V7 7u /**< Includes a prepared or in-flight dispatch. */
#define COG_STORE_FORMAT_V6 6u /**< Includes the ordered turn inbox. */
/** Backend preserves ordered content parts on every save and restore. */
#define COG_STORE_CAP_MESSAGE_PARTS UINT64_C(16)
#define COG_STORE_CAP_TURN_EVENTS UINT64_C(8)
#define COG_STORE_FORMAT_V4 4u /**< Typed background job records. */
/** @brief Static promise: exact context preservation and atomic v3 saves. */
#define COG_STORE_CAP_WORKING_DIRECTORY UINT64_C(4) /**< Immutable session directory. */
#define COG_STORE_CAP_CONTEXT_V3 UINT64_C(1)
#define COG_STORE_CAP_TOOL_JOBS_V4 UINT64_C(2) /**< Guarded atomic job profile. */

/**
 * @brief Literal portable v3 snapshot suffix (draft before implementation).
 *
 * Magic is eight bytes COGSNAP3. Following bytes through end of ledger use the
 * exact COGSNAP2 sequence; node records here do NOT include the new binding.
 * Append this suffix in order; u64 is unsigned little-endian, eight bytes:
 * - u64 context_high_water, u64 context_binding_high_water,
 *   u64 selected_context_binding_id, u64 context_count;
 * - each context in increasing ID order: u64 context_id, string namespace_id,
 *   u64 format (1..UINT32_MAX), blob data;
 * - u64 context_binding_count, each binding in increasing ID order:
 *   u64 binding_id, u64 previous_binding_id, u64 anchor_node_id, u64 context_id;
 * - u64 node_binding_count (equals node_count), then in original node order:
 *   u64 node_id, u64 context_binding_id.
 * string/blob use existing primitives: presence byte 0 or 1; absent has no
 * following bytes; present has u64 byte length, exact bytes, one zero byte.
 * Strings have no interior NUL. Empty context data MUST use absent encoding;
 * namespace string MUST be present/nonempty. No padding/native structs/pointers,
 * trailing bytes or guessed missing fields. Checked lengths/counts fit size_t,
 * reserved storage and input. Truncation/malformed input PROTOCOL; unknown
 * version UNSUPPORTED; reserved-space exhaustion LIMIT. Validate associations.
 *
 * Legacy snapshot framing is COGGEN2 followed by NUL (8 bytes), u64 generation,
 * u64 payload size, u64 payload checksum, u64 header checksum. A journal
 * reports the equivalent logical snapshot schema. Context history/high-water
 * uses v3 unless a later schema is required.
 * File load derives explicit context record/binding/byte reservations from the
 * validated bounded snapshot before calling session_restore; default zero
 * context capacity is not used for a v3 context-bearing load. Load remains an
 * explicit constructor operation within max_record_bytes.
 * v1/v2 decode initializes all new fields/node bindings to zero. Load never
 * adopts, scans sources, adds prompts or rewrites disk. Generic core preserves
 * opaque namespace data; instruction runtime requires a supported format or
 * explicit safe legacy adoption, never implicit pending-call rebase.
 */
/**
 * @brief Portable V4 job snapshot suffix (draft).
 *
 * Use eight-byte magic COGSNAP4, followed by the V3 fields in the same order
 * and then u64 tool_job_count. Each row in increasing job ID order encodes:
 * u64 id, u64 assistant_node_id, string call_id, u64 receipt_node_id,
 * u64 state (0..4), string evidence. FINISHED adds i64 status, u64 flags,
 * i64 exit_status, string output in that order. u64 and two's-complement i64
 * are eight-byte little-endian. Flags bit 0 is truncated, bit 1 possible
 * effects, bit 2 known exit status; reject other bits. Exit status is zero
 * when unknown; otherwise it fits int. Status is a recognized terminal
 * cog_result_t. Use V3 string grammar. Evidence is absent until reconciliation
 * and present/nonempty when recorded. FINISHED output is present even if
 * empty; its exact byte count is output_len. Other phases have no outcome
 * bytes. Reject trailing bytes, malformed or incoherent data with PROTOCOL;
 * no native layouts, timestamps, process IDs or descriptors.
 *
 * Legacy V4 uses the same COGGEN2 envelope. The journal checksums all job
 * bytes and reports V4 whenever any retained job exists. V1–V3 load no jobs.
 * V4 load validates bounded rows and derives constructor reservations before
 * restore. Writer admission preserves sufficient max_record_bytes capacity
 * for all unresolved jobs' reserved terminal state, audit and result overhead.
 */
/** @brief File load policy: unsafe legacy records require explicit inspection. */
typedef enum cog_store_load_mode {
    COG_STORE_LOAD_REPLAY = 0,
    COG_STORE_LOAD_INSPECT
} cog_store_load_mode_t;
/** @brief Facts returned by version-aware load; never stored credentials. */
typedef struct cog_store_load_report {
    uint32_t source_version; /**< Logical snapshot schema independently of file framing. */
    uint64_t checkpoint_generation; /**< Exact committed generation; 0 for v1. */
    bool migrated_in_memory;
    bool recovered_truncated_tail;
    size_t discarded_tail_bytes;
    bool replay_safe;
    size_t indeterminate_tools;
    bool contexts_present; /**< Exact context history was loaded. */
    uint64_t source_audit_high_water; /**< Exact encoded high-water BEFORE restore
       appends conservative STARTED->INDETERMINATE recovery transitions. A typed
       inspection verifier may distinguish that synthetic tail by sequence above
       this watermark and exact previous/next states; it never grants execution.
       Context-capable custom backends must report this factual source value. */
    size_t indeterminate_jobs; /**< V4 job uncertainty after projection; job
       count is independent of indeterminate_tools. Zero on older formats. */
} cog_store_load_report_t;

/** @brief Immutable checkpoint identity scoped by store+session; 0 is absent. */
typedef struct cog_store_checkpoint { uint64_t generation; } cog_store_checkpoint_t;
/** @brief Durable execution owner, independent of ephemeral socket peer IDs. */
typedef struct cog_store_owner {
    uint64_t epoch; /**< Monotonic, checked increment; 0 only for absent owner. */
    uint64_t instance_id; /**< Nonzero process incarnation, never reused on restart. */
} cog_store_owner_t;
/** @brief Explicit constructor-owned same-host execution guard. */
typedef struct cog_store_owner_guard cog_store_owner_guard_t;

/* ------------------------------------------------------------------ */
/* Opaque types                                                        */
/* ------------------------------------------------------------------ */

/**
 * @brief Opaque session store.
 *
 * Created with @c cog_store_new and destroyed with @c cog_store_free.
 */
typedef struct cog_store cog_store_t;

/* ------------------------------------------------------------------ */
/* Store operations (vtable)                                           */
/* ------------------------------------------------------------------ */

/**
 * @brief Save a session to the store.
 *
 * @param[in] store   Store instance.
 * @param[in] session Session to save.
 * @return COG_OK on success.
 * @note Backend calls obey the full public save monotonic-history contract,
 * including direct callback use; no custom backend may reset effect identity.
 */
typedef cog_result_t (*cog_store_save_fn)(void *store,
                                           const cog_session_t *session);

/**
 * @brief Load a session from the store.
 *
 * @param[in]  store   Store instance.
 * @param[in]  id      Session id to load.
 * @param[out] out     Receives the loaded session.
 * @return COG_OK on success.
 * @return COG_ERROR_NOT_FOUND if the session doesn't exist.
 */
typedef cog_result_t (*cog_store_load_fn)(void *store,
                                           const char *id,
                                           cog_session_t **out);

/**
 * @brief Append a single node to a persisted session.
 *
 * Incremental save — called after each exchange.
 *
 * @param[in] store   Store instance.
 * @param[in] session Session containing the node.
 * @param[in] node    Node to append.
 * @return COG_OK on success.
 */
typedef cog_result_t (*cog_store_append_fn)(void *store,
                                             const cog_session_t *session,
                                             const cog_session_node_t *node);

/**
 * @brief Delete a session from the store.
 *
 * @param[in] store Store instance.
 * @param[in] id    Session id to delete.
 * @return COG_ERROR_UNSUPPORTED for any durable owner record or ownership lock
 * anchor, including after all guards release. This rule also binds delete_;
 * require_owner=false cannot bypass it. Initial profile never unlinks/replaces
 * an ownership anchor or downgrades an owned identity to bootstrap-absent.
 * The refusal check/deletion must serialize with owner bootstrap/adoption in
 * the same stable ownership domain; it cannot race creation of an owner/anchor.
 * @return COG_OK only for supported unowned legacy deletion.
 * @return COG_ERROR_NOT_FOUND if the session doesn't exist.
 */
typedef cog_result_t (*cog_store_delete_fn)(void *store, const char *id);

/**
 * @brief List all session ids in the store.
 *
 * @param[in]  store     Store instance.
 * @param[out] out_ids   Receives array of session ids (caller frees).
 * @param[out] out_count Receives number of sessions.
 * @return COG_OK on success.
 */
typedef cog_result_t (*cog_store_list_fn)(void *store,
                                           char ***out_ids,
                                           size_t *out_count);

/**
 * @brief Check if a session exists in the store.
 *
 * @param[in] store Store instance.
 * @param[in] id    Session id to check.
 * @return true if the session exists.
 */
typedef bool (*cog_store_exists_fn)(void *store, const char *id);

/* ------------------------------------------------------------------ */
/* Store dispatch table                                                */
/* ------------------------------------------------------------------ */

/**
 * @brief Session store backend dispatch table.
 *
 * Static const dispatch table — no dynamic registration. For a custom backend,
 * every void *store callback argument is exactly config.backend_context, never
 * a private cog_store_t layout. Caller constructs/destroys that context and
 * keeps it live through store_free and every guard. Builtins use their own
 * explicit store-constructor-owned context; no global custom-backend state.
 * Custom save/checkpoint callbacks obtain complete public data through
 * cog_session_snapshot_view; load/load_ex/checkpoint_load construct it through
 * cog_session_restore. Explicit sparse IDs, selected branch, ledger/audit and
 * committed high-water survive without private layout or dummy-node allocation.
 * Required save/load/append/delete_/list/exists/load_ex pointers are validated
 * before constructor effects. Fenced callbacks form one complete optional group;
 * require_owner rejects a missing member with UNSUPPORTED.
 */
typedef struct cog_store_vtable {
    const char *name;
    cog_store_save_fn save;
    cog_store_load_fn load;
    cog_store_append_fn append;
    cog_store_delete_fn delete_;
    cog_store_list_fn list;
    cog_store_exists_fn exists;
    /** Version-aware load, same error/ownership rules as cog_store_load_ex.
     * Mandatory for v2 backends; old custom tables return UNSUPPORTED until
     * upgraded rather than losing structured fields. */
    cog_result_t (*load_ex)(void *store, const char *id, cog_store_load_mode_t mode,
                            cog_session_t **out, cog_store_load_report_t *report);
    /** Optional fenced-checkpoint profile. All must exist when require_owner;
     * backend handle acquire/release is an explicit constructor pair, never
     * exposes private wrapper layout. Errors/lifetimes match public operations. */
    cog_result_t (*checkpoint_save)(void *store, const cog_session_t *session,
                                    const void *guard, cog_store_checkpoint_t *out);
    cog_result_t (*checkpoint_load)(void *store, const char *id,
                                    cog_store_checkpoint_t checkpoint,
                                    cog_store_load_mode_t mode, cog_session_t **out,
                                    cog_store_load_report_t *report);
    cog_result_t (*owner_read)(void *store, const char *id,
                               cog_store_owner_t *owner, cog_store_checkpoint_t *checkpoint);
    cog_result_t (*owner_compare_exchange)(void *store, const char *id,
                                           cog_store_owner_t expected,
                                           cog_store_owner_t next,
                                           cog_store_checkpoint_t checkpoint);
    /** Normal and recovery acquire callbacks are invoked only AFTER public
     * wrapper/bookkeeping storage is reserved. Reservation NOMEM invokes neither
     * callback and leaves public output NULL. Callback failure leaves backend
     * output NULL with no retained handle/resource; callback success returns one
     * owned handle. No fallible wrapper allocation follows successful callback,
     * so constructor rollback never relies on a possibly refused owner_release.
     * Applies identically to owner_acquire_recovery below. */
    cog_result_t (*owner_acquire)(void *store, const char *id,
                                  cog_store_owner_t expected, void **out_guard);
    /** Release an admitted backend guard; exact public owner_release lifetime.
     * With valid original context/handle, INVALID_STATE is the ONLY
     * nonconsuming refusal: keep handle and all remaining resources intact.
     * OK or any cleanup error (including IO) consumes the backend handle once;
     * perform best-effort resource teardown, never retain a retryable handle.
     * No asynchronous AGAIN ownership: a non-INVALID_STATE error is consuming.
     * Public wrapper consumes its own guard on the same result classification.
     * Consuming failure is not proof that ownership transfer/release succeeded.
     * Custom fenced backends must implement this rule; no layout/version change
     * can adapt an older retain-on-error callback automatically. */
    cog_result_t (*owner_release)(void *store, void *guard);
    /** Restricted recovery guard; same explicit ownership/locking as acquire.
     * Required with the fenced profile; never authorizes execution borrows. */
    cog_result_t (*owner_acquire_recovery)(void *store, const char *id,
                                           cog_store_owner_t expected,
                                           void **out_guard);

    /** Static bits: zero is legacy v2; CONTEXT_V3 promises exact data/bindings/
     * node associations/high-water on ALL load/save/checkpoint paths, atomic
     * with messages/ledger. Unknown bits are rejected at construction. This
     * TOOL_JOBS_V4 additionally requires CONTEXT_V3 and fenced callbacks.
     * It preserves typed job records and the call/receipt/evidence associations
     * on every path; custom implementations enforce the guarded diff and restore
     * rules documented on save/acquire. V1–V3 readers restore an empty job ledger;
     * a backend without V4 must refuse V4 data rather than discard it. This
     * layout extension requires custom backend recompilation; no binary ABI
     * compatibility with a shorter pre-extension table is promised. */
    uint64_t capabilities;
} cog_store_vtable_t;

/* ------------------------------------------------------------------ */
/* Store configuration                                                 */
/* ------------------------------------------------------------------ */

/** Maximum retained bytes per foreground tool result. The file backend additionally
 * limits all tool artifacts to 16 MiB/256 files per session and 64 MiB/1024 files
 * per store. Existing artifacts are immutable and never evicted automatically. */
#define COG_STORE_TOOL_OUTPUT_BYTES (4U * 1024U * 1024U)

/** Publish bounded result bytes atomically under a session and its assistant
 * node/zero-based call ordinal. The caller must hold its normal guard on an owned
 * session. The file backend requires an existing session checkpoint. LIMIT means
 * the retention quota is full, AGAIN means concurrent publication. Custom/null
 * backends return UNSUPPORTED. Callers publish the reference only after success. */
cog_result_t cog_store_tool_output_save(cog_store_t *store, const char *session_id,
    uint64_t assistant_node, size_t call_index, const void *data, size_t size);

/** Read a page of immutable bytes scoped to this store, session, node and ordinal.
 * The caller authorizes the session independently. Offset==size succeeds with zero
 * bytes. A zero capacity request reports total size. NOT_FOUND covers absent
 * or expired output. The data may contain NUL or invalid UTF-8. */
cog_result_t cog_store_tool_output_read(cog_store_t *store, const char *session_id,
    uint64_t assistant_node, size_t call_index, size_t offset, void *buffer,
    size_t capacity, size_t *written, size_t *total);

/** @brief Maximum input or generated media bytes per asset. */
#define COG_STORE_MEDIA_MAX_BYTES (32U * 1024U * 1024U)
/** @brief Capacity for a generated 32-character lowercase hexadecimal ID and NUL. */
#define COG_STORE_MEDIA_ID_BYTES 33U
typedef struct cog_media_writer cog_media_writer_t;

/** @brief Open a bounded, session-scoped media upload. Call on the store owner thread.
 * @param[in] store File backend with a published session, or transient null backend.
 * @param[in] session_id Independently authorized session. Owned sessions require a normal
 * live guard throughout publication. A fork within the session shares these assets.
 * @param[in] mime_type Canonical container name: image/png, image/jpeg, image/webp,
 * audio/wav, audio/mpeg, video/mp4 or video/webm. Other types return UNSUPPORTED.
 * @param[in] max_bytes Reserve between 1 and COG_STORE_MEDIA_MAX_BYTES. Quotas count
 * concurrent reservations and published assets; LIMIT means no upload was admitted.
 * @param[out] out Constructor-owned writer. Always release with cog_store_media_abort
 * before store_free. No session metadata is changed by this API.
 */
cog_result_t cog_store_media_begin(cog_store_t *store, const char *session_id,
    const char *mime_type, size_t max_bytes, cog_media_writer_t **out);

/** @brief Append a borrowed binary chunk. A chunk exceeding the reservation is rejected
 * in full with LIMIT. After IO, abort the writer. No heap growth. */
cog_result_t cog_store_media_write(cog_media_writer_t *writer, const void *data, size_t size);

/** @brief Validate the container signature and publish immutable bytes before referencing
 * them from a checkpoint. Returns PROTOCOL for empty/mismatched data. On success returns
 * the generated asset ID and actual length. Finishing again returns the same result.
 * AGAIN may be retried. File assets survive restart; null-backend assets live until
 * store_free. Unreferenced completed assets count against quota and are never evicted.
 * An asset ID is neither a path nor authorization. Codec admission belongs to the provider. */
cog_result_t cog_store_media_finish(cog_media_writer_t *writer,
    char asset_id[COG_STORE_MEDIA_ID_BYTES], size_t *byte_size);

/** @brief Release the writer and discard unpublished bytes. NULL is accepted.
 * The store remains responsible for successfully published bytes. */
void cog_store_media_abort(cog_media_writer_t *writer);

/** @brief Inspect the immutable asset header in an independently authorized session.
 * On success returns a canonical static-lifetime MIME string and exact decoded byte length.
 * Detects mismatched identity, invalid framing and truncation. Payload pages are verified
 * when read. Outputs stay unchanged on errors. */
cog_result_t cog_store_media_info(cog_store_t *store, const char *session_id,
    const char *asset_id, const char **mime_type, size_t *byte_size);

/** @brief Read an integrity-checked byte range in an independently authorized session.
 * A zero capacity query returns total length. Offset equal to total succeeds with zero
 * bytes; larger offsets return INVALID_ARG. Counts change only on success. Discard
 * destination bytes on error. Missing asset returns NOT_FOUND, damaged page PROTOCOL.
 * No allocation. Caller selects a finite capacity and owns the destination. */
cog_result_t cog_store_media_read(cog_store_t *store, const char *session_id,
    const char *asset_id, size_t offset, void *buffer, size_t capacity,
    size_t *written, size_t *total);

/**
 * @brief Configuration for a session store.
 */
typedef struct cog_store_config {
    /**
     * @brief Backend vtable. If NULL, uses the default file backend.
     */
    const cog_store_vtable_t *backend;
    /** Borrowed custom-backend state, passed verbatim to its callbacks. May be
     * NULL for a stateless custom backend. Ignored for builtin file/null tables;
     * those contexts are constructor-owned. Never freed by generic store_free. */
    void *backend_context;

    /**
     * @brief Base directory for file-based backends.
     *
     * Sessions are stored as subdirectories: <base_dir>/<session_id>/
     */
    const char *base_dir;

    /**
     * @brief Maximum number of sessions to keep.
     *
     * Zero means no count policy. At a nonzero limit a new session save
     * returns LIMIT; no stored session is silently deleted.
     */
    size_t max_sessions;

    /**
     * @brief Whether to auto-save after each exchange.
     */
    bool auto_save;

    /**
     * @brief Whether to compress stored data.
     */
    bool compress;
    /** Recover only one unterminated final JSONL record after a fully valid
     * committed prefix. Recovery may discard ONLY bytes beyond the manifest's
     * committed record count/checksum (v1: validated metadata count). A missing
     * byte/record inside that prefix always fails IO; never drop a committed
     * result or ledger intent. Default false (IO on any truncation). A malformed
     * complete line, invalid association, bad checksum/version/index metadata
     * or middle corruption always fails IO/PROTOCOL; never skip records. */
    bool recover_truncated_tail;
    /** Constructor-reserved logical snapshot and codec capacity; 0 selects
     * 16 MiB. The file journal can grow beyond this total size. An individual
     * materialized checkpoint above capacity returns LIMIT without publication. */
    size_t max_record_bytes;
    bool require_owner; /**< Same-host fenced execution profile. Legacy save/append
       consult this context's live guard and return INVALID_STATE without one;
       unguarded APIs cannot bypass ownership. A recovery-only guard permits
       only explicit reconciliation writes, never ordinary append/execution. File backend supports it; null or
       incapable custom backend returns UNSUPPORTED at construction. */
    /** Required static bits checked before backend callbacks. Unknown or
     * unsupported bits return UNSUPPORTED at construction. Instruction runtime
     * requires CONTEXT_V3 before load/adoption, preventing legacy callbacks
     * from silently stripping context before validation. */
    uint64_t required_capabilities;
} cog_store_config_t;

/* ------------------------------------------------------------------ */
/* Lifecycle                                                           */
/* ------------------------------------------------------------------ */

/**
 * @brief Create a new session store.
 *
 * @param[out] out    Uninitialised pointer; set to the new store on success.
 * @param[in]  config Configuration; may be NULL for defaults (file backend
 *                    in current directory).
 * @return COG_OK on success.
 * @return COG_ERROR_NULL_PTR if @p out is NULL.
 * @return COG_ERROR_NOMEM if allocation fails.
 *
 * @post On success, @p *out is a valid store and the caller owns it.
 * @post On failure, @p *out is NULL and no resources are held.
 *
 * Threading: not thread-safe.
 */
cog_result_t cog_store_new(cog_store_t **out,
                            const cog_store_config_t *config);

/**
 * @brief Destroy a session store.
 *
 * @param[in,out] store Store to destroy; may be NULL (no-op).
 * @pre All owner guards have been released and every guard borrower/execution
 * is drained and destroyed. Guards retain this context/backend lifetime; free
 * never invalidates a live guard or implicitly releases its ownership anchor.
 *
 * @post All resources held by @p store are released.
 *
 * Threading: not thread-safe.
 */
void cog_store_free(cog_store_t *store);

/* ------------------------------------------------------------------ */
/* Operations (dispatch to backend)                                    */
/* ------------------------------------------------------------------ */

/**
 * @brief Durably publish a complete session generation.
 *
 * All structured messages, opaque byte lengths/bytes, usage availability and
 * tool ledger are saved together. The file backend appends and syncs one
 * transaction, atomically publishes a generation manifest, then syncs the
 * directory. Readers observe the complete old or complete new generation.
 * Replacing nodes/index separately
 * without an atomic generation commit is insufficient. Save failure before
 * publication leaves the old generation; a failed final durability sync returns
 * IO and caller treats effects as uncertain, never authorizing tool execution.
 * No credential/raw authorization bytes may be persisted. In require_owner
 * mode this context MUST hold the live matching session guard; otherwise
 * INVALID_STATE, including legacy save/append and auto-save paths. Normal saves
 * preserve current owner and advance immutable checkpoint generation.
 * Every normal save/append (including backend and auto-save paths) compares
 * against the validated locked committed generation before publication. Preserve
 * each committed identified call, its session/assistant/node/ancestor binding,
 * call ID/name/arguments/opaque data, associated result and all prior audit
 * evidence; no removal, rebinding, result replacement or identity high-water
 * rollback. This is authoritative even for a newly constructed replacement
 * session using the same ID, or after local discard/reset. New node IDs must be
 * beyond the committed high-water; unchanged existing identities remain bound.
 * Context records/bindings and node binding identities are also immutable:
 * no removal, byte replacement, association rewrite, ID reuse or high-water
 * rollback. New IDs exceed committed high-water. Recovery guards cannot add
 * contexts/bindings or change the selected cursor; reconciliation results
 * inherit their identified assistant binding. Ordinary publication may select
 * a safe historical branch or append a valid idle revision after all proposed
 * groups close. When a previously committed unresolved group remains unresolved,
 * no new binding or selected-cursor change is permitted. Publishing before a
 * new group is proposed, or after the old group fully closes, remains valid
 * when all snapshot associations validate. All changes belong to one generation.
 * Public save/append/checkpoint reject UNSUPPORTED BEFORE backend callbacks if
 * any context records/bindings/high-water/cursor/node bindings exist but backend
 * lacks CONTEXT_V3, regardless of configured required_capabilities. Failed or
 * uncertain save grants no use of the new context.
 * A nonempty job ledger requires a TOOL_JOBS_V4 backend and a live
 * matching guard; reject UNSUPPORTED before invoking an incapable backend.
 * Commit job edges through ordinary save, atomically with launch call/result
 * changes in the same generation. Preserve all committed jobs, their identity,
 * launch association, existing receipt and terminal data/evidence. Compare
 * legal transitions under the lock; pending job intent on restored data never
 * grants permission to accept a receipt or effect. Constructor reservations
 * must preserve space for admitted jobs' terminal data in the store codec,
 * independently of later foreground messages. Under the live owner, ACCEPTED
 * alone does not restrict ordinary append/send; INDETERMINATE blocks admission.
 * Handoff checkpoint and owner transfer require no INTENT/ACCEPTED job plus
 * no unresolved effects; recovery epoch changes after fencing remain possible.
 * Only documented monotonic ledger transitions are allowed: PROPOSED->STARTED/
 * DENIED and STARTED->SUCCEEDED/FAILED/CANCELLED/INDETERMINATE, with valid
 * associated results; final outcomes/results are immutable. Only a recovery
 * guard may close INDETERMINATE through reconcile_tool. Append unrelated work
 * only when session execution/associations are safe; INDETERMINATE immediately
 * halts new model/tool/child/input admission even under an already held guard.
 * Known or uncertain publication failure never makes prior intent/evidence
 * erasable. Reject invariant violations INVALID_STATE/PROTOCOL without publishing.
 * A context
 * without require_owner cannot modify any already-owned session (INVALID_STATE).
 *
 * @param[in] store   Store instance.
 * @param[in] session Session to save.
 * @return COG_OK; NULL_PTR; NOMEM for backend setup; LIMIT; IO; PROTOCOL for
 * invalid session associations; UNSUPPORTED for backend version/capabilities.
 * @note Runtime Cog work uses constructor storage, no implicit buffer growth.
 * Threading: not thread-safe.
 */
cog_result_t cog_store_save(cog_store_t *store,
                             const cog_session_t *session);

/**
 * @brief Load a replay-safe session, equivalent to load_ex(REPLAY).
 *
 * Unsafe legacy tool identity fails UNSUPPORTED with *out=NULL. Outstanding
 * STARTED entries become INDETERMINATE in memory; never rerun. The caller
 * inspects/reconciles them before continuation; ordinary history building fails.
 * V4 restore projects job INTENT/ACCEPTED to INDETERMINATE before granting
 * replay; REPLAY refuses such a snapshot. INSPECT exposes the projected job
 * and any unchanged receipt; no live handles are reconstructed.
 *
 * @param[in]  store Store instance.
 * @param[in]  id    Session id to load.
 * @param[out] out   Receives the loaded session.
 * @return COG_OK on success.
 * @return COG_ERROR_NOT_FOUND if the session doesn't exist.
 *
 * Threading: not thread-safe.
 */
cog_result_t cog_store_load(cog_store_t *store,
                             const char *id,
                             cog_session_t **out);

/**
 * @brief Version-aware load with explicit recovery/inspection evidence.
 * @param[in,out] store Store; single owner thread, no concurrent writer.
 * @param[in] id Nonempty session ID (no traversal/separators).
 * @param[in] mode REPLAY rejects unsafe legacy tool records; INSPECT loads them
 * with report.replay_safe=false and disables send/tool history reconstruction.
 * @param[out] out Owned session, matched by cog_session_free; NULL on failure.
 * @param[out] report Required evidence; unchanged on failure.
 * @return COG_OK; NULL_PTR; INVALID_ARG; NOT_FOUND; UNSUPPORTED for version or
 * unsafe legacy REPLAY migration; INDETERMINATE for V4 job uncertainty; LIMIT/NOMEM; IO/PROTOCOL for corruption. Missing
 * index may be rebuilt from the validated log in reserved workspace; a corrupt
 * authoritative generation is never silently replaced with another branch.
 * @note REPLAY validates that all unresolved tool/result state lies on the
 * one active path; off-active unresolved state fails PROTOCOL, never silent
 * branch selection or dropped evidence. INSPECT grants no execution/recovery
 * bypass. Recovery is enabled only by recover_truncated_tail; no disk writes.
 * V4 load projects persisted INTENT/ACCEPTED jobs to INDETERMINATE. Reject
 * off-path unresolved jobs with PROTOCOL. REPLAY fails INDETERMINATE; INSPECT
 * retains read-only evidence, including receipts, and counts uncertainty
 * in indeterminate_jobs. No process handles can be restored.
 * Exact opaque data and call associations survive save/load/fork round trips.
 */
cog_result_t cog_store_load_ex(cog_store_t *store, const char *id,
                               cog_store_load_mode_t mode, cog_session_t **out,
                               cog_store_load_report_t *report);

/**
 * @brief Commit one node and its execution ledger without replaying effects.
 *
 * Uses the same durable generation transaction as save; cannot expose a result
 * without its final ledger state. Existing-node/ledger updates require save.
 * A v1 store must first be explicitly saved; until then append returns UNSUPPORTED.
 *
 * @param[in] store   Store instance.
 * @param[in] session Session containing the node.
 * @param[in] node    Node to append.
 * @return COG_OK on success.
 *
 * Threading: not thread-safe.
 */
cog_result_t cog_store_append(cog_store_t *store,
                               const cog_session_t *session,
                               const cog_session_node_t *node);

/**
 * @brief Delete a session.
 *
 * @param[in] store Store instance.
 * @param[in] id    Session id to delete.
 * @return COG_ERROR_UNSUPPORTED for any durable owner record or ownership lock
 * anchor, including after all guards release. This rule also binds delete_;
 * require_owner=false cannot bypass it. Initial profile never unlinks/replaces
 * an ownership anchor or downgrades an owned identity to bootstrap-absent.
 * The refusal check/deletion must serialize with owner bootstrap/adoption in
 * the same stable ownership domain; it cannot race creation of an owner/anchor.
 * @return COG_OK only for supported unowned legacy deletion.
 * @return COG_ERROR_NOT_FOUND if the session doesn't exist.
 *
 * Threading: not thread-safe.
 */
cog_result_t cog_store_delete(cog_store_t *store, const char *id);

/**
 * @brief List all session ids.
 *
 * @param[in]  store     Store instance.
 * @param[out] out_ids   Receives array of session ids.
 * @param[out] out_count Receives number of sessions.
 * @return COG_OK on success.
 *
 * @note The caller must free each id string and the array.
 *
 * Threading: not thread-safe.
 */
cog_result_t cog_store_list(cog_store_t *store,
                             char ***out_ids,
                             size_t *out_count);

/**
 * @brief List session IDs for a frontend with a caller-specified count bound.
 * @param[in,out] store Store used on its owning thread.
 * @param[in] max_count Maximum number of IDs to return. Zero permits no IDs.
 * @param[out] out_ids Sorted caller-owned strings and array, as in cog_store_list.
 * @param[out] out_count Number of IDs.
 * @return OK, NULL_PTR, LIMIT when the scan exceeds max_count, AGAIN if
 * the allocated array fills first after growth between scans, IO, NOMEM,
 * or UNSUPPORTED for custom backends (their list callback has no count limit).
 * The file backend checks the count before allocating. The in-memory null
 * backend returns an empty list. No partial listing escapes on error.
 * Provided output slots are reset to NULL and zero before validation.
 * This read-only listing grants no ownership. An ID can cease to be available
 * or have no committed checkpoint when subsequently inspected.
 */
cog_result_t cog_store_history_list(cog_store_t *store, size_t max_count,
                                   char ***out_ids, size_t *out_count);

/**
 * @brief Load the session tree from a committed checkpoint for display.
 * @param[in,out] store Store used on its owning thread.
 * @param[in] id Session ID.
 * @param[out] out Owned session copy, freed with cog_session_free. Borrow its
 * nodes, selected path, and context history via cog_session_snapshot_view.
 * @param[out] report Inspection evidence including the exact nonzero
 * checkpoint generation, replay safety and unresolved tool/job counts.
 * @return OK, NULL_PTR, INVALID_ARG, OVERFLOW, NOT_FOUND when no generation
 * is published, or the underlying inspection errors, including LIMIT, IO,
 * PROTOCOL and UNSUPPORTED. Out is NULL and report unchanged on failure.
 * The file backend reads one published manifest and loads that exact
 * generation within its configured checkpoint capacity. Fenced custom
 * backends use their owner_read and exact checkpoint inspection callbacks.
 * A separate context may publish a newer generation during the read.
 * No guard, draft recovery, disk write, or provider or tool work is performed.
 * An owner-only reservation and generation-zero legacy history are not
 * committed checkpoints for this API.
 */
cog_result_t cog_store_history_load(cog_store_t *store, const char *id,
                                   cog_session_t **out, cog_store_load_report_t *report);

/** @brief Read file-store timestamps in Unix milliseconds for a committed head.
 * Creation is the session directory birth time (zero on filesystems which do
 * not record it). Update is the publication time of the observed manifest,
 * including ownership and draft changes. A different head yields AGAIN.
 * Other backends return UNSUPPORTED. Both outputs are unchanged on failure.
 */
cog_result_t cog_store_history_times(cog_store_t *store, const char *id, uint64_t generation,
                                     uint64_t *created_ms, uint64_t *updated_ms);

/**
 * @brief Check if a session exists.
 *
 * @param[in] store Store instance.
 * @param[in] id    Session id to check.
 * @return true if the session exists.
 *
 * Threading: not thread-safe.
 */
bool cog_store_exists(cog_store_t *store, const char *id);

/**
 * @brief Return true if the store is configured to auto-save.
 *
 * @param[in] store Store to query; may be NULL.
 * @return true if @p store is non-NULL and its auto_save flag is enabled;
 *         false otherwise.
 *
 * Threading: not thread-safe.
 */
bool cog_store_auto_save(const cog_store_t *store);

/**
 * @brief Save an exact immutable checkpoint under a live matching owner guard.
 * @param[in,out] store Store with require_owner enabled.
 * @param[in] session Quiescent complete replay-safe session, no active handles
 * or unresolved effects. @param[in] guard Live guard for this session/context.
 * @param[out] checkpoint Exact newly committed generation, unchanged on failure.
 * @return OK; NULL_PTR; INVALID_STATE stale/mismatched guard; INDETERMINATE
 * unresolved effects; LIMIT/IO/UNSUPPORTED. Same generation durability rules
 * as save; failure never authorizes activation or rollback based on assumption.
 * @note Guard remains held on return; no runtime workspace growth.
 */
cog_result_t cog_store_checkpoint_save(cog_store_t *store,
                                        const cog_session_t *session,
                                        const cog_store_owner_guard_t *guard,
                                        cog_store_checkpoint_t *checkpoint);
/**
 * @brief Load exactly one immutable checkpoint; never substitute latest.
 * @param[in,out] store Store. @param[in] id Session ID.
 * @param[in] checkpoint Nonzero generation. @param[in] mode REPLAY/INSPECT.
 * @param[out] out Owned session, NULL on failure. @param[out] report Load facts.
 * @return Same load_ex errors, NOT_FOUND for absent generation/zero token;
 * no disk writes, activation, effects or ordinary replay of unresolved history.
 * @note Target loads STAGED while source is quiescent; exact bytes/ledger checked.
 * V4 uses the same uncertainty projection/refusal and report as load_ex.
 */
cog_result_t cog_store_checkpoint_load(cog_store_t *store, const char *id,
                                        cog_store_checkpoint_t checkpoint,
                                        cog_store_load_mode_t mode,
                                        cog_session_t **out,
                                        cog_store_load_report_t *report);
/**
 * @brief Read committed owner/checkpoint for diagnostics, not an activation grant.
 * @param[in,out] store Store. @param[in] id Session ID.
 * @param[out] owner Current tuple. @param[out] checkpoint Latest immutable data.
 * @return OK (both zero if absent); NULL_PTR; IO; PROTOCOL; UNSUPPORTED.
 * Outputs unchanged on failure. Owner publication and checkpoint are one
 * checksummed/fsynced local manifest; corrupt state never resets to absent.
 */
cog_result_t cog_store_owner_read(cog_store_t *store, const char *id,
                                   cog_store_owner_t *owner,
                                   cog_store_checkpoint_t *checkpoint);
/**
 * @brief Durably compare/exchange quiescent ownership, never execute a task.
 * @param[in,out] store Store. @param[in] id Session ID.
 * @param[in] expected Exact old tuple (0,0 only for bootstrap).
 * @param[in] next Nonzero instance and epoch=expected.epoch+1, no wrap.
 * @param[in] checkpoint MUST equal current committed data generation; no rollback.
 * @return OK; AGAIN while any guard owns the same-host session lock;
 * INVALID_STATE stale owner/checkpoint; NULL_PTR; INVALID_ARG; UNSUPPORTED;
 * INDETERMINATE on uncertain publish/fsync; IO on known prepublication failure.
 * CAS takes the same exclusive independent-open-description lock as acquire,
 * atomically/fsyncs owner+checkpoint manifest, then releases it. Bootstrap
 * (absent->epoch1,checkpoint0) only when no owner/data exists. An existing
 * unowned structured checkpoint may be adopted at epoch1 only when its exact current
 * token is supplied, replay-safe data validates and all old writers are quiescent.
 * v1 must first be explicitly saved unowned. Load alone never rewrites it.
 * All new-profile file save/append operations take this same session lock,
 * including unowned contexts; an unguarded context cannot modify owned data.
 * Identical retries
 * whose next+checkpoint are already committed revalidate/fsync before OK.
 * @note Source stops new work, drains/reaps, checkpoints, then releases its guard
 * and remains frozen BEFORE CAS. Target is inactive until it acquires next guard.
 * Aborting a prepared handoff resumes source only through a NEW epoch, including
 * same-instance return. Crash recovery may admit a fresh incarnation against
 * the exact latest generation only after old owned processes are fenced/reaped;
 * crashed STARTED/INDETERMINATE effect uncertainty then permits only
 * owner_acquire_recovery, never execution. Coherent PROPOSED remains eligible
 * for ordinary ownership and its explicit current policy/denial phase.
 * Uncertain IO never permits either side to guess or undo.
 */
cog_result_t cog_store_owner_compare_exchange(cog_store_t *store, const char *id,
                                               cog_store_owner_t expected,
                                               cog_store_owner_t next,
                                               cog_store_checkpoint_t checkpoint);
/**
 * @brief Explicit execution-guard constructor after durable owner admission.
 * @param[in,out] store Store requiring ownership. @param[in] id Session ID.
 * @param[in] expected Current admitted process-incarnation owner tuple.
 * @param[out] out_guard Owned guard, NULL on failure; match owner_release.
 * @return OK; AGAIN lock busy; INVALID_STATE stale owner; INDETERMINATE if
 * crashed STARTED/INDETERMINATE effect intent or uncertain manifest durability;
 * NOMEM/IO;
 * NULL_PTR; UNSUPPORTED absent independent-open-description locking/backend.
 * @post Reserve public wrapper/bookkeeping BEFORE invoking a custom normal or
 * recovery acquire callback. Reservation failure returns NOMEM, output NULL,
 * and invokes no backend acquire/release callback. Backend failure retains no
 * backend handle and leaves output NULL; release only the reserved wrapper.
 * After backend success, wrapping/linking/output publication cannot fail or
 * allocate, and does not call owner_release as a rollback mechanism.
 * @note Acquisition validates/fsync-confirms durable owner and current ledger
 * UNDER the lock. Coherent PROPOSED calls are proven unstarted and do not
 * require a recovery guard: ordinary ownership may resume their explicit policy
 * admission/denial on the same active path, while unrelated model/user/branch
 * work remains blocked. A loaded STARTED call instead becomes INDETERMINATE.
 * Owner_read alone never grants activation. Guard uses Linux
 * flock/OFD-style independently opened locks so two contexts in one process
 * also contend; no process-global lock table or process-scoped fcntl shortcut.
 * No lock descriptor inheritance into commands/aux cores: CLOEXEC and explicit
 * close in fork child. The OS releases it on owner death. Restart first fences/
 * reaps prior owned processes; unverified child effects remain INDETERMINATE,
 * never automatic failover/replay. A new incarnation requires a fresh epoch.
 * Unresolved job INTENT/ACCEPTED/INDETERMINATE data also refuses normal
 * acquisition, even if its launch call and result are terminal.
 * Unresolved intent is inspectable/reconcilable only through the explicitly
 * restricted owner_acquire_recovery path, never an automatic mode downgrade.
 */
cog_result_t cog_store_owner_acquire(cog_store_t *store, const char *id,
                                      cog_store_owner_t expected,
                                      cog_store_owner_guard_t **out_guard);
/**
 * @brief Acquire the exclusive lock for explicit recovery, never execution.
 * @param[in,out] store Fenced-profile context; one owner thread.
 * @param[in] id Session ID with a coherent structured generation.
 * @param[in] expected Newly admitted current incarnation/epoch after old owned
 * process groups are fenced/reaped; never impersonate the dead incarnation.
 * @param[out] out_guard Owned recovery guard, NULL on failure; release normally.
 * @post Same pre-callback wrapper reservation and no-fallible-post-success
 * publication as owner_acquire; failure exposes no partial guard or ownership.
 * @return OK; AGAIN lock busy; INVALID_STATE stale tuple/no recovery needed;
 * NULL_PTR; NOMEM; IO; PROTOCOL corrupt authoritative data; UNSUPPORTED backend.
 * @note Takes the same independently opened lock and durably confirms owner as
 * ordinary acquire, but may hold unresolved ledger entries. It grants no model,
 * tool, child or input admission; guard_borrow fails INVALID_STATE. The only
 * permitted save changes are atomic reconcile_tool results/final states plus
 * their audit evidence; V4 permits explicit job reconciliations with the
 * same process fencing precondition. When a receipt exists, only job
 * terminal data/evidence may change; without one, atomically close the
 * matching indeterminate launch. Restore normalization is allowed without
 * approximating an outcome. Existing message bytes/node identity/parentage/opaque/
 * usage stay unchanged (only matching new result nodes may be appended), and
 * no new user/assistant/tool-call work may be added. save validates this monotonic
 * diff against the locked generation; conservative restored STARTED->
 * INDETERMINATE audit normalization is also permitted. Larger explicit
 * constructor reservations do not alter logical history and are allowed so a
 * valid recovery is not trapped by old max_nodes/payload limits. No in-place
 * growth; append/checkpoint_save refuse this guard.
 * After every unresolved entry is explicitly closed and save succeeds, release
 * recovery guard, CAS to a NEW epoch with the exact resulting checkpoint, then
 * ordinary acquire may grant execution. Failed save retains recovery ownership;
 * a crash repeats recovery without executing the call or forgetting uncertainty.
 */
cog_result_t cog_store_owner_acquire_recovery(cog_store_t *store, const char *id,
                                               cog_store_owner_t expected,
                                               cog_store_owner_guard_t **out_guard);

/**
 * @brief Borrow a live guard for one bounded execution constructor.
 * @param[in,out] guard Live owner guard. @param[in] session_id Matching ID.
 * @return OK; NULL_PTR; INVALID_STATE wrong session/inactive/recovery-only; LIMIT count overflow.
 * @note Owner thread, no allocation. Pair each success with guard_return after
 * execution is prepared/terminal and destroyed. Release refuses any borrowers.
 */
cog_result_t cog_store_owner_guard_borrow(cog_store_owner_guard_t *guard,
                                          const char *session_id);
/** @brief Return a constructor borrow after owned execution is drained/destroyed.
 * @param[in,out] guard Live guard. @return OK; NULL_PTR; INVALID_STATE unbalanced.
 * @note Owner thread; never releases the actual ownership lock. */
cog_result_t cog_store_owner_guard_return(cog_store_owner_guard_t *guard);
/** @brief Query whether a context requires fenced execution.
 * @param[in] store Context or NULL. @return true only when require_owner enabled.
 * @note Owner thread; no allocation or activation grant. */
bool cog_store_requires_owner(const cog_store_t *store);
/**
 * @brief Release/free one execution guard after quiescing every borrower.
 * @param[in,out] guard NULL is OK; live guard owned by caller.
 * @return OK consumes the live guard; INVALID_STATE is a nonconsuming refusal
 * while still borrowed or backend cannot accept release; IO or another backend
 * cleanup error consumes the guard while preserving the actual error.
 * @pre NonNULL guard is a live owned handle from the matching constructor.
 * No provider/tool/child execution remains; source stays application-frozen
 * after release until a new durable epoch and guard are acquired.
 * @post NULL is an OK no-op. For a valid nonNULL guard, every return except
 * INVALID_STATE ends BOTH public wrapper and backend-handle lifetimes. Caller
 * must clear its alias and never retry/borrow/return/free that consumed handle.
 * INVALID_STATE leaves the guard usable only under its existing authority and
 * lifetime: return outstanding borrows before another release attempt. No
 * cleanup resource is consumed on this refusal. Store outlives its live guards.
 * A consuming error is not successful lock-release or handoff evidence. Keep
 * the error and application frozen; do not advance CAS, thaw or replay work.
 * @note Owner thread; no allocation, implicit handoff, rollback, task retry or
 * peer wait. File and custom fenced backends obey the same ownership rule.
 */
cog_result_t cog_store_owner_release(cog_store_owner_guard_t *guard);

/** @brief Whether this store supports guarded streaming drafts.
 * Currently available with the owned builtin file backend. */
bool cog_store_stream_drafts(const cog_store_t *store);

/** @brief Append and sync a new span of accepted visible assistant text.
 *
 * The normal owner guard must match the current committed active parent.
 * Offset is the prior acknowledged byte count for that parent, initially
 * zero. Text is nonempty, complete UTF-8 without NUL. Success durably
 * publishes the longer draft without advancing the checkpoint generation.
 * A failed append cannot rewrite any previously published text. After an
 * uncertain publication, recover under a fresh guard or complete a durable
 * session save. Draft bytes carry no calls, effects or provider continuation.
 */
cog_result_t cog_store_stream_append(cog_store_owner_guard_t *guard, uint64_t parent,
    size_t offset, const char *text, size_t length);

/** @brief Copy a durably published draft under the normal owner guard.
 *
 * The active parent is the same committed node required by stream_append.
 * Returns NOT_FOUND when no draft is published and LIMIT when the caller
 * buffer cannot fit the prefix and a NUL terminator. Output changes only
 * on success. This call never alters immutable checkpoints or admits replay.
 * A later session save that advances the active node or its context removes
 * the draft reference in the same manifest publication.
 */
cog_result_t cog_store_stream_read(cog_store_owner_guard_t *guard, uint64_t parent,
    char *text, size_t capacity, size_t *length);

/* ------------------------------------------------------------------ */
/* Built-in backends                                                   */
/* ------------------------------------------------------------------ */

/**
 * @brief File-based backend (default).
 *
 * Stores sessions as directories containing:
 *   - meta.json: session metadata (id, created_at, model, provider)
 *   - nodes.jsonl: append-only node log
 *   - index.bin: node_id → offset index for fast lookups
 *
 * The names above describe the legacy v1 layout. Legacy v2–v4 snapshot files
 * remain readable at their original tokens. A save starts or appends to a
 * journal, and the atomic manifest authorizes its committed prefix. A retry
 * may discard bytes beyond that prefix under the exclusive writer lock.
 * Committed records are never rewritten. Compression is unsupported.
 * This backend is always available.
 */
extern const cog_store_vtable_t cog_store_file_backend;

/**
 * @brief Null backend (no persistence).
 *
 * Useful for testing or when persistence is not needed.
 * Non-durable inspection/test backend. It cannot satisfy a durable STARTED
 * precondition; save/append return UNSUPPORTED instead of a false durable OK.
 * Loading nonexistent data returns NOT_FOUND; listing is empty.
 */
extern const cog_store_vtable_t cog_store_null_backend;

#ifdef __cplusplus
}
#endif

#endif /* COG_SESSION_STORE_H */
