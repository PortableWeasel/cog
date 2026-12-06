#include <cog/turn_event.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

cog_result_t cog_turn_event_message(const cog_turn_event_t *event,
    char name[COG_TURN_EVENT_NAME_BYTES], cog_message_t *message)
{
    if (event == NULL || name == NULL || message == NULL) return COG_ERROR_NULL_PTR;
    if (event->kind < COG_TURN_USER || event->kind > COG_TURN_CHILD_RESULT ||
        event->ordinal == 0U || (event->kind == COG_TURN_USER) != (event->source_id == 0U) ||
        (event->kind == COG_TURN_JOB_RESULT && event->ordinal != 1U) ||
        (!event->text_bytes && !event->part_count) ||
        (event->part_count && event->kind != COG_TURN_USER)) return COG_ERROR_INVALID_ARG;

    cog_message_t view = {.role = COG_MESSAGE_ROLE_USER, .content = event->text,
                          .content_len = event->text_bytes, .parts = event->parts,
                          .part_count = event->part_count, .requested_outputs = event->requested_outputs};
    cog_result_t rc = cog_message_validate(&view);
    if (rc != COG_OK) return rc;
    char label[COG_TURN_EVENT_NAME_BYTES] = "";
    if (event->kind != COG_TURN_USER) {
        int count;
        if (event->kind == COG_TURN_JOB_RESULT)
            count = snprintf(label, sizeof(label), "job-%016" PRIx64, event->source_id);
        else
            count = snprintf(label, sizeof(label), "child-%" PRIu64 "-%s", event->source_id,
                event->kind == COG_TURN_CHILD_RESULT ? "result" : "message");
        if (count < 0 || (size_t)count >= sizeof(label)) return COG_ERROR_LIMIT;
        view.name = name;
    }
    memcpy(name, label, strlen(label) + 1U);
    *message = view;
    return COG_OK;
}
