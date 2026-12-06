/** @file test_session_codec.c @brief Explicit persistence wire boundary tests. */
#define _POSIX_C_SOURCE 200809L
#include "session_store_codec.h"
#include "session_internal.h"
#include <stdint.h>
#include <stdalign.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { \
    (void)fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); abort(); \
    } } while (0)

static void test_v2(void)
{
    cog_session_t *s = NULL, *loaded = NULL;
    const cog_session_config_t cfg = {.id = "codec", .max_nodes = 8U,
        .max_payload_bytes = 16384U, .max_tool_calls_per_message = 2U};
    CHECK(cog_session_new(&s, &cfg) == COG_OK);
    const unsigned char opaque_data[] = {0U, 255U, 3U, 0U};
    const cog_message_opaque_t opaque = {"provider", "version1", opaque_data, sizeof(opaque_data)};
    const cog_message_tool_call_t calls[] = {{"call", "write", "{}", 2U}};
    const cog_message_t assistant = {.role = COG_MESSAGE_ROLE_ASSISTANT, .content = "display", .content_len = 7U,
        .tool_calls = calls, .tool_call_count = 1U, .opaque = &opaque, .opaque_count = 1U,
        .usage = {.tokens_known = true, .input_tokens = 123U, .output_tokens = 31U,
            .cost_known = true, .cost = 0.25, .currency = "USD"}};
    cog_session_node_t *a;
    CHECK(cog_session_append(s, &assistant, &a) == COG_OK);
    CHECK(cog_session_tool_transition(s, a, "call", COG_TOOL_EXECUTION_PROPOSED, COG_TOOL_EXECUTION_STARTED) == COG_OK);
    cog_session_snapshot_t snapshot;
    CHECK(cog_session_snapshot_view(s, &snapshot) == COG_OK);
    unsigned char data[16384], scratch[16384], second[16384];
    size_t size = 0U, size2 = 0U;
    CHECK(cog_store_codec_encode(&snapshot, data, sizeof(data), &size) == COG_OK);
    CHECK(memcmp(data, "COGSNAP2", 8U) == 0);
    cog_store_codec_workspace_t workspace = {scratch, sizeof(scratch), 0U};
    cog_session_snapshot_t decoded = {0};
    CHECK(cog_store_codec_decode(data, size, &workspace, &decoded) == COG_OK);
    CHECK(decoded.ledger[0].state == COG_TOOL_EXECUTION_STARTED);
    CHECK(cog_session_snapshot_validate(&decoded) == COG_OK);
    CHECK(decoded.audit_high_water == 1U && decoded.ledger[0].audit[0].sequence == 1U);
    CHECK(decoded.nodes[0].message->usage.tokens_known && decoded.nodes[0].message->usage.input_tokens == 123U);
    CHECK(decoded.nodes[0].message->usage.cost == 0.25);
    CHECK(memcmp(decoded.nodes[0].message->opaque[0].data, opaque_data, sizeof(opaque_data)) == 0);
    CHECK(cog_store_codec_encode(&decoded, second, sizeof(second), &size2) == COG_OK);
    CHECK(size == size2 && memcmp(data, second, size) == 0);
    CHECK(cog_session_restore(&loaded, &cfg, &decoded) == COG_OK);
    cog_tool_execution_state_t state;
    CHECK(cog_session_tool_state(loaded, cog_session_root(loaded), "call", &state) == COG_OK);
    CHECK(state == COG_TOOL_EXECUTION_INDETERMINATE);
    cog_session_free(loaded);
    for (size_t k = 0U; k < size; ++k) {
        workspace.used = 0U;
        decoded.node_count = 999U;
        CHECK(cog_store_codec_decode(data, k, &workspace, &decoded) != COG_OK);
        CHECK(decoded.node_count == 999U);
    }
    workspace = (cog_store_codec_workspace_t){scratch, 1U, 0U};
    CHECK(cog_store_codec_decode(data, size, &workspace, &decoded) == COG_ERROR_LIMIT);
    CHECK(decoded.node_count == 999U);
    size2 = 888U;
    CHECK(cog_store_codec_encode(&snapshot, second, size - 1U, &size2) == COG_ERROR_LIMIT && size2 == 888U);
    data[7] = '9'; workspace = (cog_store_codec_workspace_t){scratch, sizeof(scratch), 0U};
    CHECK(cog_store_codec_decode(data, size, &workspace, &decoded) == COG_ERROR_UNSUPPORTED);
    data[7] = '2'; data[size] = 0U;
    CHECK(cog_store_codec_decode(data, size + 1U, &workspace, &decoded) == COG_ERROR_PROTOCOL);
    data[size] = 0U;
    for (size_t k = 0U; k < size; ++k) {
        const unsigned char original = data[k];
        data[k] ^= 0xffU;
        workspace = (cog_store_codec_workspace_t){scratch, sizeof(scratch), 0U};
        if (cog_store_codec_decode(data, size, &workspace, &decoded) == COG_OK) {
            cog_session_t *candidate = NULL;
            const cog_result_t restored = cog_session_restore(&candidate, &cfg, &decoded);
            CHECK(restored == COG_OK || restored == COG_ERROR_PROTOCOL || restored == COG_ERROR_LIMIT ||
                restored == COG_ERROR_INVALID_ARG || restored == COG_ERROR_UNSUPPORTED);
            cog_session_free(candidate);
        }
        data[k] = original;
    }
    workspace = (cog_store_codec_workspace_t){scratch + 1U, sizeof(scratch) - 1U, 0U};
    CHECK(cog_store_codec_decode(data, size, &workspace, &decoded) == COG_OK);
    CHECK((uintptr_t)decoded.nodes % alignof(cog_node_data_t) == 0U);
    CHECK((uintptr_t)decoded.ledger % alignof(cog_tool_ledger_record_t) == 0U);
    cog_session_free(s);
}

