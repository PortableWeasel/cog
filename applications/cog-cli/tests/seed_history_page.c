/** Seed an ordinary CLI checkpoint close to its resident limit; inspect it via the public API. */
#include <cog/session_pages.h>
#include <cog/session_summary.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(cog_result_t result, int line)
{
    if (result != COG_OK) {
        (void)fprintf(stderr, "page fixture line %d: result %d\n", line, result);
        exit(1);
    }
}
#define CHECK(op) check((op), __LINE__)

static void count_pages(cog_store_t *store)
{
    cog_store_checkpoint_t cursor = {0};
    size_t count = 0;
    for (;;) {
        cog_session_t *page = NULL;
        cog_result_t rc = cog_store_previous_page(store, "root", cursor, &page, &cursor);
        if (rc == COG_ERROR_NOT_FOUND) break;
        CHECK(rc);
        ++count;
        cog_session_free(page);
    }
    (void)printf("%zu\n", count);
}

static void seed(cog_store_t *store, bool dense_summaries)
{
    cog_store_owner_t owner;
    cog_store_checkpoint_t checkpoint;
    CHECK(cog_store_owner_read(store, "root", &owner, &checkpoint));
    cog_store_owner_t next = {owner.epoch + 1U, owner.instance_id == 132U ? 133U : 132U};
    CHECK(cog_store_owner_compare_exchange(store, "root", owner, next, checkpoint));
    cog_store_owner_guard_t *guard = NULL;
    CHECK(cog_store_owner_acquire(store, "root", next, &guard));

    cog_session_config_t config = {.id="root", .max_nodes=1024U, .max_payload_bytes=4U*1024U*1024U,
        .max_contexts=144U, .max_context_bytes=512U*1024U, .max_context_bindings=32U, .max_turn_events=1024U};
    cog_session_t *session = NULL;
    cog_session_snapshot_t view = {0};
    if (checkpoint.generation) {
        cog_session_t *loaded = NULL;
        cog_store_load_report_t report;
        CHECK(cog_store_load_ex(store, "root", COG_STORE_LOAD_REPLAY, &loaded, &report));
        CHECK(cog_session_snapshot_view(loaded, &view));
        CHECK(cog_session_restore(&session, &config, &view));
        cog_session_free(loaded);
    } else CHECK(cog_session_new(&session, &config));

    cog_session_summary_t previous = {0};
    cog_result_t rc = cog_session_summary_view(session, NULL, &previous);
    if (rc != COG_ERROR_NOT_FOUND) CHECK(rc);
    uint64_t last = 0;
    size_t cutoff = dense_summaries ? 196U : 796U;
    for (size_t i = view.node_count; i < cutoff + 6U; ++i) {
        char text[64];
        uint64_t id = view.node_id_high_water + 1U + (i - view.node_count);
        int bytes = snprintf(text, sizeof(text), i % 2U ? "answer-%" PRIu64 : "question-%" PRIu64, id);
        if (bytes < 0 || (size_t)bytes >= sizeof(text)) exit(1);
        cog_message_t message = {.role=i % 2U ? COG_MESSAGE_ROLE_ASSISTANT : COG_MESSAGE_ROLE_USER,
                                 .content=text, .content_len=(size_t)bytes};
        cog_session_node_t *node = NULL;
        CHECK(cog_session_append(session, &message, &node));
        if (dense_summaries && i % 2U && i + 1U < cutoff) {
            cog_session_summary_t entry = {.previous_id=previous.summary_id, .first_node_id=1U,
                .last_node_id=id, .message_count=i+1U, .text="Covered.", .text_bytes=8U};
            CHECK(cog_session_summary_add(session, &entry));
            CHECK(cog_session_summary_view(session, NULL, &previous));
        }
        if (i + 1U == cutoff) last = cog_node_data(node)->node_id;
    }
    static const char summary[] = "Previously summarized decisions.";
    cog_session_summary_t record = {.previous_id=previous.summary_id,
        .first_node_id=previous.summary_id ? previous.first_node_id : 1U, .last_node_id=last,
        .message_count=dense_summaries ? cutoff : previous.message_count + (cutoff - view.node_count),
        .text=summary, .text_bytes=sizeof(summary)-1U};
    CHECK(cog_session_summary_add(session, &record));
    CHECK(cog_store_save(store, session));
    CHECK(cog_store_owner_release(guard));
    cog_session_free(session);
}

int main(int argc, char **argv)
{
    if (argc != 3) return 2;
    cog_store_t *store = NULL;
    cog_store_config_t config = {.base_dir=argv[1], .require_owner=true, .max_record_bytes=8U*1024U*1024U};
    CHECK(cog_store_new(&store, &config));
    if (!strcmp(argv[2], "inspect")) count_pages(store);
    else if (!strcmp(argv[2], "seed")) seed(store, false);
    else if (!strcmp(argv[2], "dense")) seed(store, true);
    else return 2;
    cog_store_free(store);
    return 0;
}
