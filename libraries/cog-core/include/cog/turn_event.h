/** @file turn_event.h
 * @brief Provider-facing representation of inputs admitted to a parent turn.
 *
 * The runtime owner serializes user submissions, job completions and child
 * deliveries. Within one step, service jobs before child ingress and preserve
 * transport dequeue order. A successful admission copies bounded UTF-8 text,
 * pins its destination branch and assigns the next nonzero session sequence.
 * Capacity exhaustion returns AGAIN without accepting or acknowledging input.
 * A repeated (branch, kind, source_id, ordinal) with identical bytes retains
 * its sequence; conflicting bytes return PROTOCOL. Retain deduplication keys
 * after delivery. IDs and sequences never wrap.
 *
 * When idle, or after the active stream and required correlated tool replies
 * complete, seal all ready inputs through the current sequence in one batch.
 * Commit all entries in that order with the dispatch marker before sending.
 * Further admissions belong to a later request. Store failure sends nothing.
 * Ambiguous sends require recovery. Cancelled or failed streams require an
 * explicit safe continuation. Fork preserves committed prefixes and leaves
 * pending inputs on their original branch. See docs/scenarios/ordered-parent-turns.md.
 */
#ifndef COG_TURN_EVENT_H
#define COG_TURN_EVENT_H
#include <cog/message.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef enum cog_turn_event_kind {
    COG_TURN_USER = 0,
    COG_TURN_JOB_RESULT,
    COG_TURN_CHILD_MESSAGE,
    COG_TURN_CHILD_RESULT
} cog_turn_event_kind_t;

/** @brief Source identity belongs to the authenticated producer.
 * User source_id is zero. Job and child IDs are nonzero session-local IDs.
 * Ordinal starts at one; a job has a single result. Text is borrowed.
 */
typedef struct cog_turn_event {
    cog_turn_event_kind_t kind;
    uint64_t source_id;
    uint64_t ordinal;
    const char *text;
    size_t text_bytes;
    /** A USER admission can instead carry ordered content. The session copies
     * all referenced metadata and the output selection before returning. */
    const cog_message_part_t *parts;
    size_t part_count;
    uint32_t requested_outputs;
} cog_turn_event_t;

/** @brief Project one event as a USER message. Human input is unnamed.
 * A job uses job-<16 lowercase hex>; a child uses child-<decimal ID> with
 * -message or -result suffix. TOOL stays reserved for correlated calls.
 * Text borrows event storage and the name borrows caller-provided storage.
 * NULL_PTR for missing arguments, INVALID_ARG for invalid identity or text.
 * Outputs are unchanged on error. No allocation or owner mutation.
 */
#define COG_TURN_EVENT_NAME_BYTES 40U
cog_result_t cog_turn_event_message(const cog_turn_event_t *event,
    char name[COG_TURN_EVENT_NAME_BYTES], cog_message_t *message);

#ifdef __cplusplus
}
#endif
#endif /* COG_TURN_EVENT_H */