static void test_media_roundtrip(void)
{
    cog_session_t *session = NULL, *loaded = NULL;
    const cog_session_config_t cfg = {.id = "media", .max_nodes = 4, .max_payload_bytes = 8192};
    CHECK(cog_session_new(&session, &cfg) == COG_OK);
    char id[] = "0123456789abcdef0123456789abcdef";
    cog_message_part_t parts[] = {
        {.kind = COG_PART_IMAGE, .asset_id = id, .mime_type = "image/png", .byte_size = 24},
        {.kind = COG_PART_TEXT, .text = "compare", .text_len = 7},
        {.kind = COG_PART_VIDEO, .asset_id = id, .mime_type = "video/mp4", .byte_size = 91}
    };
    cog_message_t message = {.role = COG_MESSAGE_ROLE_USER, .parts = parts, .part_count = 3};
    cog_session_node_t *node;
    message.content = "";
    CHECK(cog_session_append(session, &message, &node) == COG_ERROR_INVALID_ARG);
    message.content = NULL;
    parts[2].kind = COG_PART_AUDIO;
    CHECK(cog_session_append(session, &message, &node) == COG_ERROR_INVALID_ARG);
    parts[2].kind = COG_PART_VIDEO;
    CHECK(cog_session_append(session, &message, &node) == COG_OK);
    id[0] = 'f';
    parts[0].byte_size = 99;
    unsigned char encoded[8192], scratch[8192];
    cog_store_codec_workspace_t workspace = {scratch, sizeof(scratch), 0};
    cog_session_snapshot_t snapshot, decoded;
    size_t size;
    CHECK(cog_session_snapshot_view(session, &snapshot) == COG_OK);
    CHECK(cog_store_codec_encode(&snapshot, encoded, sizeof(encoded), &size) == COG_OK);
    CHECK(cog_store_codec_decode(encoded, size, &workspace, &decoded) == COG_OK);
    CHECK(cog_session_restore(&loaded, &cfg, &decoded) == COG_OK);
    memset(encoded, 0, size);
    const cog_message_t *m = cog_node_data(cog_session_active(loaded))->message;
    CHECK(!m->content && m->part_count == 3 && m->parts[0].byte_size == 24);
    CHECK(m->parts[0].asset_id[0] == '0' && !strcmp(m->parts[1].text, "compare"));
    CHECK(m->parts[2].kind == COG_PART_VIDEO && !strcmp(m->parts[2].mime_type, "video/mp4"));
    cog_session_free(loaded);
    cog_session_free(session);
}

