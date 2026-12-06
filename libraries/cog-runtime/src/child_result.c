/** @file child_result.c @brief Bounded read-only lookup of delegated replies. */
#include "runtime_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { CHILD_ID_BYTES = 128, CHILD_PAGE_BYTES = 4096, CHILD_PAGE_HEADER = 128 };

typedef struct child_result_query {
    cog_cli_app_t *app;
    size_t offset, capacity;
    char id[CHILD_ID_BYTES];
    cog_tool_output_t result;
    bool done;
    char text[CHILD_PAGE_BYTES + 1];
} child_result_query_t;

static bool valid_id(const char *id)
{
    size_t length = strspn(id, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_");
    return length > 0U && length < CHILD_ID_BYTES && id[length] == '\0';
}

static bool parse_offset(const char *text, size_t *offset)
{
    *offset = 0U;
    if (text == NULL) return true;
    if (*text == '\0') return false;
    for (; *text != '\0'; ++text) {
        if (*text < '0' || *text > '9') return false;
        size_t digit = (size_t)(*text - '0');
        if (*offset > (SIZE_MAX - digit) / 10U) return false;
        *offset = *offset * 10U + digit;
    }
    return true;
}

static cog_result_t query_new(cog_core_t *core, const char *arguments, size_t bytes,
    const cog_tool_async_config_t *config, void **out)
{
    *out = NULL;
    cog_cli_app_t *app = config->user;
    if (app == NULL || app->core != core || app->store == NULL) return COG_ERROR_INVALID_STATE;
    if (config->max_output_bytes <= CHILD_PAGE_HEADER) return COG_ERROR_LIMIT;
    char id_storage[256], offset_storage[256];
    const char *id, *offset;
    size_t position;
    if (cli_runtime_json_field(arguments, bytes, "session_id", id_storage, sizeof(id_storage), &id) != COG_OK ||
        cli_runtime_json_field(arguments, bytes, "offset", offset_storage, sizeof(offset_storage), &offset) != COG_OK ||
        id == NULL || !valid_id(id) || !parse_offset(offset, &position))
        return COG_ERROR_INVALID_ARG;
    child_result_query_t *query = calloc(1U, sizeof(*query));
    if (query == NULL) return COG_ERROR_NOMEM;
    query->app = app;
    query->offset = position;
    query->capacity = config->max_output_bytes < CHILD_PAGE_BYTES ? config->max_output_bytes : CHILD_PAGE_BYTES;
    memcpy(query->id, id, strlen(id) + 1U);
    *out = query;
    return COG_OK;
}

static bool branch_mentions_child(const cog_session_t *parent, const char *id)
{
    char field[CHILD_ID_BYTES + 32];
    int length = snprintf(field, sizeof(field), ",\"session\":\"%s\"", id);
    if (length <= 0 || (size_t)length >= sizeof(field)) return false;
    for (const cog_session_node_t *node = cog_session_active(parent); node != NULL; node = cog_node_parent(node)) {
        const cog_message_t *message = cog_node_data(node)->message;
        if (message->role != COG_MESSAGE_ROLE_TOOL || message->name == NULL ||
            strcmp(message->name, "delegate") != 0 || message->content == NULL) continue;
        const char *body = memchr(message->content, '\n', message->content_len);
        if (body == NULL) continue;
        ++body;
        size_t remaining = message->content_len - (size_t)(body - message->content);
        static const char group_prefix[] = "{\"group\":";
        if (remaining < sizeof(group_prefix) - 1U ||
            memcmp(body, group_prefix, sizeof(group_prefix) - 1U) != 0) continue;
        /* This is the coordinator's canonical member field. Literal quotes in
         * child-authored result text are escaped and cannot match it. */
        for (size_t i = 0U; (size_t)length <= remaining - i; ++i)
            if (body[i] == ',' && (size_t)length < remaining - i &&
                memcmp(body + i, field, (size_t)length) == 0 &&
                (body[i + (size_t)length] == ',' || body[i + (size_t)length] == '}')) return true;
    }
    return false;
}

static bool utf8_continuation(char c)
{
    return ((unsigned char)c & 0xc0U) == 0x80U;
}

static cog_result_t copy_reply(child_result_query_t *query, const cog_session_t *child)
{
    const char *parent = cog_session_parent_id(child);
    if (parent == NULL || strcmp(parent, cog_session_id(query->app->session)) != 0)
        return COG_ERROR_NOT_FOUND;
    for (const cog_session_node_t *node = cog_session_active(child); node != NULL; node = cog_node_parent(node)) {
        const cog_message_t *reply = cog_node_data(node)->message;
        if (reply->role != COG_MESSAGE_ROLE_ASSISTANT || reply->content_len == 0U) continue;
        size_t start = query->offset;
        if (start >= reply->content_len || utf8_continuation(reply->content[start])) return COG_ERROR_INVALID_ARG;
        size_t bytes = reply->content_len - start;
        if (bytes > query->capacity - CHILD_PAGE_HEADER) {
            bytes = query->capacity - CHILD_PAGE_HEADER;
            while (bytes != 0U && utf8_continuation(reply->content[start + bytes])) --bytes;
            if (bytes == 0U) return COG_ERROR_LIMIT;
        }
        size_t end = start + bytes;
        bool more = end < reply->content_len;
        int header = more ? snprintf(query->text, CHILD_PAGE_HEADER, "next_offset=%zu\n", end) :
            snprintf(query->text, CHILD_PAGE_HEADER, "next_offset=end\n");
        if (header < 0 || (size_t)header >= CHILD_PAGE_HEADER) return COG_ERROR_LIMIT;
        memcpy(query->text + (size_t)header, reply->content + start, bytes);
        query->result.output_len = (size_t)header + bytes;
        query->result.truncated = more;
        return COG_OK;
    }
    return COG_ERROR_NOT_FOUND;
}

static cog_result_t query_start(void *handle, uint64_t now)
{
    (void)now;
    child_result_query_t *query = handle;
    cog_session_t *child = NULL;
    cog_store_load_report_t report;
    cog_result_t rc = COG_ERROR_NOT_FOUND;
    if (branch_mentions_child(query->app->session, query->id)) {
        rc = cog_store_load_ex(query->app->store, query->id, COG_STORE_LOAD_INSPECT, &child, &report);
        if (rc == COG_OK) rc = copy_reply(query, child);
    }
    cog_session_free(child);
    query->result.status = rc;
    query->result.output = query->text;
    query->done = true;
    return COG_OK;
}

static cog_result_t query_poll(void *handle, uint64_t now, bool *done, uint64_t *deadline)
{
    (void)now;
    *done = ((child_result_query_t *)handle)->done;
    *deadline = UINT64_MAX;
    return COG_OK;
}

static cog_result_t query_result(const void *handle, cog_tool_output_t *result)
{
    const child_result_query_t *query = handle;
    if (!query->done) return COG_ERROR_AGAIN;
    *result = query->result;
    return COG_OK;
}

static cog_result_t query_cancel(void *handle, uint64_t now)
{
    (void)now;
    child_result_query_t *query = handle;
    if (!query->done) {
        query->result = (cog_tool_output_t){.status = COG_ERROR_ABORTED, .output = ""};
        query->done = true;
    }
    return COG_OK;
}

static cog_result_t query_free(void *handle) { free(handle); return COG_OK; }
static const cog_tool_async_vtable_t query_ops = {
    query_new, query_start, query_poll, query_cancel, query_result, query_free
};
const cog_tool_t cli_runtime_child_result_tool = {
    .name = "read_child_result",
    .description = "Read a durable child reply by session ID from a delegate result in this conversation. "
        "If next_offset is a number, pass it as a string to read the next page.",
    .input_schema = "{\"type\":\"object\",\"properties\":{"
        "\"session_id\":{\"type\":\"string\",\"minLength\":1,\"maxLength\":127},"
        "\"offset\":{\"type\":\"string\",\"minLength\":1,\"maxLength\":20}},"
        "\"required\":[\"session_id\"],\"additionalProperties\":false}",
    .async = &query_ops
};
const cog_tool_table_t cli_runtime_child_result_tools = {&cli_runtime_child_result_tool, 1U};