static void test_early_inbox(void)
{
    const cog_turn_admission_t row = {.event = {.kind=COG_TURN_USER, .source_id=0, .ordinal=1, .text="x", .text_bytes=1}};
    cog_session_snapshot_t snapshot = {.session_id = "old", .turn_events = &row, .turn_event_count = 1};
    unsigned char encoded[512], storage[1024];
    cog_store_codec_workspace_t workspace = {storage, sizeof(storage), 0};
    size_t bytes;
    CHECK(cog_store_codec_encode(&snapshot, encoded, sizeof(encoded), &bytes) == COG_OK);
    /* V6 originally ended in count + five u64 row fields + one text blob. */
    const size_t suffix = 6U * 8U + 1U + 8U + 2U;
    CHECK(bytes >= suffix + 16U);
    memmove(encoded + bytes - suffix - 16U, encoded + bytes - suffix, suffix);
    cog_session_snapshot_t decoded = {0};
    CHECK(cog_store_codec_decode(encoded, bytes - 16U, &workspace, &decoded) == COG_OK);
    CHECK(decoded.turn_event_count == 1 && !strcmp(decoded.turn_events[0].event.text, "x"));
    CHECK(cog_store_log_encode(&snapshot, NULL, encoded, sizeof(encoded), &bytes) == COG_OK);
    memmove(encoded + 8, encoded + 24, bytes - 24);
    workspace.used = 0;
    cog_store_log_index_t index;
    CHECK(cog_store_log_index_init(&index, encoded, bytes - 16U, true, &workspace) == COG_OK);
    CHECK(cog_store_log_index_apply(&index, encoded, bytes - 16U, 0) == COG_OK);
    CHECK(index.event_count == 1 && !index.layout.turn_branch_id);
}

static void test_directory_wire(void)
{
    cog_session_t *session = NULL;
    const cog_session_config_t cfg = {.id = "cwd", .working_directory = "/work/a"};
    CHECK(cog_session_new(&session, &cfg) == COG_OK);
    cog_session_snapshot_t source, decoded = {0};
    CHECK(cog_session_snapshot_view(session, &source) == COG_OK);
    unsigned char encoded[2048], scratch[2048];
    size_t bytes = 0U;
    CHECK(cog_store_codec_encode(&source, encoded, sizeof(encoded), &bytes) == COG_OK);
    CHECK(memcmp(encoded, "COGSNAP5", 8U) == 0);
    cog_store_codec_workspace_t workspace = {scratch, sizeof(scratch), 0U};
    CHECK(cog_store_codec_decode(encoded, bytes, &workspace, &decoded) == COG_OK);
    CHECK(decoded.tool_job_count == 0U && decoded.working_directory != NULL);
    CHECK(strcmp(decoded.working_directory, "/work/a") == 0);
    cog_session_free(session);
}

static void test_unsafe_branch_wire(void)
{
    cog_session_t *s = NULL, *loaded = NULL;
    const cog_session_config_t cfg = {.id = "branch", .max_nodes = 8U, .max_payload_bytes = 8192U};
    CHECK(cog_session_new(&s, &cfg) == COG_OK);
    const cog_message_tool_call_t call = {"id", "tool", "{}", 2U};
    const cog_message_t assistant = {.role = COG_MESSAGE_ROLE_ASSISTANT, .tool_calls = &call, .tool_call_count = 1U};
    const cog_message_t result = {.role = COG_MESSAGE_ROLE_TOOL, .tool_call_id = "id", .content = "done", .content_len = 4U};
    const cog_message_t user = {.role = COG_MESSAGE_ROLE_USER, .content = "next", .content_len = 4U};
    cog_session_node_t *a;
    CHECK(cog_session_append(s, &assistant, &a) == COG_OK);
    CHECK(cog_session_tool_transition(s, a, "id", COG_TOOL_EXECUTION_PROPOSED, COG_TOOL_EXECUTION_DENIED) == COG_OK);
    CHECK(cog_session_append(s, &result, NULL) == COG_OK);
    cog_session_snapshot_t source;
    CHECK(cog_session_snapshot_view(s, &source) == COG_OK);
    cog_node_data_t nodes[3] = {source.nodes[0], source.nodes[1],
        {.node_id = 3U, .parent_id = 1U, .role = COG_NODE_USER, .message = &user}};
    source.nodes = nodes; source.node_count = 3U; source.active_node_id = 3U; source.node_id_high_water = 3U;
    unsigned char data[8192], scratch[8192]; size_t size = 0U;
    CHECK(cog_store_codec_encode(&source, data, sizeof(data), &size) == COG_OK);
    cog_store_codec_workspace_t workspace = {scratch, sizeof(scratch), 0U};
    cog_session_snapshot_t decoded;
    CHECK(cog_store_codec_decode(data, size, &workspace, &decoded) == COG_OK);
    CHECK(cog_session_snapshot_validate(&decoded) == COG_ERROR_PROTOCOL);
    CHECK(cog_session_restore(&loaded, &cfg, &decoded) == COG_ERROR_PROTOCOL && loaded == NULL);
    decoded.inspection_only = true;
    CHECK(cog_session_snapshot_validate(&decoded) == COG_ERROR_PROTOCOL);
    CHECK(cog_session_restore(&loaded, &cfg, &decoded) == COG_ERROR_PROTOCOL && loaded == NULL);
    cog_session_free(s);
}

static uint64_t fixture_checksum(const unsigned char *p, size_t n)
{
    uint64_t hash = UINT64_C(14695981039346656037);
    for (size_t i = 0U; i < n; ++i) hash = (hash ^ p[i]) * UINT64_C(1099511628211);
    return hash;
}

static void fixture_u64(unsigned char *p, uint64_t value)
{
    for (unsigned int i = 0U; i < 8U; ++i) p[i] = (unsigned char)(value >> (i * 8U));
}

static void write_fixture(const char *path, const unsigned char *p, size_t n)
{
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL && fwrite(p, 1U, n, f) == n && fclose(f) == 0);
}

static void test_snapshot_to_journal(void)
{
    char base[] = "/tmp/cog-codec-upgrade-XXXXXX";
    CHECK(mkdtemp(base) != NULL);
    char dir[256], manifest[256], generation[256], journal[256], anchor[256], domain[256];
    CHECK(snprintf(dir, sizeof(dir), "%s/upgrade", base) > 0 && mkdir(dir, 0700) == 0);
    CHECK(snprintf(manifest, sizeof(manifest), "%s/manifest.bin", dir) > 0);
    CHECK(snprintf(generation, sizeof(generation), "%s/generation-00000000000000000007.bin", dir) > 0);
    CHECK(snprintf(journal, sizeof(journal), "%s/transactions.bin", dir) > 0);
    CHECK(snprintf(anchor, sizeof(anchor), "%s/.owner.lock", dir) > 0);
    CHECK(snprintf(domain, sizeof(domain), "%s/.cog-domain.lock", base) > 0);
    cog_session_t *s = NULL, *loaded = NULL;
    CHECK(cog_session_new(&s, &(cog_session_config_t){.id="upgrade",.max_nodes=4U,
        .max_payload_bytes=8192U}) == COG_OK);
    const unsigned char signature[] = {0U, 255U, 42U};
    const cog_message_opaque_t opaque = {"fixture", "v1", signature, sizeof(signature)};
    const cog_message_t reply = {.role=COG_MESSAGE_ROLE_ASSISTANT,.content="before",.content_len=6U,
        .opaque=&opaque,.opaque_count=1U};
    CHECK(cog_session_append(s, &reply, NULL) == COG_OK);
    cog_session_snapshot_t v;
    CHECK(cog_session_snapshot_view(s, &v) == COG_OK);

    unsigned char data[8192] = "COGGEN2";
    size_t size = 0U;
    CHECK(cog_store_codec_encode(&v, data + 40U, sizeof(data) - 40U, &size) == COG_OK);
    fixture_u64(data + 8U, 7U); fixture_u64(data + 16U, size);
    fixture_u64(data + 24U, fixture_checksum(data + 40U, size));
    fixture_u64(data + 32U, fixture_checksum(data, 32U));
    write_fixture(generation, data, size + 40U);
    unsigned char m[64] = "COGMAN2";
    fixture_u64(m + 8U, 2U); fixture_u64(m + 16U, 7U); fixture_u64(m + 24U, size + 40U);
    fixture_u64(m + 32U, fixture_checksum(data, size + 40U));
    fixture_u64(m + 56U, fixture_checksum(m, 56U));
    write_fixture(manifest, m, sizeof(m));

    cog_store_t *store = NULL;
    CHECK(cog_store_new(&store, &(cog_store_config_t){.base_dir=base,.max_record_bytes=8192U}) == COG_OK);
    cog_store_load_report_t report;
    CHECK(cog_store_load_ex(store,"upgrade",COG_STORE_LOAD_REPLAY,&loaded,&report) == COG_OK);
    CHECK(report.checkpoint_generation == 7U && access(journal,F_OK) != 0);
    cog_session_free(loaded);
    const cog_message_t prompt = {.role=COG_MESSAGE_ROLE_USER,.content="after",.content_len=5U};
    CHECK(cog_session_append(s, &prompt, NULL) == COG_OK && cog_store_save(store,s) == COG_OK);
    CHECK(cog_store_load_ex(store,"upgrade",COG_STORE_LOAD_REPLAY,&loaded,&report) == COG_OK);
    CHECK(report.checkpoint_generation == 8U && cog_session_snapshot_view(loaded,&v) == COG_OK &&
        v.node_count == 2U && v.nodes[0].message->opaque[0].size == sizeof(signature) &&
        memcmp(v.nodes[0].message->opaque[0].data,signature,sizeof(signature)) == 0);
    cog_session_free(loaded);
    CHECK(cog_store_checkpoint_load(store,"upgrade",(cog_store_checkpoint_t){7U},
        COG_STORE_LOAD_REPLAY,&loaded,&report) == COG_OK);
    CHECK(cog_session_snapshot_view(loaded,&v) == COG_OK && v.node_count == 1U);
    cog_session_free(s); cog_session_free(loaded); cog_store_free(store);
    CHECK(unlink(generation) == 0 && unlink(manifest) == 0 && unlink(journal) == 0 &&
        unlink(anchor) == 0 && unlink(domain) == 0 && rmdir(dir) == 0 && rmdir(base) == 0);
}

static const char metadata[] = "{\"version\":1,\"id\":\"bGVnYWN5\",\"parent_id\":null,\"max_nodes\":4,\"node_count\":1,\"next_node_id\":11,\"active_node_id\":10}";
static const char record[] = "{\"node_id\":10,\"parent_id\":0,\"role\":1,\"content\":\"aGVsbG8=\",\"tool_name\":null,\"tool_args\":null,\"tool_result\":null,\"raw_request\":null,\"raw_response\":null,\"chunk_count\":0,\"timing\":{\"request_sent_ms\":0,\"first_token_ms\":0,\"last_token_ms\":0,\"duration_ms\":0,\"ttft_ms\":0,\"tokens_per_second\":0},\"cost\":{\"input_tokens\":0,\"output_tokens\":0,\"cost_per_input_token\":0,\"cost_per_output_token\":0,\"total_cost\":0},\"model\":null,\"provider\":null}\n";
static void replace(char *out, size_t capacity, const char *input, const char *from, const char *to)
{
    const char *at = strstr(input, from);
    CHECK(at != NULL);
    const size_t prefix = (size_t)(at - input);
    CHECK(prefix + strlen(to) + strlen(at + strlen(from)) < capacity);
    (void)memcpy(out, input, prefix);
    (void)snprintf(out + prefix, capacity - prefix, "%s%s", to, at + strlen(from));
}
static void test_v1(void)
{
    unsigned char scratch[16384];
    cog_store_codec_workspace_t workspace = {scratch, sizeof(scratch), 0U};
    cog_session_snapshot_t decoded = {0};
    cog_store_load_report_t report = {0};
    CHECK(cog_store_codec_decode_v1("legacy", (const unsigned char *)metadata, strlen(metadata),
        (const unsigned char *)record, strlen(record), COG_STORE_LOAD_REPLAY, false, &workspace, &decoded, &report) == COG_OK);
    CHECK(decoded.nodes[0].node_id == 10U && decoded.node_id_high_water == 10U);
    CHECK(decoded.nodes[0].content_len == 5U && strcmp(decoded.nodes[0].content, "hello") == 0);
    CHECK(report.source_version == 1U && report.migrated_in_memory && report.replay_safe);
    cog_session_t *loaded = NULL;
    CHECK(cog_session_restore(&loaded, NULL, &decoded) == COG_OK);
    cog_message_t history[1]; size_t count;
    CHECK(cog_session_copy_history(loaded, NULL, history, 1U, &count) == COG_OK && count == 1U);
    cog_session_free(loaded);
    char tail[2048];
    (void)snprintf(tail, sizeof(tail), "%s{\"node_id\":", record);
    workspace.used = 0U;
    CHECK(cog_store_codec_decode_v1("legacy", (const unsigned char *)metadata, strlen(metadata),
        (const unsigned char *)tail, strlen(tail), COG_STORE_LOAD_REPLAY, false, &workspace, &decoded, &report) == COG_ERROR_IO);
    workspace.used = 0U;
    CHECK(cog_store_codec_decode_v1("legacy", (const unsigned char *)metadata, strlen(metadata),
        (const unsigned char *)tail, strlen(tail), COG_STORE_LOAD_REPLAY, true, &workspace, &decoded, &report) == COG_OK);
    CHECK(report.recovered_truncated_tail && report.discarded_tail_bytes == strlen(tail) - strlen(record));
    workspace.used = 0U;
    CHECK(cog_store_codec_decode_v1("legacy", (const unsigned char *)metadata, strlen(metadata),
        (const unsigned char *)record, strlen(record) - 1U, COG_STORE_LOAD_REPLAY, true, &workspace, &decoded, &report) == COG_ERROR_IO);
    (void)snprintf(tail, sizeof(tail), "%s{}\n", record);
    workspace.used = 0U;
    CHECK(cog_store_codec_decode_v1("legacy", (const unsigned char *)metadata, strlen(metadata),
        (const unsigned char *)tail, strlen(tail), COG_STORE_LOAD_REPLAY, true, &workspace, &decoded, &report) == COG_ERROR_IO);
    (void)snprintf(tail, sizeof(tail), "%s", record);
    char *role = strstr(tail, "\"role\":1"); CHECK(role != NULL); role[7] = '3';
    workspace.used = 0U;
    CHECK(cog_store_codec_decode_v1("legacy", (const unsigned char *)metadata, strlen(metadata),
        (const unsigned char *)tail, strlen(tail), COG_STORE_LOAD_REPLAY, false, &workspace, &decoded, &report) == COG_ERROR_UNSUPPORTED);
    workspace.used = 0U;
    CHECK(cog_store_codec_decode_v1("legacy", (const unsigned char *)metadata, strlen(metadata),
        (const unsigned char *)tail, strlen(tail), COG_STORE_LOAD_INSPECT, false, &workspace, &decoded, &report) == COG_OK);
    CHECK(!report.replay_safe && decoded.inspection_only);
    CHECK(cog_session_restore(&loaded, NULL, &decoded) == COG_OK);
    CHECK(cog_session_copy_history(loaded, NULL, history, 1U, &count) == COG_ERROR_INVALID_STATE);
    cog_session_free(loaded);
    replace(tail, sizeof(tail), record, "\"content\":\"aGVsbG8=\"", "\"content\":\"AA==\"");
    workspace.used = 0U;
    CHECK(cog_store_codec_decode_v1("legacy", (const unsigned char *)metadata, strlen(metadata),
        (const unsigned char *)tail, strlen(tail), COG_STORE_LOAD_REPLAY, false, &workspace, &decoded, &report) == COG_ERROR_UNSUPPORTED);
    replace(tail, sizeof(tail), record, "\"tool_args\":null", "\"tool_args\":\"AA==\"");
    workspace.used = 0U;
    CHECK(cog_store_codec_decode_v1("legacy", (const unsigned char *)metadata, strlen(metadata),
        (const unsigned char *)tail, strlen(tail), COG_STORE_LOAD_INSPECT, false, &workspace, &decoded, &report) == COG_ERROR_UNSUPPORTED);
    replace(tail, sizeof(tail), record, "aGVsbG8=", "aGVsbG9=");
    workspace.used = 0U;
    CHECK(cog_store_codec_decode_v1("legacy", (const unsigned char *)metadata, strlen(metadata),
        (const unsigned char *)tail, strlen(tail), COG_STORE_LOAD_REPLAY, false, &workspace, &decoded, &report) == COG_ERROR_PROTOCOL);
    replace(tail, sizeof(tail), record, "\"chunk_count\":0", "\"chunk_count\":0,\"chunk_count\":0");
    workspace.used = 0U;
    CHECK(cog_store_codec_decode_v1("legacy", (const unsigned char *)metadata, strlen(metadata),
        (const unsigned char *)tail, strlen(tail), COG_STORE_LOAD_REPLAY, false, &workspace, &decoded, &report) == COG_ERROR_PROTOCOL);
    char meta[512]; (void)snprintf(meta, sizeof(meta), "%s", metadata);
    char *version = strstr(meta, "\"version\":1"); CHECK(version != NULL); version[10] = '9';
    workspace.used = 0U;
    CHECK(cog_store_codec_decode_v1("legacy", (const unsigned char *)meta, strlen(meta),
        (const unsigned char *)record, strlen(record), COG_STORE_LOAD_REPLAY, false, &workspace, &decoded, &report) == COG_ERROR_UNSUPPORTED);
}
int main(void)
{
    test_directory_wire(); test_early_inbox();
    test_media_roundtrip();
    test_v2(); test_v1(); test_unsafe_branch_wire(); test_snapshot_to_journal();
    puts("bounded session wire codec contracts passed"); return 0;
}
