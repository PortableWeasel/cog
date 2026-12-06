/** @file session.c
 * @brief Constructor-bounded structured conversation trees and effect ledger.
 * All mutation storage is reserved by cog_session_new. Public snapshots are
 * the persistence boundary; private pointer layouts are never wire records.
 */
#define _POSIX_C_SOURCE 200809L
#include "turn_diagnostic_internal.h"
#include "cog/session.h"
#include "session_internal.h"
#include "page_receipts.h"
#include <stdalign.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_NODES ((size_t)4096)
#define DEFAULT_PAYLOAD ((size_t)16 * 1024U * 1024U)
#define DEFAULT_CALLS ((size_t)16)
#define AUDITS_PER_CALL ((size_t)4)

/* Each allocation is a whole node payload (or parent ID). Free blocks coalesce,
 * so discarding drafts really returns capacity without moving borrowed views. */
typedef union arena_block {
    max_align_t alignment;
    struct { size_t size; bool free; } info;
} arena_block_t;

typedef struct pack {
    unsigned char *base;
    size_t used;
    bool failed;
} pack_t;

static size_t aligned(size_t n)
{
    const size_t a = alignof(max_align_t);
    return n > SIZE_MAX - (a - 1U) ? 0U : (n + a - 1U) / a * a;
}

static void *pack_bytes(pack_t *p, const void *data, size_t size)
{
    size_t at = aligned(p->used);
    void *out = NULL;
    if ((p->used != 0U && at == 0U) || size > SIZE_MAX - at) {
        p->failed = true;
        return NULL;
    }
    if (p->base != NULL) {
        out = p->base + at;
        if (data != NULL && size != 0U) (void)memcpy(out, data, size);
        else if (size != 0U) (void)memset(out, 0, size);
    }
    p->used = at + size;
    return out;
}

static const char *pack_text(pack_t *p, const char *data, size_t len)
{
    char *out;
    if (data == NULL) return NULL;
    if (len == SIZE_MAX) { p->failed = true; return NULL; }
    out = pack_bytes(p, NULL, len + 1U);
    if (out != NULL) { (void)memcpy(out, data, len); out[len] = '\0'; }
    return out;
}

static const char *pack_string(pack_t *p, const char *s)
{
    return s == NULL ? NULL : pack_text(p, s, strlen(s));
}

static void *arena_alloc(cog_session_t *s, size_t bytes)
{
    size_t at = 0U;
    size_t need = aligned(bytes);
    if (need == 0U || need > SIZE_MAX - sizeof(arena_block_t)) return NULL;
    need += sizeof(arena_block_t);
    while (at < s->arena_capacity) {
        arena_block_t *b = (arena_block_t *)(void *)(s->arena + at);
        if (b->info.free && b->info.size >= need) {
            const size_t rest = b->info.size - need;
            if (rest >= sizeof(arena_block_t) + alignof(max_align_t)) {
                arena_block_t *tail = (arena_block_t *)(void *)(s->arena + at + need);
                tail->info.size = rest;
                tail->info.free = true;
                b->info.size = need;
            }
            b->info.free = false;
            return b + 1;
        }
        at += b->info.size;
    }
    return NULL;
}

static void arena_free(cog_session_t *s, void *ptr)
{
    size_t at = 0U;
    if (ptr == NULL) return;
    ((arena_block_t *)ptr - 1)->info.free = true;
    while (at < s->arena_capacity) {
        arena_block_t *b = (arena_block_t *)(void *)(s->arena + at);
        const size_t next = at + b->info.size;
        if (b->info.free && next < s->arena_capacity) {
            arena_block_t *n = (arena_block_t *)(void *)(s->arena + next);
            if (n->info.free) { b->info.size += n->info.size; continue; }
        }
        at += b->info.size;
    }
}

/* Release the unused part of an intent reservation once its result is sized. */
static void shrink_launch_payload(cog_session_t *s, void *payload, size_t bytes)
{
    arena_block_t *block = (arena_block_t *)payload - 1;
    size_t used = sizeof(*block) + aligned(bytes);
    size_t remainder = block->info.size - used;
    if (remainder >= sizeof(*block) + alignof(max_align_t)) {
        arena_block_t *tail = (arena_block_t *)(void *)((unsigned char *)block + used);
        block->info.size = used;
        tail->info.size = remainder;
        arena_free(s, tail + 1);
    }
}

static const cog_message_part_t *copy_parts(pack_t *p, const cog_message_part_t *source, size_t count)
{
    if (!count) return NULL;
    cog_message_part_t *parts = pack_bytes(p, NULL, count * sizeof(*parts));
    for (size_t i = 0; i < count; ++i) {
        cog_message_part_t part = source[i];
        part.text = pack_text(p, part.text, part.text_len);
        part.asset_id = pack_string(p, part.asset_id);
        part.mime_type = pack_string(p, part.mime_type);
        if (parts) parts[i] = part;
    }
    return parts;
}

static void copy_message(pack_t *p, const cog_message_t *src, cog_message_t *dst)
{
    cog_message_t m = *src;
    cog_message_tool_call_t *calls;
    cog_message_opaque_t *opaque;
    m.content = pack_text(p, src->content, src->content_len);
    m.name = pack_string(p, src->name);
    m.tool_call_id = pack_string(p, src->tool_call_id);
    m.usage.currency = pack_string(p, src->usage.currency);
    m.parts = copy_parts(p, src->parts, src->part_count);
    calls = pack_bytes(p, NULL, src->tool_call_count * sizeof(*calls));
    m.tool_calls = src->tool_call_count == 0U ? NULL : calls;
    for (size_t i = 0U; i < src->tool_call_count; ++i) {
        cog_message_tool_call_t c = src->tool_calls[i];
        c.id = pack_string(p, c.id);
        c.name = pack_string(p, c.name);
        c.arguments = pack_text(p, c.arguments, c.arguments_len);
        if (calls != NULL) calls[i] = c;
    }
    opaque = pack_bytes(p, NULL, src->opaque_count * sizeof(*opaque));
    m.opaque = src->opaque_count == 0U ? NULL : opaque;
    for (size_t i = 0U; i < src->opaque_count; ++i) {
        cog_message_opaque_t o = src->opaque[i];
        o.namespace_id = pack_string(p, o.namespace_id);
        o.format = pack_string(p, o.format);
        o.data = o.data == NULL ? NULL : pack_bytes(p, o.data, o.size);
        if (opaque != NULL) opaque[i] = o;
    }
    if (dst != NULL) *dst = m;
}

static bool contains(const cog_session_t *s, const cog_session_node_t *n)
{
    return s != NULL && n != NULL && n->session == s && n->used;
}

static bool on_path(const cog_session_node_t *leaf, const cog_session_node_t *n)
{
    for (; leaf != NULL; leaf = leaf->parent) if (leaf == n) return true;
    return false;
}

static cog_session_node_t *find_node(const cog_session_t *s, uint64_t id)
{
    for (size_t i = 0U; i < s->max_nodes; ++i)
        if (s->nodes[i].used && s->nodes[i].data.node_id == id) return &s->nodes[i];
    return NULL;
}

static cog_tool_ledger_record_t *find_call(const cog_session_t *s,
    const cog_session_node_t *n, const char *id)
{
    for (size_t i = 0U; i < s->ledger_count; ++i)
        if (s->ledger[i].assistant_node_id == n->data.node_id &&
            strcmp(s->ledger[i].call_id, id) == 0) return &s->ledger[i];
    return NULL;
}

static bool final_state(cog_tool_execution_state_t state)
{
    return state == COG_TOOL_EXECUTION_SUCCEEDED || state == COG_TOOL_EXECUTION_FAILED ||
        state == COG_TOOL_EXECUTION_DENIED || state == COG_TOOL_EXECUTION_CANCELLED ||
        state == COG_TOOL_EXECUTION_ACKNOWLEDGED;
}

static cog_session_node_t *result_for(const cog_session_t *s,
    const cog_session_node_t *assistant, const char *id)
{
    for (size_t i = 0U; i < s->max_nodes; ++i) {
        cog_session_node_t *n = &s->nodes[i];
        if (!n->used || n->data.message == NULL ||
            n->message.role != COG_MESSAGE_ROLE_TOOL || n->message.tool_call_id == NULL ||
            strcmp(n->message.tool_call_id, id) != 0) continue;
        /* A result binds to the closest assistant turn, even if IDs repeat. */
        const cog_session_node_t *a = n->parent;
        while (a != NULL && a->data.role != COG_NODE_ASSISTANT) a = a->parent;
        if (a == assistant) return n;
    }
    return NULL;
}

static bool open_job(const cog_tool_job_record_t *job)
{
    return job->state == COG_TOOL_JOB_INTENT || job->state == COG_TOOL_JOB_ACCEPTED ||
        job->state == COG_TOOL_JOB_INDETERMINATE;
}

static const cog_tool_job_record_t *pending_job(const cog_session_t *s)
{
    if (s->job_count == 0U) return NULL;
    const cog_tool_job_record_t *last = &s->jobs[s->job_count - 1U];
    return open_job(last) ? last : NULL;
}

static cog_tool_job_record_t *find_job(const cog_session_t *s, uint64_t id)
{
    for (size_t i = 0U; i < s->job_count; ++i)
        if (s->jobs[i].id == id) return &s->jobs[i];
    return NULL;
}

static bool is_job_call(const cog_session_t *s, const cog_tool_ledger_record_t *call)
{
    return call->audit_count > 0U && find_job(s, call->audit[0].sequence) != NULL;
}

static bool unresolved(const cog_session_t *s)
{
    for (size_t i = 0U; i < s->ledger_count; ++i) {
        const cog_tool_ledger_record_t *l = &s->ledger[i];
        cog_session_node_t *n = find_node(s, l->assistant_node_id);
        if (!final_state(l->state) || result_for(s, n, l->call_id) == NULL) return true;
    }
    return false;
}

static size_t path_results(const cog_session_node_t *leaf,
    const cog_session_node_t *assistant, const char *id)
{
    size_t count_ = 0U;
    for (const cog_session_node_t *n = leaf; n != NULL && n != assistant; n = n->parent) {
        if (n->data.message == NULL || n->message.role != COG_MESSAGE_ROLE_TOOL ||
            n->message.tool_call_id == NULL || strcmp(n->message.tool_call_id, id) != 0) continue;
        const cog_session_node_t *a = n->parent;
        while (a != NULL && a->data.role != COG_NODE_ASSISTANT) a = a->parent;
        if (a == assistant) ++count_;
    }
    return count_;
}

/* A result on a sibling branch never completes the selected provider context. */
static bool path_complete(const cog_session_t *s, const cog_session_node_t *leaf,
    bool legacy_inspection)
{
    for (const cog_session_node_t *n = leaf; n != NULL; n = n->parent) {
        if (n->data.message == NULL) {
            if (!legacy_inspection || (n->data.role != COG_NODE_TOOL_CALL && n->data.role != COG_NODE_TOOL_RESULT))
                return false;
        } else if (n->message.status != COG_MESSAGE_COMPLETE) return false;
    }
    for (size_t i = 0U; i < s->ledger_count; ++i) {
        const cog_tool_ledger_record_t *l = &s->ledger[i];
        const cog_session_node_t *assistant = find_node(s, l->assistant_node_id);
        if (on_path(leaf, assistant) && (!final_state(l->state) ||
            path_results(leaf, assistant, l->call_id) != 1U)) return false;
    }
    return true;
}

static bool indeterminate(const cog_session_t *s)
{
    for (size_t i = 0U; i < s->ledger_count; ++i)
        if (s->ledger[i].state == COG_TOOL_EXECUTION_INDETERMINATE) return true;
    return false;
}

static void link_node(cog_session_t *s, cog_session_node_t *parent,
    cog_session_node_t *n)
{
    n->session = s;
    n->used = true;
    n->parent = parent;
    n->data.parent_id = parent == NULL ? 0U : parent->data.node_id;
    if (parent == NULL) s->root = n;
    else {
        n->prev_sibling = parent->last_child;
        if (parent->last_child != NULL) parent->last_child->next_sibling = n;
        else parent->first_child = n;
        parent->last_child = n;
        ++parent->child_count;
        if (parent->child_count > 1U) {
            for (cog_session_node_t *a = parent; a != NULL; a = a->parent) a->shared = true;
        }
    }
    s->active = n;
    ++s->node_count;
    s->history_count = 0U;
}

typedef enum insertion_mode {
    INSERT_MESSAGE,
    INSERT_JOB_RESULT,
    INSERT_RECONCILIATION,
    INSERT_LEGACY_INSPECTION
} insertion_mode_t;

static cog_result_t insert(cog_session_t *s, cog_session_node_t *parent,
    const cog_message_t *m, cog_session_node_t **out, insertion_mode_t mode, const char *diagnostic)
{
    const bool job_result = mode == INSERT_JOB_RESULT;
    const bool reconciliation = mode == INSERT_RECONCILIATION || job_result;
    pack_t measure = {0};
    cog_session_node_t *n = NULL;
    cog_tool_ledger_record_t *associated = NULL;
    cog_result_t rc = cog_message_validate(m);
    if (rc != COG_OK) return rc;
    if (s->inspection_only || (!reconciliation && indeterminate(s))) return COG_ERROR_INVALID_STATE;
    if (parent != NULL && !contains(s, parent)) return COG_ERROR_NOT_FOUND;
    if (parent == NULL) parent = s->root;
    const cog_tool_job_record_t *pending = pending_job(s);
    if (pending != NULL && (parent != s->active ||
        (!reconciliation && pending->state == COG_TOOL_JOB_INDETERMINATE))) return COG_ERROR_INVALID_STATE;
    if (!job_result && s->launch_payload != NULL &&
        (s->max_nodes - s->node_count <= 1U || s->next_node_id >= UINT64_MAX - 1U)) return COG_ERROR_LIMIT;
    if (m->tool_call_count > s->max_calls || m->tool_call_count > s->ledger_capacity - s->ledger_count ||
        s->node_count == s->max_nodes || s->next_node_id == UINT64_MAX) return COG_ERROR_LIMIT;
    if (m->tool_call_count > SIZE_MAX / sizeof(cog_message_tool_call_t) ||
        m->opaque_count > SIZE_MAX / sizeof(cog_message_opaque_t)) return COG_ERROR_LIMIT;
    if (unresolved(s) && (m->role != COG_MESSAGE_ROLE_TOOL || parent != s->active))
        return COG_ERROR_INVALID_STATE;
    if (m->role != COG_MESSAGE_ROLE_TOOL && !path_complete(s, parent, mode == INSERT_LEGACY_INSPECTION))
        return COG_ERROR_INVALID_STATE;
    if (m->role == COG_MESSAGE_ROLE_TOOL) {
        cog_session_node_t *a = parent;
        while (a != NULL && a->data.role != COG_NODE_ASSISTANT) a = a->parent;
        if (a == NULL || m->status != COG_MESSAGE_COMPLETE) return COG_ERROR_INVALID_ARG;
        associated = find_call(s, a, m->tool_call_id);
        if (associated == NULL || result_for(s, a, m->tool_call_id) != NULL) return COG_ERROR_INVALID_ARG;
        if (!job_result && is_job_call(s, associated)) return COG_ERROR_INVALID_STATE;
        if (!reconciliation && associated->state == COG_TOOL_EXECUTION_INDETERMINATE)
            return COG_ERROR_INVALID_STATE;
        if (!reconciliation && associated->state == COG_TOOL_EXECUTION_PROPOSED)
            return COG_ERROR_INVALID_STATE;
        if (a->shared || parent != s->active) return COG_ERROR_INVALID_STATE;
    }
    copy_message(&measure, m, NULL);
    if (measure.failed) return COG_ERROR_LIMIT;
    for (size_t i = 0U; i < s->max_nodes; ++i) if (!s->nodes[i].used) { n = &s->nodes[i]; break; }
    if (n == NULL) return COG_ERROR_LIMIT;
    if (job_result && measure.used > s->launch_capacity) return COG_ERROR_LIMIT;
    void *payload = job_result ? s->launch_payload : arena_alloc(s, measure.used == 0U ? 1U : measure.used);
    if (payload == NULL) return COG_ERROR_LIMIT;
    if (job_result) {
        shrink_launch_payload(s, payload, measure.used);
        s->launch_payload = NULL;
        s->launch_capacity = 0U;
    }
    (void)memset(n, 0, sizeof(*n));
    pack_t p = {payload, 0U, false};
    copy_message(&p, m, &n->message);
    if (diagnostic) {
        memcpy(n->diagnostic, diagnostic, strlen(diagnostic) + 1U);
        n->data.raw_response = n->diagnostic;
    }
    n->payload = payload;
    n->data.node_id = s->next_node_id++;
    n->data.context_binding_id = (parent == s->active || (parent && parent->data.node_id == s->turn_fork_node_id)) ? s->selected_context_binding_id :
        (parent == NULL ? 0U : parent->data.context_binding_id);
    if (associated != NULL) {
        const cog_session_node_t *assistant = find_node(s, associated->assistant_node_id);
        n->data.context_binding_id = assistant->data.context_binding_id;
    }
    s->selected_context_binding_id = n->data.context_binding_id;
    n->data.role = m->role == COG_MESSAGE_ROLE_TOOL ? COG_NODE_TOOL_RESULT : (cog_node_role_t)m->role;
    n->data.content = n->message.content;
    n->data.content_len = n->message.content_len;
    n->data.message = &n->message;
    n->data.tool_name = n->message.name;
    if (m->role == COG_MESSAGE_ROLE_TOOL) {
        n->data.tool_result = n->message.content;
        n->tool_result_len = n->message.content_len;
    }
    n->data.cost.tokens_known = m->usage.tokens_known;
    n->data.cost.input_tokens = m->usage.input_tokens;
    n->data.cost.output_tokens = m->usage.output_tokens;
    n->data.cost.total_cost_known = m->usage.cost_known;
    n->data.cost.total_cost = m->usage.cost;
    link_node(s, parent, n);
    if (m->role == COG_MESSAGE_ROLE_ASSISTANT && parent && parent->data.node_id == s->turn_request_node_id) {
        s->turn_request_node_id = 0;
        s->turn_request_started = false;
    }
    for (size_t i = 0U; i < m->tool_call_count; ++i) {
        const size_t slot = s->ledger_count++;
        s->ledger[slot] = (cog_tool_ledger_record_t){n->data.node_id,
            n->message.tool_calls[i].id, COG_TOOL_EXECUTION_PROPOSED,
            &s->audits[slot * AUDITS_PER_CALL], 0U};
    }
    if (out != NULL) *out = n;
    return COG_OK;
}

/* Generic context storage is separate from reusable message payload blocks.
 * It is append-only until free, so borrowed immutable context bytes never move. */
static size_t context_namespace_length(const char *name)
{
    if (name == NULL) return 0U;
    size_t n = 0U;
    for (; n <= 127U && name[n] != '\0'; ++n) {
        const unsigned char c = (unsigned char)name[n];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '-')) return 0U;
    }
    return n <= 127U ? n : 0U;
}
static const cog_session_context_binding_t *context_binding_find(
    const cog_session_context_binding_t *bindings, size_t count_, uint64_t id)
{
    for (size_t i = 0U; i < count_; ++i) if (bindings[i].binding_id == id) return &bindings[i];
    return NULL;
}
static bool context_chain_at(const cog_session_context_binding_t *bindings,
    size_t count_, uint64_t selected, uint64_t base, uint64_t anchor)
{
    for (size_t steps = 0U; steps <= count_; ++steps) {
        if (selected == base) return true;
        const cog_session_context_binding_t *b = context_binding_find(bindings, count_, selected);
        if (b == NULL || b->anchor_node_id != anchor || b->previous_binding_id >= b->binding_id) return false;
        selected = b->previous_binding_id;
    }
    return false;
}
cog_result_t cog_session_context_add(cog_session_t *s, const cog_session_context_t *c)
{
    if (s == NULL || c == NULL) return COG_ERROR_NULL_PTR;
    if (s->inspection_only || unresolved(s)) return COG_ERROR_INVALID_STATE;
    const size_t name = context_namespace_length(c->namespace_id);
    if (name == 0U || c->format == 0U || (c->data == NULL) != (c->data_bytes == 0U)) return COG_ERROR_INVALID_ARG;
    if (s->context_high_water == UINT64_MAX) return COG_ERROR_LIMIT;
    if (c->context_id == 0U || c->context_id <= s->context_high_water) return COG_ERROR_INVALID_ARG;
    if (s->context_count == s->max_contexts || c->data_bytes > SIZE_MAX - name - 1U ||
        name + 1U + c->data_bytes > s->max_context_bytes - s->context_bytes) return COG_ERROR_LIMIT;
    cog_session_context_t copy = *c;
    unsigned char *destination = s->context_data + s->context_bytes;
    (void)memcpy(destination, c->namespace_id, name + 1U);
    copy.namespace_id = (const char *)destination;
    destination += name + 1U;
    if (c->data_bytes != 0U) (void)memcpy(destination, c->data, c->data_bytes);
    copy.data = c->data_bytes == 0U ? NULL : destination;
    s->context_bytes += name + 1U + c->data_bytes;
    s->contexts[s->context_count++] = copy;
    s->context_high_water = c->context_id;
    return COG_OK;
}
cog_result_t cog_session_context_view(const cog_session_t *s, uint64_t id, cog_session_context_t *out)
{
    if (s == NULL || out == NULL) return COG_ERROR_NULL_PTR;
    for (size_t i = 0U; i < s->context_count; ++i)
        if (s->contexts[i].context_id == id) { *out = s->contexts[i]; return COG_OK; }
    return COG_ERROR_NOT_FOUND;
}
cog_result_t cog_session_context_publish(cog_session_t *s, const cog_session_context_binding_t *b)
{
    if (s == NULL || b == NULL) return COG_ERROR_NULL_PTR;
    const cog_tool_job_record_t *job = pending_job(s);
    bool frozen_job = job && !(s->turn_event_count && job->state == COG_TOOL_JOB_ACCEPTED);
    const cog_session_node_t *anchor = s->turn_fork_node_id ? find_node(s, s->turn_fork_node_id) : s->active;
    if (s->inspection_only || frozen_job || unresolved(s) || !path_complete(s, anchor, false)) return COG_ERROR_INVALID_STATE;
    if (s->context_binding_high_water == UINT64_MAX) return COG_ERROR_LIMIT;
    if (b->binding_id == 0U || b->binding_id <= s->context_binding_high_water ||
        b->previous_binding_id != s->selected_context_binding_id ||
        b->anchor_node_id != (anchor == NULL ? 0U : anchor->data.node_id)) return COG_ERROR_INVALID_ARG;
    cog_session_context_t context;
    if (cog_session_context_view(s, b->context_id, &context) != COG_OK) return COG_ERROR_NOT_FOUND;
    if (s->context_binding_count == s->max_context_bindings) return COG_ERROR_LIMIT;
    s->context_bindings[s->context_binding_count++] = *b;
    s->context_binding_high_water = b->binding_id;
    s->selected_context_binding_id = b->binding_id;
    return COG_OK;
}
cog_result_t cog_session_context_select(cog_session_t *s, cog_session_node_t *leaf, uint64_t id)
{
    if (s == NULL) return COG_ERROR_NULL_PTR;
    if ((leaf == NULL && s->node_count != 0U) ||
        (leaf != NULL && (!contains(s, leaf) || leaf->child_count != 0U))) return COG_ERROR_INVALID_ARG;
    if (s->inspection_only || pending_job(s) != NULL || unresolved(s) || !path_complete(s, leaf, false)) return COG_ERROR_INVALID_STATE;
    if (id != 0U && context_binding_find(s->context_bindings, s->context_binding_count, id) == NULL)
        return COG_ERROR_NOT_FOUND;
    if (!context_chain_at(s->context_bindings, s->context_binding_count, id,
        leaf == NULL ? 0U : leaf->data.context_binding_id, leaf == NULL ? 0U : leaf->data.node_id))
        return COG_ERROR_INVALID_ARG;
    s->active = leaf; s->selected_context_binding_id = id;
    return COG_OK;
}

/* Validate the persisted identity without touching the filesystem. Offline
 * inspection must also work after the directory has been moved or removed. */
static bool valid_working_directory(const char *path)
{
    if (path == NULL) return true;
    const size_t bytes = strnlen(path, 4096U);
    if (path[0] != '/' || bytes >= 4096U) return false;
    if (bytes == 1U) return true;
    if (path[bytes - 1U] == '/') return false;
    for (const char *part = path + 1; *part != '\0';) {
        size_t length = strcspn(part, "/");
        if (length == 0U || (part[0] == '.' && (length == 1U ||
            (length == 2U && part[1] == '.')))) return false;
        part += length;
        if (*part == '/') ++part;
    }
    cog_message_t text = {.role = COG_MESSAGE_ROLE_USER, .content = path, .content_len = bytes};
    return cog_message_validate(&text) == COG_OK;
}

cog_result_t cog_session_new(cog_session_t **out, const cog_session_config_t *config)
{
    cog_session_t *s;
    char id[96];
    struct timespec ts;
    if (out == NULL) return COG_ERROR_NULL_PTR;
    *out = NULL;
    if (config != NULL && config->id != NULL && config->id[0] == '\0') return COG_ERROR_INVALID_ARG;
    if (config != NULL && ((config->max_contexts == 0U) != (config->max_context_bindings == 0U) ||
        (config->max_contexts == 0U) != (config->max_context_bytes == 0U))) return COG_ERROR_INVALID_ARG;
    if (config != NULL && (config->max_contexts > SIZE_MAX / sizeof(cog_session_context_t) ||
        config->max_context_bindings > SIZE_MAX / sizeof(cog_session_context_binding_t))) return COG_ERROR_LIMIT;
    if (config != NULL) {
        const size_t records = config->max_contexts * sizeof(cog_session_context_t);
        const size_t bindings = config->max_context_bindings * sizeof(cog_session_context_binding_t);
        if (bindings > SIZE_MAX - records || config->max_context_bytes > SIZE_MAX - records - bindings)
            return COG_ERROR_LIMIT;
    }
    if (config != NULL && !valid_working_directory(config->working_directory)) return COG_ERROR_INVALID_ARG;
    s = calloc(1U, sizeof(*s));
    if (s == NULL) return COG_ERROR_NOMEM;
    s->max_nodes = config != NULL && config->max_nodes != 0U ? config->max_nodes : DEFAULT_NODES;
    s->max_calls = config != NULL && config->max_tool_calls_per_message != 0U ? config->max_tool_calls_per_message : DEFAULT_CALLS;
    const size_t payload = config != NULL && config->max_payload_bytes != 0U ? config->max_payload_bytes : DEFAULT_PAYLOAD;
    if (s->max_nodes > SIZE_MAX / sizeof(*s->nodes) ||
        s->max_nodes > SIZE_MAX / sizeof(*s->history) || s->max_nodes > SIZE_MAX / sizeof(*s->snapshot_nodes) ||
        s->max_calls > SIZE_MAX / s->max_nodes || payload < sizeof(arena_block_t) + alignof(max_align_t)) {
        free(s); return COG_ERROR_LIMIT;
    }
    s->ledger_capacity = s->max_nodes * s->max_calls;
    if (s->ledger_capacity > SIZE_MAX / AUDITS_PER_CALL / sizeof(*s->audits) ||
        s->ledger_capacity > SIZE_MAX / sizeof(*s->ledger)) { free(s); return COG_ERROR_LIMIT; }
    s->nodes = calloc(s->max_nodes, sizeof(*s->nodes));
    s->history = calloc(s->max_nodes, sizeof(*s->history));
    s->snapshot_nodes = calloc(s->max_nodes, sizeof(*s->snapshot_nodes));
    s->ledger = calloc(s->ledger_capacity, sizeof(*s->ledger));
    s->audits = calloc(s->ledger_capacity * AUDITS_PER_CALL, sizeof(*s->audits));
    s->arena = malloc(payload);
    if (s->nodes == NULL || s->history == NULL || s->snapshot_nodes == NULL || s->ledger == NULL || s->audits == NULL || s->arena == NULL) {
        cog_session_free(s); return COG_ERROR_NOMEM;
    }
    s->arena_capacity = payload / alignof(max_align_t) * alignof(max_align_t);
    ((arena_block_t *)(void *)s->arena)->info.size = s->arena_capacity;
    ((arena_block_t *)(void *)s->arena)->info.free = true;
    if (config != NULL && config->id != NULL) s->id = strdup(config->id);
    else {
        (void)clock_gettime(CLOCK_REALTIME, &ts);
        (void)snprintf(id, sizeof(id), "%lx-%lx-%lx-%llx", (unsigned long)getpid(),
            (unsigned long)ts.tv_sec, (unsigned long)ts.tv_nsec, (unsigned long long)(uintptr_t)s);
        s->id = strdup(id);
    }
    if (config != NULL && config->working_directory != NULL) {
        s->working_directory = strdup(config->working_directory);
        if (s->working_directory == NULL) { cog_session_free(s); return COG_ERROR_NOMEM; }
    }
    if (s->id == NULL) { cog_session_free(s); return COG_ERROR_NOMEM; }
    if (config != NULL && config->max_contexts != 0U) {
        s->max_contexts = config->max_contexts;
        s->max_context_bindings = config->max_context_bindings;
        s->max_context_bytes = config->max_context_bytes;
        s->contexts = calloc(s->max_contexts, sizeof(*s->contexts));
        s->context_bindings = calloc(s->max_context_bindings, sizeof(*s->context_bindings));
        s->context_data = malloc(s->max_context_bytes);
        if (s->contexts == NULL || s->context_bindings == NULL || s->context_data == NULL) {
            cog_session_free(s); return COG_ERROR_NOMEM;
        }
    }
    if (config != NULL && (config->max_tool_jobs == 0U) != (config->max_tool_job_output_bytes == 0U)) {
        cog_session_free(s); return COG_ERROR_INVALID_ARG;
    }
    if (config != NULL && config->max_tool_jobs != 0U) {
        s->max_tool_jobs = config->max_tool_jobs;
        s->max_tool_job_output_bytes = config->max_tool_job_output_bytes;
        if (s->max_tool_job_output_bytes > SIZE_MAX - 4097U ||
            s->max_tool_jobs > SIZE_MAX / (4097U + s->max_tool_job_output_bytes) ||
            s->max_tool_jobs > SIZE_MAX / sizeof(*s->jobs) ||
            s->max_tool_jobs > SIZE_MAX / sizeof(*s->job_outputs)) {
            cog_session_free(s); return COG_ERROR_LIMIT;
        }
        s->jobs = calloc(s->max_tool_jobs, sizeof(*s->jobs));
        s->job_outputs = calloc(s->max_tool_jobs, sizeof(*s->job_outputs));
        s->job_storage = malloc(s->max_tool_jobs * (4097U + s->max_tool_job_output_bytes));
        if (s->jobs == NULL || s->job_outputs == NULL || s->job_storage == NULL) {
            cog_session_free(s); return COG_ERROR_NOMEM;
        }
    }
    if (config != NULL && config->max_turn_events != 0U) {
        if (config->max_turn_events > SIZE_MAX / sizeof(*s->turn_events)) {
            cog_session_free(s); return COG_ERROR_LIMIT;
        }
        s->turn_events = calloc(config->max_turn_events, sizeof(*s->turn_events));
        s->child_reservations = calloc(config->max_turn_events, sizeof(*s->child_reservations));
        if (!s->turn_events || !s->child_reservations) { cog_session_free(s); return COG_ERROR_NOMEM; }
        s->max_turn_events = config->max_turn_events;
    }
    if (s->max_tool_jobs && s->max_turn_events) {
        /* Job storage already checked the larger (output_bytes + 4097) stride. */
        s->job_event_storage = malloc(s->max_tool_jobs * (s->max_tool_job_output_bytes + 128U));
        if (!s->job_event_storage) { cog_session_free(s); return COG_ERROR_NOMEM; }
    }
    s->next_node_id = 1U;
    s->history_capacity = s->max_nodes;
    *out = s;
    return COG_OK;
}

void cog_session_free(cog_session_t *s)
{
    if (s == NULL) return;
    free(s->job_event_storage);
    free(s->child_reservations);
    free(s->turn_events);
    free(s->working_directory);
    free(s->jobs); free(s->job_outputs); free(s->job_storage);
    free(s->nodes); free(s->arena); free(s->history); free(s->snapshot_nodes);
    free(s->contexts); free(s->context_bindings); free(s->context_data);
    free(s->ledger); free(s->audits); free(s->id); free(s);
}
const char *cog_session_working_directory(const cog_session_t *s)
{
    return s == NULL ? NULL : s->working_directory;
}
const char *cog_session_id(const cog_session_t *s) { return s == NULL ? NULL : s->id; }
bool cog_session_is_empty(const cog_session_t *s) { return s == NULL || s->node_count == 0U; }
cog_session_node_t *cog_session_root(const cog_session_t *s) { return s == NULL ? NULL : s->root; }
cog_session_node_t *cog_session_active(const cog_session_t *s) { return s == NULL ? NULL : s->active; }
cog_session_node_t *cog_node_parent(const cog_session_node_t *n) { return n == NULL ? NULL : n->parent; }
cog_session_node_t *cog_node_first_child(const cog_session_node_t *n) { return n == NULL ? NULL : n->first_child; }
cog_session_node_t *cog_node_next_sibling(const cog_session_node_t *n) { return n == NULL ? NULL : n->next_sibling; }
size_t cog_node_child_count(const cog_session_node_t *n) { return n == NULL ? 0U : n->child_count; }
const cog_node_data_t *cog_node_data(const cog_session_node_t *n) { return n == NULL ? NULL : &n->data; }

cog_result_t cog_session_add_message(cog_session_t *s, cog_session_node_t *parent,
    const cog_message_t *m, cog_session_node_t **out)
{
    if (s == NULL || m == NULL) return COG_ERROR_NULL_PTR;
    return insert(s, parent, m, out, INSERT_MESSAGE, NULL);
}
cog_result_t cog_session_append(cog_session_t *s, const cog_message_t *m, cog_session_node_t **out)
{
    if (s == NULL || m == NULL) return COG_ERROR_NULL_PTR;
    return insert(s, s->active, m, out, INSERT_MESSAGE, NULL);
}

cog_result_t cog_session_append_diagnostic(cog_session_t *s, const cog_message_t *m,
    const cog_turn_diagnostic_t *diagnostic, cog_session_node_t **out)
{
    if (!s || !m || !diagnostic) return COG_ERROR_NULL_PTR;
    if (m->role != COG_MESSAGE_ROLE_ASSISTANT) return COG_ERROR_INVALID_ARG;
    char record[COG_DIAGNOSTIC_BYTES];
    cog_result_t rc = cog_turn_diagnostic_encode(diagnostic, record);
    return rc == COG_OK ? insert(s, s->active, m, out, INSERT_MESSAGE, record) : rc;
}

cog_result_t cog_session_start_turn_request(cog_session_t *s)
{
    if (!s) return COG_ERROR_NULL_PTR;
    if (!s->max_turn_events) return COG_ERROR_UNSUPPORTED;
    if (s->inspection_only || !s->active || s->turn_fork_node_id || unresolved(s) ||
        !path_complete(s, s->active, false)) return COG_ERROR_INVALID_STATE;
    if (s->turn_request_node_id && s->turn_request_node_id != s->active->data.node_id)
        return COG_ERROR_INVALID_STATE;
    s->turn_request_node_id = s->active->data.node_id;
    s->turn_request_started = true;
    return COG_OK;
}

cog_result_t cog_session_select_turn_fork(cog_session_t *s, cog_session_node_t *parent)
{
    if (!s || !parent) return COG_ERROR_NULL_PTR;
    if (!s->max_turn_events) return COG_ERROR_UNSUPPORTED;
    uint64_t high = s->turn_branch_id;
    for (size_t i = 0; i < s->turn_event_count; ++i)
        if (s->turn_events[i].branch_id > high) high = s->turn_events[i].branch_id;
    if (high == UINT64_MAX) return COG_ERROR_LIMIT;
    cog_result_t rc = cog_session_fork(s, parent, NULL);
    if (rc == COG_OK) {
        s->turn_request_node_id = 0;
        s->turn_request_started = false;
        s->turn_branch_id = high + 1U;
        s->turn_fork_node_id = parent->data.node_id;
        s->selected_context_binding_id = parent->data.context_binding_id;
    }
    return rc;
}

cog_result_t cog_session_resume_turn_branch(cog_session_t *s, cog_session_node_t *tip)
{
    if (!s || !tip) return COG_ERROR_NULL_PTR;
    if (!s->max_turn_events) return COG_ERROR_UNSUPPORTED;
    cog_session_snapshot_t state;
    uint64_t branch;
    cog_result_t rc = cog_session_snapshot_view(s, &state);
    if (rc == COG_OK) rc = cog_session_suspended_branch(&state, tip->data.node_id, &branch);
    if (rc == COG_OK) rc = cog_session_fork(s, tip, NULL);
    if (rc == COG_OK) {
        s->turn_branch_id = branch;
        s->turn_fork_node_id = tip->data.node_id;
        s->selected_context_binding_id = tip->data.context_binding_id;
        s->turn_request_node_id = 0;
        s->turn_request_started = false;
    }
    return rc;
}

static bool same_turn_key(const cog_turn_admission_t *entry, uint64_t branch, const cog_turn_event_t *e)
{
    return entry->branch_id == branch && entry->event.kind == e->kind &&
        entry->event.source_id == e->source_id && entry->event.ordinal == e->ordinal;
}

static size_t child_reservation(const cog_session_t *s, uint64_t branch, uint64_t child)
{
    for (size_t i = 0; i < s->child_reservation_count; ++i) {
        const cog_turn_admission_t *row = &s->child_reservations[i];
        if (row->branch_id == branch && row->event.source_id == child) return i;
    }
    return s->child_reservation_count;
}

static size_t available_admissions(const cog_session_t *s)
{
    size_t used = s->turn_event_count + s->child_reservation_count;
    if (pending_job(s) && s->job_event_storage && used < s->max_turn_events) ++used;
    return s->max_turn_events - used;
}

cog_result_t cog_session_reserve_child_result(cog_session_t *s, uint64_t branch,
    uint64_t child, size_t max_bytes)
{
    if (!s) return COG_ERROR_NULL_PTR;
    if (!child || !max_bytes || max_bytes == SIZE_MAX) return COG_ERROR_INVALID_ARG;
    if (s->inspection_only) return COG_ERROR_INVALID_STATE;
    size_t index = child_reservation(s, branch, child);
    if (index < s->child_reservation_count)
        return s->child_reservations[index].event.text_bytes == max_bytes ? COG_OK : COG_ERROR_PROTOCOL;
    for (size_t i = 0; i < s->turn_event_count; ++i) {
        const cog_turn_admission_t *row = &s->turn_events[i];
        if (row->branch_id == branch && row->event.kind == COG_TURN_CHILD_RESULT &&
            row->event.source_id == child) return COG_ERROR_INVALID_STATE;
    }
    if (!available_admissions(s)) return COG_ERROR_AGAIN;
    char *text = arena_alloc(s, max_bytes + 1U);
    if (!text) return COG_ERROR_AGAIN;
    s->child_reservations[s->child_reservation_count++] = (cog_turn_admission_t){.branch_id = branch,
        .event = {.kind=COG_TURN_CHILD_RESULT, .source_id=child, .ordinal=1U, .text=text, .text_bytes=max_bytes}};
    return COG_OK;
}

void cog_session_release_child_result(cog_session_t *s, uint64_t branch, uint64_t child)
{
    if (!s) return;
    size_t index = child_reservation(s, branch, child);
    if (index == s->child_reservation_count) return;
    arena_free(s, (void *)s->child_reservations[index].event.text);
    s->child_reservations[index] = s->child_reservations[--s->child_reservation_count];
}

cog_result_t page_receipt_admit(cog_session_t *s, uint64_t branch,
    const cog_turn_event_t *e, uint64_t *sequence, bool history_checked, bool restoring)
{
    if (!s || !e || !sequence) return COG_ERROR_NULL_PTR;
    if (s->inspection_only) return COG_ERROR_INVALID_STATE;
    char name[COG_TURN_EVENT_NAME_BYTES];
    cog_message_t message;
    cog_result_t rc = cog_turn_event_message(e, name, &message);
    if (rc != COG_OK) return rc;
    page_receipts_t map = {0};
    if (!restoring) {
        rc = page_receipts_read(s->contexts, s->context_count, s->turn_event_count, &map);
        if (rc != COG_OK) return rc;
    }
    for (size_t i = 0; i < s->turn_event_count; ++i) {
        const cog_turn_admission_t *row = &s->turn_events[i];
        if (!same_turn_key(row, branch, e)) continue;
        if (!page_event_content_equal(&row->event, e))
            return COG_ERROR_PROTOCOL;
        *sequence = page_receipt_at(&map,i);
        return COG_OK;
    }
    if (!history_checked && map.ids && (e->kind != COG_TURN_USER || e->ordinal <= map.user))
        return COG_ERROR_UNSUPPORTED;
    if (map.high + (s->turn_event_count - map.count) == UINT64_MAX) return COG_ERROR_LIMIT;
    const cog_tool_job_record_t *pending = pending_job(s);
    if (pending && e->kind == COG_TURN_JOB_RESULT && e->source_id == pending->id)
        return COG_ERROR_INVALID_STATE;
    size_t index = e->kind == COG_TURN_CHILD_RESULT ? child_reservation(s, branch, e->source_id) :
        s->child_reservation_count;
    char *owned = NULL;
    const cog_message_part_t *parts = NULL;
    if (e->part_count) {
        pack_t measure = {0};
        (void)copy_parts(&measure, e->parts, e->part_count);
        if (measure.failed) return COG_ERROR_LIMIT;
        if (!available_admissions(s)) return COG_ERROR_AGAIN;
        pack_t payload = {.base = arena_alloc(s, measure.used)};
        if (!payload.base) return COG_ERROR_AGAIN;
        parts = copy_parts(&payload, e->parts, e->part_count);
    } else if (index < s->child_reservation_count) {
        cog_turn_event_t *reserved = &s->child_reservations[index].event;
        if (e->ordinal != reserved->ordinal || e->text_bytes > reserved->text_bytes) return COG_ERROR_LIMIT;
        owned = (char *)reserved->text;
        shrink_launch_payload(s, owned, e->text_bytes + 1U);
        s->child_reservations[index] = s->child_reservations[--s->child_reservation_count];
    } else {
        if (!available_admissions(s) || e->text_bytes == SIZE_MAX) return COG_ERROR_AGAIN;
        owned = arena_alloc(s, e->text_bytes + 1U);
        if (!owned) return COG_ERROR_AGAIN;
    }
    if (owned) {
        memcpy(owned, e->text, e->text_bytes);
        owned[e->text_bytes] = 0;
    }
    cog_turn_admission_t *row = &s->turn_events[s->turn_event_count++];
    *row = (cog_turn_admission_t){.branch_id = branch, .event = *e};
    row->event.text = owned;
    row->event.parts = parts;
    *sequence = page_receipt_at(&map,s->turn_event_count-1U);
    return COG_OK;
}

cog_result_t cog_session_admit_turn_event(cog_session_t *s, uint64_t branch,
    const cog_turn_event_t *e, uint64_t *sequence)
{
    return page_receipt_admit(s, branch, e, sequence, false, false);
}
cog_result_t cog_session_commit_ready_turn_events(cog_session_t *s, uint64_t branch,
    cog_session_node_t *parent, size_t *committed)
{
    if (!s || !committed) return COG_ERROR_NULL_PTR;
    if (parent && (!contains(s, parent) || !parent->shared)) return COG_ERROR_INVALID_ARG;
    if (branch == s->turn_branch_id && s->turn_fork_node_id) {
        cog_session_node_t *anchor = find_node(s, s->turn_fork_node_id);
        if (!anchor || (parent && parent != anchor)) return COG_ERROR_INVALID_STATE;
        parent = anchor;
    }
    if (!parent) parent = s->active;
    for (size_t i = s->turn_event_count; i > 0; --i) {
        const cog_turn_admission_t *row = &s->turn_events[i - 1U];
        if (row->branch_id != branch || !row->node_id) continue;
        if (!on_path(parent, find_node(s, row->node_id))) return COG_ERROR_INVALID_STATE;
        break;
    }
    size_t count = 0;
    cog_session_node_t *original = s->active, *tail = parent;
    const uint64_t binding = s->selected_context_binding_id, first_id = s->next_node_id;
    for (size_t i = 0; i < s->turn_event_count; ++i) {
        cog_turn_admission_t *row = &s->turn_events[i];
        if (row->branch_id != branch || row->node_id) continue;
        if (s->turn_request_node_id) return COG_ERROR_INVALID_STATE;
        char name[COG_TURN_EVENT_NAME_BYTES];
        cog_message_t message;
        cog_result_t rc = cog_turn_event_message(&row->event, name, &message);
        if (rc == COG_OK) rc = insert(s, tail, &message, &tail, INSERT_MESSAGE, NULL);
        if (rc != COG_OK) {
            /* No external call can observe this private suffix. At a fork
             * the original leaf is on a sibling path, so unlink explicitly. */
            while (tail != parent) {
                cog_session_node_t *prior = tail->parent;
                if (!prior) s->root = NULL;
                else {
                    prior->last_child = tail->prev_sibling;
                    if (tail->prev_sibling) tail->prev_sibling->next_sibling = NULL;
                    else prior->first_child = NULL;
                    --prior->child_count;
                }
                arena_free(s, tail->payload);
                memset(tail, 0, sizeof(*tail));
                --s->node_count;
                tail = prior;
            }
            s->active = original;
            s->selected_context_binding_id = binding;
            s->next_node_id = first_id;
            return rc;
        }
        ++count;
    }
    uint64_t next = first_id;
    for (size_t i = 0; i < s->turn_event_count; ++i) {
        cog_turn_admission_t *row = &s->turn_events[i];
        if (row->branch_id == branch && !row->node_id) row->node_id = next++;
    }
    if (count) {
        s->turn_fork_node_id = 0;
        s->turn_request_node_id = tail->data.node_id;
        s->turn_request_started = false;
    }
    *committed = count;
    return COG_OK;
}

cog_result_t cog_session_append_turn_events(cog_session_t *s,
    const cog_turn_event_t *events, size_t count)
{
    if (s == NULL || events == NULL) return COG_ERROR_NULL_PTR;
    if (count == 0U) return COG_ERROR_INVALID_ARG;
    if (count > s->max_nodes - s->node_count) return COG_ERROR_LIMIT;
    cog_session_node_t *original = s->active;
    if (original != NULL && original->child_count != 0U) return COG_ERROR_INVALID_STATE;
    const uint64_t binding = s->selected_context_binding_id;
    const uint64_t first_id = s->next_node_id;
    for (size_t i = 0U; i < count; ++i) {
        char name[COG_TURN_EVENT_NAME_BYTES];
        cog_message_t message;
        cog_result_t rc = cog_turn_event_message(&events[i], name, &message);
        if (rc == COG_OK) rc = cog_session_append(s, &message, NULL);
        if (rc == COG_OK) continue;
        /* The new linear suffix consists entirely of private, uncommitted
         * input leaves. No external code runs until the batch is complete. */
        while (s->active != original) {
            if (cog_session_discard_node(s, s->active) != COG_OK)
                return COG_ERROR_INDETERMINATE;
        }
        s->selected_context_binding_id = binding;
        s->next_node_id = first_id;
        return rc;
    }
    return COG_OK;
}

static cog_result_t legacy(cog_session_t *s, cog_session_node_t *parent,
    const char *name, const char *text, cog_node_role_t role, cog_session_node_t **out)
{
    cog_message_t m = {0};
    cog_session_node_t *n;
    cog_result_t rc;
    if (s == NULL || text == NULL) return COG_ERROR_NULL_PTR;
    if (unresolved(s)) return COG_ERROR_INVALID_STATE;
    m.role = COG_MESSAGE_ROLE_ASSISTANT; m.content = text; m.content_len = strlen(text); m.name = name;
    rc = insert(s, parent, &m, &n, INSERT_LEGACY_INSPECTION, NULL);
    if (rc != COG_OK) return rc;
    n->data.role = role; n->data.message = NULL;
    n->data.tool_name = n->message.name;
    if (role == COG_NODE_TOOL_CALL) { n->data.tool_args = n->message.content; n->tool_args_len = m.content_len; }
    else { n->data.tool_result = n->message.content; n->tool_result_len = m.content_len; }
    if (out != NULL) *out = n;
    return COG_OK;
}
cog_result_t cog_session_add_tool_call(cog_session_t *s, cog_session_node_t *p,
    const char *name, const char *args, cog_session_node_t **out)
{
    if (name == NULL) return COG_ERROR_NULL_PTR;
    return legacy(s, p, name, args, COG_NODE_TOOL_CALL, out);
}
cog_result_t cog_session_add_tool_result(cog_session_t *s, cog_session_node_t *p,
    const char *text, cog_session_node_t **out)
{
    if (p == NULL) return COG_ERROR_NULL_PTR;
    return legacy(s, p, p->data.tool_name, text, COG_NODE_TOOL_RESULT, out);
}

cog_result_t cog_session_copy_history(const cog_session_t *s, const cog_session_node_t *n,
    cog_message_t *messages, size_t cap, size_t *count)
{
    size_t depth = 0U;
    if (s == NULL || count == NULL || (messages == NULL && cap != 0U)) return COG_ERROR_NULL_PTR;
    if (n == NULL) n = s->active;
    if (n != NULL && !contains(s, n)) return COG_ERROR_INVALID_ARG;
    const cog_tool_job_record_t *pending = pending_job(s);
    if (pending != NULL && pending->state == COG_TOOL_JOB_INDETERMINATE) return COG_ERROR_INVALID_STATE;
    if (s->inspection_only || unresolved(s) || !path_complete(s, n, false)) return COG_ERROR_INVALID_STATE;
    for (const cog_session_node_t *a = n; a != NULL; a = a->parent) {
        if (a->data.message == NULL || a->message.status != COG_MESSAGE_COMPLETE) return COG_ERROR_INVALID_STATE;
        ++depth;
    }
    *count = depth;
    if (depth > cap) return COG_ERROR_OVERFLOW;
    for (const cog_session_node_t *a = n; a != NULL; a = a->parent) messages[--depth] = a->message;
    return COG_OK;
}

cog_result_t cog_session_get_history(const cog_session_t *s, const cog_session_node_t *n,
    const cog_message_t **messages, size_t *count)
{
    cog_result_t rc;
    if (s == NULL || n == NULL || messages == NULL || count == NULL) return COG_ERROR_NULL_PTR;
    rc = cog_session_copy_history(s, n, s->history, s->history_capacity, count);
    if (rc == COG_OK) *messages = s->history;
    return rc;
}

cog_result_t cog_session_fork(cog_session_t *s, cog_session_node_t *n, cog_session_node_t **out)
{
    size_t count;
    if (s == NULL || n == NULL) return COG_ERROR_NULL_PTR;
    if (!contains(s, n)) return COG_ERROR_NOT_FOUND;
    if (pending_job(s) != NULL) return COG_ERROR_INVALID_STATE;
    if (cog_session_copy_history(s, n, s->history, s->history_capacity, &count) != COG_OK)
        return COG_ERROR_INVALID_STATE;
    /* Fork names a shared immutable ancestor; children create divergent branches.
     * Never copy an assistant call to a fresh identity and authorize its effect. */
    for (cog_session_node_t *a = n; a != NULL; a = a->parent) a->shared = true;
    s->forked = true;
    if (n->child_count == 0U) {
        s->active = n; s->selected_context_binding_id = n->data.context_binding_id;
    }
    if (out != NULL) *out = n;
    return COG_OK;
}

static bool legal_transition(cog_tool_execution_state_t previous, cog_tool_execution_state_t next)
{
    return (previous == COG_TOOL_EXECUTION_PROPOSED &&
        (next == COG_TOOL_EXECUTION_STARTED || next == COG_TOOL_EXECUTION_DENIED)) ||
        (previous == COG_TOOL_EXECUTION_STARTED &&
        (next == COG_TOOL_EXECUTION_SUCCEEDED || next == COG_TOOL_EXECUTION_FAILED ||
         next == COG_TOOL_EXECUTION_CANCELLED || next == COG_TOOL_EXECUTION_INDETERMINATE));
}

static cog_result_t audit_add(cog_session_t *s, cog_tool_ledger_record_t *l,
    cog_tool_execution_state_t next, bool explicit_, const char *evidence, size_t length)
{
    if (l->audit_count == AUDITS_PER_CALL || s->audit_high_water == UINT64_MAX) return COG_ERROR_LIMIT;
    cog_tool_audit_record_t *a = (cog_tool_audit_record_t *)l->audit;
    a[l->audit_count++] = (cog_tool_audit_record_t){++s->audit_high_water,
        l->state, next, explicit_, evidence, length};
    l->state = next;
    return COG_OK;
}

cog_result_t cog_session_tool_state(const cog_session_t *s, const cog_session_node_t *n,
    const char *id, cog_tool_execution_state_t *out)
{
    if (s == NULL || n == NULL || id == NULL || out == NULL) return COG_ERROR_NULL_PTR;
    if (!contains(s, n)) return COG_ERROR_INVALID_ARG;
    cog_tool_ledger_record_t *l = find_call(s, n, id);
    if (l == NULL) return COG_ERROR_NOT_FOUND;
    *out = l->state;
    return COG_OK;
}

cog_result_t cog_session_tool_transition(cog_session_t *s, cog_session_node_t *n,
    const char *id, cog_tool_execution_state_t expected, cog_tool_execution_state_t next)
{
    if (s == NULL || n == NULL || id == NULL) return COG_ERROR_NULL_PTR;
    if (!contains(s, n)) return COG_ERROR_INVALID_ARG;
    cog_tool_ledger_record_t *l = find_call(s, n, id);
    if (l == NULL) return COG_ERROR_NOT_FOUND;
    const cog_tool_job_record_t *pending = pending_job(s);
    if (is_job_call(s, l) || (pending != NULL && pending->state == COG_TOOL_JOB_INDETERMINATE)) return COG_ERROR_INVALID_STATE;
    if (s->launch_payload != NULL && s->audit_high_water >= UINT64_MAX - 2U) return COG_ERROR_LIMIT;
    if (s->inspection_only || indeterminate(s) || n->shared || n->message.status != COG_MESSAGE_COMPLETE ||
        !on_path(s->active, n) || l->state != expected || !legal_transition(expected, next))
        return COG_ERROR_INVALID_STATE;
    return audit_add(s, l, next, false, NULL, 0U);
}

cog_result_t cog_session_reconcile_tool(cog_session_t *s, cog_session_node_t *n,
    const char *id, cog_tool_execution_state_t resolution, const cog_message_t *result,
    cog_session_node_t **out)
{
    cog_session_node_t *r;
    cog_result_t rc;
    if (s == NULL || n == NULL || id == NULL || result == NULL) return COG_ERROR_NULL_PTR;
    if (!contains(s, n)) return COG_ERROR_INVALID_ARG;
    cog_tool_ledger_record_t *l = find_call(s, n, id);
    if (l == NULL) return COG_ERROR_NOT_FOUND;
    if (is_job_call(s, l)) return COG_ERROR_INVALID_STATE;
    if (n->shared || !on_path(s->active, n) || l->state != COG_TOOL_EXECUTION_INDETERMINATE)
        return COG_ERROR_INVALID_STATE;
    if ((resolution != COG_TOOL_EXECUTION_SUCCEEDED && resolution != COG_TOOL_EXECUTION_FAILED &&
        resolution != COG_TOOL_EXECUTION_CANCELLED && resolution != COG_TOOL_EXECUTION_ACKNOWLEDGED) ||
        result->role != COG_MESSAGE_ROLE_TOOL || result->tool_call_id == NULL ||
        strcmp(result->tool_call_id, id) != 0 || result->content_len == 0U || result->status != COG_MESSAGE_COMPLETE)
        return COG_ERROR_INVALID_ARG;
    if (l->audit_count == AUDITS_PER_CALL || s->audit_high_water == UINT64_MAX) return COG_ERROR_LIMIT;
    rc = insert(s, s->active, result, &r, INSERT_RECONCILIATION, NULL);
    if (rc != COG_OK) return rc;
    rc = audit_add(s, l, resolution, true, r->message.content, r->message.content_len);
    if (out != NULL) *out = r;
    return rc;
}

static bool valid_text(const char *text, size_t bytes)
{
    const cog_message_t message = {.role = COG_MESSAGE_ROLE_USER, .content = text, .content_len = bytes};
    return text != NULL && cog_message_validate(&message) == COG_OK;
}

static bool valid_outcome(const cog_tool_output_t *out)
{
    return out != NULL && out->status <= COG_OK && out->status > COG_ERROR_INDETERMINATE &&
        out->status != COG_ERROR_AGAIN && out->output_len != SIZE_MAX &&
        valid_text(out->output, out->output_len) && out->output[out->output_len] == '\0';
}

static bool launch_call(const cog_message_t *assistant, const char *id)
{
    if (assistant == NULL) return false;
    for (size_t i = 0U; i < assistant->tool_call_count; ++i) {
        const cog_message_tool_call_t *call = &assistant->tool_calls[i];
        if (strcmp(call->id, id) == 0) return strcmp(call->name, "start_background") == 0;
    }
    return false;
}

static cog_result_t reserve_launch(cog_session_t *s, const char *id)
{
    size_t text = s->max_tool_job_output_bytes < 128U ? 128U : s->max_tool_job_output_bytes;
    const cog_message_t m = {.role = COG_MESSAGE_ROLE_TOOL, .tool_call_id = id,
        .name = "start_background", .content = "", .content_len = text};
    pack_t measure = {0};
    copy_message(&measure, &m, NULL);
    if (measure.failed || s->node_count >= s->max_nodes || s->next_node_id == UINT64_MAX ||
        s->launch_payload != NULL) return COG_ERROR_LIMIT;
    s->launch_payload = arena_alloc(s, measure.used);
    if (s->launch_payload == NULL) return COG_ERROR_LIMIT;
    s->launch_capacity = measure.used;
    return COG_OK;
}

static void copy_job_data(cog_session_t *s, cog_tool_job_record_t *job,
    const cog_tool_output_t *outcome, const char *evidence, size_t bytes)
{
    size_t index = (size_t)(job - s->jobs);
    char *output = s->job_storage + index * (4097U + s->max_tool_job_output_bytes);
    char *proof = output + s->max_tool_job_output_bytes + 1U;
    if (outcome != NULL) {
        memmove(output, outcome->output, outcome->output_len + 1U);
        s->job_outputs[index] = *outcome;
        s->job_outputs[index].output = output;
        if (!outcome->exit_status_known) s->job_outputs[index].exit_status = 0;
        job->outcome = &s->job_outputs[index];
    }
    if (evidence != NULL) {
        memmove(proof, evidence, bytes);
        proof[bytes] = '\0';
        job->evidence = proof;
        job->evidence_bytes = bytes;
    }
}

static void receipt_text(char *buffer, size_t capacity, uint64_t id)
{
    (void)snprintf(buffer, capacity, "{\"job_id\":\"job-%016llx\",\"state\":\"accepted\"}",
        (unsigned long long)id);
}

cog_result_t cog_session_tool_job(const cog_session_t *s, cog_tool_job_id_t id,
    cog_tool_job_record_t *out)
{
    if (s == NULL || out == NULL) return COG_ERROR_NULL_PTR;
    if (id == 0U) return COG_ERROR_INVALID_ARG;
    const cog_tool_job_record_t *job = find_job(s, id);
    if (job == NULL) return COG_ERROR_NOT_FOUND;
    *out = *job;
    return COG_OK;
}

cog_result_t cog_session_tool_job_intent(cog_session_t *s, cog_session_node_t *n,
    const char *id, cog_tool_job_id_t *out)
{
    if (s == NULL || n == NULL || id == NULL || out == NULL) return COG_ERROR_NULL_PTR;
    if (!contains(s, n)) return COG_ERROR_INVALID_ARG;
    cog_tool_ledger_record_t *l = find_call(s, n, id);
    if (l == NULL) return COG_ERROR_NOT_FOUND;
    if (s->inspection_only || indeterminate(s) || n->shared || !on_path(s->active, n) ||
        n->message.status != COG_MESSAGE_COMPLETE || !launch_call(&n->message, id) ||
        l->state != COG_TOOL_EXECUTION_PROPOSED || pending_job(s) != NULL) return COG_ERROR_INVALID_STATE;
    if (s->job_count >= s->max_tool_jobs || s->audit_high_water > UINT64_MAX - 3U) return COG_ERROR_LIMIT;
    if (s->job_event_storage) {
        if (!available_admissions(s)) return COG_ERROR_LIMIT;
        for (size_t i = 0; i < s->turn_event_count; ++i)
            if (s->turn_events[i].event.kind == COG_TURN_JOB_RESULT &&
                s->turn_events[i].event.source_id == s->audit_high_water + 1U)
                return COG_ERROR_INVALID_STATE;
    }
    cog_result_t rc = reserve_launch(s, id);
    if (rc != COG_OK) return rc;
    rc = audit_add(s, l, COG_TOOL_EXECUTION_STARTED, false, NULL, 0U);
    if (rc != COG_OK) {
        arena_free(s, s->launch_payload);
        s->launch_payload = NULL;
        return rc;
    }
    s->jobs[s->job_count++] = (cog_tool_job_record_t){.id = s->audit_high_water,
        .assistant_node_id = n->data.node_id, .call_id = l->call_id, .state = COG_TOOL_JOB_INTENT};
    *out = s->audit_high_water;
    return COG_OK;
}

static cog_result_t close_launch(cog_session_t *s, cog_tool_job_record_t *job,
    const cog_message_t *m, cog_tool_execution_state_t next, bool recovery, cog_session_node_t **out)
{
    cog_session_node_t *assistant = find_node(s, job->assistant_node_id);
    cog_tool_ledger_record_t *l = find_call(s, assistant, job->call_id);
    if (l->audit_count >= AUDITS_PER_CALL || s->audit_high_water == UINT64_MAX) return COG_ERROR_LIMIT;
    if (m->role != COG_MESSAGE_ROLE_TOOL || m->tool_call_id == NULL || strcmp(m->tool_call_id, job->call_id) != 0)
        return COG_ERROR_INVALID_ARG;
    cog_session_node_t *result = NULL;
    cog_result_t rc = insert(s, s->active, m, &result, INSERT_JOB_RESULT, NULL);
    if (rc != COG_OK) return rc;
    if (out != NULL) *out = result;
    return audit_add(s, l, next, recovery, recovery ? result->message.content : NULL,
        recovery ? result->message.content_len : 0U);
}

cog_result_t cog_session_tool_job_accept(cog_session_t *s, cog_tool_job_id_t id)
{
    if (s == NULL) return COG_ERROR_NULL_PTR;
    cog_tool_job_record_t *job = find_job(s, id);
    if (job == NULL) return COG_ERROR_NOT_FOUND;
    if (job->state != COG_TOOL_JOB_INTENT || indeterminate(s)) return COG_ERROR_INVALID_STATE;
    char receipt[128];
    receipt_text(receipt, sizeof(receipt), id);
    const cog_message_t m = {.role = COG_MESSAGE_ROLE_TOOL, .content = receipt,
        .content_len = strlen(receipt), .tool_call_id = job->call_id};
    cog_session_node_t *node = NULL;
    cog_result_t rc = close_launch(s, job, &m, COG_TOOL_EXECUTION_SUCCEEDED, false, &node);
    if (rc == COG_OK) {
        job->receipt_node_id = node->data.node_id;
        job->state = COG_TOOL_JOB_ACCEPTED;
    }
    return rc;
}

static cog_tool_execution_state_t outcome_state(const cog_tool_output_t *out)
{
    if (out == NULL) return COG_TOOL_EXECUTION_ACKNOWLEDGED;
    if (out->status == COG_OK) return COG_TOOL_EXECUTION_SUCCEEDED;
    if (out->status == COG_ERROR_ABORTED) return COG_TOOL_EXECUTION_CANCELLED;
    return COG_TOOL_EXECUTION_FAILED;
}

size_t cog_session_job_event_prefix(char text[128], const cog_tool_output_t *out)
{
    int bytes = snprintf(text, 128U, "status=%d truncated=%u side_effects_possible=%u",
        (int)out->status, (unsigned)out->truncated, (unsigned)out->side_effects_possible);
    if (out->exit_status_known)
        bytes += snprintf(text + bytes, 128U - (size_t)bytes, " exit_status=%d", out->exit_status);
    text[bytes++] = '\n';
    return (size_t)bytes;
}

/* The accepted job owns this descriptor and text reservation until completion.
 * Publishing its result shares the same session checkpoint as the transition. */
static void publish_finished_job(cog_session_t *s, const cog_tool_job_record_t *job)
{
    if (!s->job_event_storage || !job->receipt_node_id) return;
    const cog_tool_output_t *out = job->outcome;
    char *text = s->job_event_storage + (size_t)(job - s->jobs) * (s->max_tool_job_output_bytes + 128U);
    size_t prefix = cog_session_job_event_prefix(text, out);
    memcpy(text + prefix, out->output, out->output_len + 1U);
    s->turn_events[s->turn_event_count++] = (cog_turn_admission_t){.branch_id = s->turn_branch_id,
        .event = {.kind=COG_TURN_JOB_RESULT, .source_id=job->id, .ordinal=1U, .text=text, .text_bytes=(size_t)prefix + out->output_len}};
}

cog_result_t cog_session_tool_job_finish(cog_session_t *s, cog_tool_job_id_t id,
    const cog_tool_output_t *outcome, const cog_message_t *failure)
{
    if (s == NULL || outcome == NULL) return COG_ERROR_NULL_PTR;
    cog_tool_job_record_t *job = find_job(s, id);
    if (job == NULL) return COG_ERROR_NOT_FOUND;
    if (job->state != COG_TOOL_JOB_INTENT && job->state != COG_TOOL_JOB_ACCEPTED) return COG_ERROR_INVALID_STATE;
    if (outcome->output_len > s->max_tool_job_output_bytes) return COG_ERROR_LIMIT;
    if (!valid_outcome(outcome)) return COG_ERROR_INVALID_ARG;
    if (job->state == COG_TOOL_JOB_INTENT) {
        if (failure == NULL || outcome->side_effects_possible || outcome->status == COG_OK)
            return COG_ERROR_INVALID_STATE;
        cog_result_t rc = close_launch(s, job, failure, outcome_state(outcome), false, NULL);
        if (rc != COG_OK) return rc;
    } else if (failure != NULL) return COG_ERROR_INVALID_ARG;
    copy_job_data(s, job, outcome, NULL, 0U);
    job->state = COG_TOOL_JOB_FINISHED;
    publish_finished_job(s, job);
    return COG_OK;
}

cog_result_t cog_session_tool_job_mark_uncertain(cog_session_t *s, cog_tool_job_id_t id)
{
    if (s == NULL) return COG_ERROR_NULL_PTR;
    cog_tool_job_record_t *job = find_job(s, id);
    if (job == NULL) return COG_ERROR_NOT_FOUND;
    if (!open_job(job)) return COG_ERROR_INVALID_STATE;
    if (job->state == COG_TOOL_JOB_INTENT) {
        cog_tool_ledger_record_t *l = find_call(s, find_node(s, job->assistant_node_id), job->call_id);
        cog_result_t rc = audit_add(s, l, COG_TOOL_EXECUTION_INDETERMINATE, false, NULL, 0U);
        if (rc != COG_OK) return rc;
    }
    job->state = COG_TOOL_JOB_INDETERMINATE;
    return COG_OK;
}

cog_result_t cog_session_tool_job_reconcile(cog_session_t *s, cog_tool_job_id_t id,
    const cog_tool_output_t *outcome, const char *evidence, size_t bytes)
{
    if (s == NULL || evidence == NULL) return COG_ERROR_NULL_PTR;
    cog_tool_job_record_t *job = find_job(s, id);
    if (job == NULL) return COG_ERROR_NOT_FOUND;
    if (job->state != COG_TOOL_JOB_INDETERMINATE) return COG_ERROR_INVALID_STATE;
    if (outcome != NULL && outcome->output_len > s->max_tool_job_output_bytes) return COG_ERROR_LIMIT;
    if (bytes == 0U || bytes > 4095U || !valid_text(evidence, bytes) ||
        (outcome != NULL && !valid_outcome(outcome))) return COG_ERROR_INVALID_ARG;
    if (job->receipt_node_id == 0U) {
        char summary[128];
        (void)snprintf(summary, sizeof(summary), "job-%016llx: %s", (unsigned long long)id,
            outcome == NULL ? "unknown outcome acknowledged" : "verified outcome recorded");
        const cog_message_t m = {.role = COG_MESSAGE_ROLE_TOOL, .content = summary,
            .content_len = strlen(summary), .tool_call_id = job->call_id};
        cog_result_t rc = close_launch(s, job, &m, outcome_state(outcome), true, NULL);
        if (rc != COG_OK) return rc;
    }
    copy_job_data(s, job, outcome, evidence, bytes);
    job->state = outcome == NULL ? COG_TOOL_JOB_ACKNOWLEDGED : COG_TOOL_JOB_FINISHED;
    if (outcome) publish_finished_job(s, job);
    return COG_OK;
}

cog_result_t cog_session_discard_node(cog_session_t *s, cog_session_node_t *n)
{
    if (s == NULL || n == NULL) return COG_ERROR_NULL_PTR;
    if (!contains(s, n)) return COG_ERROR_NOT_FOUND;
    for (size_t i = 0; i < s->turn_event_count; ++i)
        if (s->turn_events[i].node_id == n->data.node_id) return COG_ERROR_INVALID_STATE;
    if (n->child_count != 0U || n->shared || n->committed || n->data.message == NULL ||
        n->message.tool_call_count != 0U || n->message.role == COG_MESSAGE_ROLE_TOOL)
        return COG_ERROR_INVALID_STATE;
    for (size_t i = 0U; i < s->context_binding_count; ++i)
        if (s->context_bindings[i].anchor_node_id == n->data.node_id) return COG_ERROR_INVALID_STATE;
    cog_session_node_t *p = n->parent;
    if (s->active == n && p != NULL && p->child_count > 1U) return COG_ERROR_INVALID_STATE;
    if (p == NULL) s->root = NULL;
    else {
        if (p->first_child == n) p->first_child = n->next_sibling;
        if (p->last_child == n) p->last_child = n->prev_sibling;
        --p->child_count;
    }
    if (n->prev_sibling != NULL) n->prev_sibling->next_sibling = n->next_sibling;
    if (n->next_sibling != NULL) n->next_sibling->prev_sibling = n->prev_sibling;
    if (s->active == n) {
        s->active = p; s->selected_context_binding_id = p == NULL ? 0U : p->data.context_binding_id;
    }
    arena_free(s, n->payload);
    (void)memset(n, 0, sizeof(*n));
    --s->node_count;
    return COG_OK;
}

cog_result_t cog_session_reset(cog_session_t *s)
{
    if (s == NULL) return COG_ERROR_NULL_PTR;
    if (s->child_reservation_count != 0U || s->turn_event_count != 0U || s->context_count != 0U || s->context_binding_count != 0U || s->attached || s->forked || s->ledger_count != 0U || s->inspection_only) return COG_ERROR_INVALID_STATE;
    for (size_t i = 0U; i < s->max_nodes; ++i) {
        cog_session_node_t *n = &s->nodes[i];
        if (n->used && (n->committed || n->shared || n->data.message == NULL || n->message.role == COG_MESSAGE_ROLE_TOOL))
            return COG_ERROR_INVALID_STATE;
    }
    for (size_t i = 0U; i < s->max_nodes; ++i) if (s->nodes[i].used) {
        arena_free(s, s->nodes[i].payload); (void)memset(&s->nodes[i], 0, sizeof(s->nodes[i]));
    }
    s->root = NULL; s->active = NULL; s->node_count = 0U; s->history_count = 0U;
    return COG_OK;
}

cog_result_t cog_session_set_timing(cog_session_t *s, cog_session_node_t *n, const cog_timing_t *t)
{
    if (s == NULL || n == NULL || t == NULL) return COG_ERROR_NULL_PTR;
    if (!contains(s, n)) return COG_ERROR_NOT_FOUND;
    if (n->shared || n->committed) return COG_ERROR_INVALID_STATE;
    n->data.timing = *t; return COG_OK;
}
cog_result_t cog_session_set_cost(cog_session_t *s, cog_session_node_t *n, const cog_cost_t *c)
{
    if (s == NULL || n == NULL || c == NULL) return COG_ERROR_NULL_PTR;
    if (!contains(s, n)) return COG_ERROR_NOT_FOUND;
    if (n->shared || n->committed) return COG_ERROR_INVALID_STATE;
    n->data.cost = *c; return COG_OK;
}
double cog_session_cumulative_cost(const cog_session_t *s, const cog_session_node_t *n)
{
    double cost = 0.0;
    if (!contains(s, n)) return 0.0;
    for (; n != NULL; n = n->parent) cost += n->data.cost.total_cost;
    return cost;
}
cog_result_t cog_session_cumulative_timing(const cog_session_t *s, const cog_session_node_t *n, cog_timing_t *out)
{
    cog_timing_t t = {0};
    if (s == NULL || n == NULL || out == NULL) return COG_ERROR_NULL_PTR;
    if (!contains(s, n)) return COG_ERROR_NOT_FOUND;
    for (; n != NULL; n = n->parent) {
        t.request_sent_ms += n->data.timing.request_sent_ms;
        t.first_token_ms += n->data.timing.first_token_ms;
        t.last_token_ms += n->data.timing.last_token_ms;
        t.duration_ms += n->data.timing.duration_ms;
        t.ttft_ms += n->data.timing.ttft_ms;
        t.tokens_per_second += n->data.timing.tokens_per_second;
    }
    *out = t; return COG_OK;
}
const char *cog_session_parent_id(const cog_session_t *s) { return s == NULL ? NULL : s->parent_id; }
cog_result_t cog_session_set_parent(cog_session_t *s, const char *id)
{
    char *copy = NULL;
    if (s == NULL) return COG_ERROR_NULL_PTR;
    if (id != NULL) {
        const size_t len = strlen(id);
        copy = arena_alloc(s, len + 1U);
        if (copy == NULL) return COG_ERROR_LIMIT;
        (void)memcpy(copy, id, len + 1U);
    }
    arena_free(s, s->parent_id); s->parent_id = copy;
    return COG_OK;
}

/* Iterative preorder preserves actual sibling order, including after restores. */
cog_result_t cog_session_snapshot_view(const cog_session_t *s, cog_session_snapshot_t *out)
{
    size_t count = 0U;
    const cog_session_node_t *n;
    if (s == NULL || out == NULL) return COG_ERROR_NULL_PTR;
    n = s->root;
    while (n != NULL) {
        if (count == s->max_nodes) return COG_ERROR_LIMIT;
        s->snapshot_nodes[count++] = n->data;
        if (n->first_child != NULL) n = n->first_child;
        else {
            while (n != NULL && n->next_sibling == NULL) n = n->parent;
            if (n != NULL) n = n->next_sibling;
        }
    }
    cog_session_snapshot_t snapshot = {
        .session_id = s->id, .parent_session_id = s->parent_id, .working_directory = s->working_directory,
        .active_node_id = s->active == NULL ? 0U : s->active->data.node_id,
        .node_id_high_water = s->next_node_id - 1U, .audit_high_water = s->audit_high_water,
        .nodes = s->snapshot_nodes, .node_count = count, .ledger = s->ledger,
        .ledger_count = s->ledger_count, .inspection_only = s->inspection_only,
        .contexts = s->contexts, .context_count = s->context_count,
        .context_bindings = s->context_bindings, .context_binding_count = s->context_binding_count,
        .context_high_water = s->context_high_water,
        .context_binding_high_water = s->context_binding_high_water,
        .selected_context_binding_id = s->selected_context_binding_id,
        .tool_jobs = s->jobs, .tool_job_count = s->job_count,
        .turn_request_node_id = s->turn_request_node_id, .turn_request_started = s->turn_request_started,
        .turn_branch_id = s->turn_branch_id, .turn_fork_node_id = s->turn_fork_node_id,
        .turn_events = s->turn_events, .turn_event_count = s->turn_event_count};
    *out = snapshot;
    return COG_OK;
}

static cog_result_t restore_node(cog_session_t *s, const cog_node_data_t *src)
{
    cog_message_t legacy_message = {0};
    const cog_message_t *m = src->message;
    cog_session_node_t *parent = NULL;
    pack_t measure = {0};
    if (src->node_id == 0U || src->node_id >= s->next_node_id || find_node(s, src->node_id) != NULL ||
        src->role < COG_NODE_SYSTEM || src->role > COG_NODE_TOOL_RESULT ||
        (src->content == NULL && src->content_len != 0U)) return COG_ERROR_PROTOCOL;
    if (src->parent_id == 0U) {
        if (s->root != NULL) return COG_ERROR_PROTOCOL;
    } else {
        parent = find_node(s, src->parent_id);
        if (parent == NULL) return COG_ERROR_PROTOCOL;
    }
    if (m == NULL && src->role <= COG_NODE_ASSISTANT) {
        legacy_message.role = (cog_message_role_t)src->role;
        legacy_message.content = src->content;
        legacy_message.content_len = src->content_len;
        m = &legacy_message;
    }
    if (m != NULL) {
        if (m->tool_call_count > s->max_calls ||
            m->opaque_count > SIZE_MAX / sizeof(cog_message_opaque_t) ||
            m->tool_call_count > SIZE_MAX / sizeof(cog_message_tool_call_t)) return COG_ERROR_LIMIT;
        if (cog_message_validate(m) != COG_OK ||
            src->role != (m->role == COG_MESSAGE_ROLE_TOOL ? COG_NODE_TOOL_RESULT : (cog_node_role_t)m->role))
            return COG_ERROR_PROTOCOL;
        copy_message(&measure, m, NULL);
    } else if (!s->inspection_only) return COG_ERROR_UNSUPPORTED;
    (void)pack_text(&measure, src->content, src->content_len);
    (void)pack_string(&measure, src->tool_name);
    (void)pack_string(&measure, src->tool_args);
    (void)pack_string(&measure, src->tool_result);
    (void)pack_string(&measure, src->raw_request);
    cog_turn_diagnostic_t evidence;
    bool tagged = cog_node_turn_diagnostic(src, &evidence) == COG_OK &&
        strlen(src->raw_response) < COG_DIAGNOSTIC_BYTES;
    if (!tagged) (void)pack_string(&measure, src->raw_response);
    (void)pack_string(&measure, src->model);
    (void)pack_string(&measure, src->provider);
    if (measure.failed) return COG_ERROR_LIMIT;
    void *payload = arena_alloc(s, measure.used == 0U ? 1U : measure.used);
    if (payload == NULL) return COG_ERROR_LIMIT;
    cog_session_node_t *n = &s->nodes[s->node_count];
    pack_t p = {payload, 0U, false};
    n->data = *src;
    n->payload = payload;
    n->committed = true;
    if (m != NULL) {
        copy_message(&p, m, &n->message);
        n->data.message = &n->message;
    }
    n->data.content = pack_text(&p, src->content, src->content_len);
    n->data.tool_name = pack_string(&p, src->tool_name);
    n->data.tool_args = pack_string(&p, src->tool_args);
    n->data.tool_result = pack_string(&p, src->tool_result);
    n->data.raw_request = pack_string(&p, src->raw_request);
    if (tagged) {
        memcpy(n->diagnostic, src->raw_response, strlen(src->raw_response) + 1U);
        n->data.raw_response = n->diagnostic;
    } else n->data.raw_response = pack_string(&p, src->raw_response);
    n->data.model = pack_string(&p, src->model);
    n->data.provider = pack_string(&p, src->provider);
    n->tool_args_len = src->tool_args == NULL ? 0U : strlen(src->tool_args);
    n->tool_result_len = src->tool_result == NULL ? 0U : strlen(src->tool_result);
    link_node(s, parent, n);
    return COG_OK;
}

static cog_result_t restore_ledger(cog_session_t *s, const cog_session_snapshot_t *snapshot)
{
    size_t required = 0U;
    for (size_t i = 0U; i < s->node_count; ++i) {
        const cog_session_node_t *n = &s->nodes[i];
        if (n->data.message != NULL) {
            if (n->message.tool_call_count > SIZE_MAX - required) return COG_ERROR_LIMIT;
            required += n->message.tool_call_count;
        }
    }
    if (required != snapshot->ledger_count) return COG_ERROR_PROTOCOL;
    if (required > s->ledger_capacity) return COG_ERROR_LIMIT;
    for (size_t i = 0U; i < required; ++i) {
        const cog_tool_ledger_record_t *src = &snapshot->ledger[i];
        cog_session_node_t *n = find_node(s, src->assistant_node_id);
        bool match = false;
        if (src->call_id == NULL || src->call_id[0] == '\0' || n == NULL || n->data.message == NULL ||
            n->message.role != COG_MESSAGE_ROLE_ASSISTANT ||
            src->state < COG_TOOL_EXECUTION_PROPOSED || src->state > COG_TOOL_EXECUTION_ACKNOWLEDGED ||
            (src->audit_count != 0U && src->audit == NULL)) return COG_ERROR_PROTOCOL;
        if (src->audit_count > AUDITS_PER_CALL) return COG_ERROR_LIMIT;
        for (size_t k = 0U; k < n->message.tool_call_count; ++k)
            if (strcmp(n->message.tool_calls[k].id, src->call_id) == 0) match = true;
        if (!match || find_call(s, n, src->call_id) != NULL) return COG_ERROR_PROTOCOL;
        cog_tool_execution_state_t state = COG_TOOL_EXECUTION_PROPOSED;
        for (size_t k = 0U; k < src->audit_count; ++k) {
            const cog_tool_audit_record_t *a = &src->audit[k];
            if (a->sequence == 0U || a->sequence > snapshot->audit_high_water || a->previous != state ||
                (k != 0U && a->sequence <= src->audit[k - 1U].sequence) ||
                (a->evidence == NULL && a->evidence_len != 0U)) return COG_ERROR_PROTOCOL;
            const cog_message_t evidence = {.role = COG_MESSAGE_ROLE_USER,
                .content = a->evidence, .content_len = a->evidence_len};
            if (cog_message_validate(&evidence) != COG_OK) return COG_ERROR_PROTOCOL;
            if (a->explicit_reconciliation) {
                if (state != COG_TOOL_EXECUTION_INDETERMINATE || !final_state(a->next) ||
                    a->next == COG_TOOL_EXECUTION_DENIED || a->evidence_len == 0U)
                    return COG_ERROR_PROTOCOL;
            } else if (!legal_transition(state, a->next)) return COG_ERROR_PROTOCOL;
            for (size_t j = 0U; j < i; ++j)
                for (size_t q = 0U; q < s->ledger[j].audit_count; ++q)
                    if (s->ledger[j].audit[q].sequence == a->sequence) return COG_ERROR_PROTOCOL;
            state = a->next;
        }
        if (state != src->state) return COG_ERROR_PROTOCOL;
        cog_tool_ledger_record_t *dst = &s->ledger[i];
        *dst = *src;
        dst->audit = &s->audits[i * AUDITS_PER_CALL];
        for (size_t k = 0U; k < n->message.tool_call_count; ++k)
            if (strcmp(n->message.tool_calls[k].id, src->call_id) == 0) dst->call_id = n->message.tool_calls[k].id;
        for (size_t k = 0U; k < src->audit_count; ++k) {
            cog_tool_audit_record_t a = src->audit[k];
            if (a.evidence != NULL) {
                if (a.evidence_len == SIZE_MAX) return COG_ERROR_LIMIT;
                char *e = arena_alloc(s, a.evidence_len + 1U);
                if (e == NULL) return COG_ERROR_LIMIT;
                (void)memcpy(e, a.evidence, a.evidence_len); e[a.evidence_len] = '\0'; a.evidence = e;
            }
            s->audits[i * AUDITS_PER_CALL + k] = a;
        }
        ++s->ledger_count;
    }
    /* Every result resolves exactly one call on the same nearest assistant path. */
    for (size_t i = 0U; i < s->node_count; ++i) {
        const cog_session_node_t *r = &s->nodes[i];
        if (r->data.message == NULL || r->message.role != COG_MESSAGE_ROLE_TOOL) continue;
        const cog_session_node_t *a = r->parent;
        while (a != NULL && a->data.role != COG_NODE_ASSISTANT) a = a->parent;
        if (a == NULL || find_call(s, a, r->message.tool_call_id) == NULL ||
            result_for(s, a, r->message.tool_call_id) != r || r->message.status != COG_MESSAGE_COMPLETE)
            return COG_ERROR_PROTOCOL;
    }
    for (size_t i = 0U; i < s->ledger_count; ++i) {
        cog_tool_ledger_record_t *l = &s->ledger[i];
        const cog_session_node_t *a = find_node(s, l->assistant_node_id);
        const cog_session_node_t *r = result_for(s, a, l->call_id);
        if (!final_state(l->state) || r == NULL) {
            if (!on_path(s->active, a)) return COG_ERROR_PROTOCOL;
            for (const cog_session_node_t *descendant = s->active; descendant != a; descendant = descendant->parent)
                if (descendant->data.message == NULL || descendant->message.role != COG_MESSAGE_ROLE_TOOL)
                    return COG_ERROR_PROTOCOL;
        }
        if (final_state(l->state) && r == NULL) return COG_ERROR_PROTOCOL;
        if (r != NULL && (!final_state(l->state) || !on_path(r, a))) return COG_ERROR_PROTOCOL;
    }
    s->audit_high_water = snapshot->audit_high_water;
    for (size_t i = 0U; i < s->ledger_count; ++i)
        if (s->ledger[i].state == COG_TOOL_EXECUTION_STARTED) {
            cog_result_t rc = audit_add(s, &s->ledger[i], COG_TOOL_EXECUTION_INDETERMINATE, false, NULL, 0U);
            if (rc != COG_OK) return rc;
        }
    return COG_OK;
}

static cog_result_t restore_jobs(cog_session_t *s, const cog_session_snapshot_t *view)
{
    if (view->tool_job_count > s->max_tool_jobs) return COG_ERROR_LIMIT;
    for (size_t i = 0U; i < view->tool_job_count; ++i) {
        const cog_tool_job_record_t *src = &view->tool_jobs[i];
        if (src->outcome != NULL && src->outcome->output_len > s->max_tool_job_output_bytes)
            return COG_ERROR_LIMIT;
        cog_tool_job_record_t *job = &s->jobs[s->job_count++];
        *job = *src;
        job->call_id = find_call(s, find_node(s, src->assistant_node_id), src->call_id)->call_id;
        copy_job_data(s, job, src->outcome, src->evidence, src->evidence_bytes);
        if (open_job(job)) {
            job->state = COG_TOOL_JOB_INDETERMINATE;
            if (job->receipt_node_id == 0U) {
                cog_result_t rc = reserve_launch(s, job->call_id);
                if (rc != COG_OK) return rc;
            }
        }
    }
    return COG_OK;
}

cog_result_t cog_session_restore(cog_session_t **out, const cog_session_config_t *config,
    const cog_session_snapshot_t *snapshot)
{
    cog_session_t *s = NULL;
    cog_result_t rc;
    if (out == NULL) return COG_ERROR_NULL_PTR;
    *out = NULL;
    if (snapshot == NULL || snapshot->session_id == NULL) return COG_ERROR_NULL_PTR;
    if (snapshot->session_id[0] == '\0' || (config != NULL && config->id != NULL &&
        strcmp(config->id, snapshot->session_id) != 0)) return COG_ERROR_INVALID_ARG;
    if ((snapshot->node_count != 0U && snapshot->nodes == NULL) ||
        (snapshot->ledger_count != 0U && snapshot->ledger == NULL) ||
        ((snapshot->node_count == 0U) != (snapshot->active_node_id == 0U))) return COG_ERROR_PROTOCOL;
    rc = cog_session_snapshot_validate(snapshot);
    if (rc != COG_OK) return rc;
    cog_session_config_t cfg = config == NULL ? (cog_session_config_t){0} : *config;
    if (cfg.working_directory != NULL && (snapshot->working_directory == NULL ||
        strcmp(cfg.working_directory, snapshot->working_directory) != 0)) return COG_ERROR_INVALID_ARG;
    cfg.id = snapshot->session_id;
    cfg.working_directory = snapshot->working_directory;
    rc = cog_session_new(&s, &cfg);
    if (rc != COG_OK) return rc;
    if (snapshot->node_count > s->max_nodes) { rc = COG_ERROR_LIMIT; goto fail; }
    if (snapshot->context_count > s->max_contexts || snapshot->context_binding_count > s->max_context_bindings ||
        ((snapshot->context_high_water != 0U || snapshot->context_binding_high_water != 0U) && s->max_contexts == 0U)) {
        rc = COG_ERROR_LIMIT; goto fail;
    }
    for (size_t i = 0U; i < snapshot->context_count; ++i) {
        rc = cog_session_context_add(s, &snapshot->contexts[i]);
        if (rc != COG_OK) goto fail;
    }
    if (snapshot->context_binding_count != 0U)
        (void)memcpy(s->context_bindings, snapshot->context_bindings,
            snapshot->context_binding_count * sizeof(*s->context_bindings));
    s->context_binding_count = snapshot->context_binding_count;
    s->context_high_water = snapshot->context_high_water;
    s->context_binding_high_water = snapshot->context_binding_high_water;
    s->selected_context_binding_id = snapshot->selected_context_binding_id;
    if (s->job_event_storage && snapshot->turn_event_count == s->max_turn_events) {
        for (size_t i = 0; i < snapshot->tool_job_count; ++i)
            if (open_job(&snapshot->tool_jobs[i]) || snapshot->tool_jobs[i].state == COG_TOOL_JOB_INDETERMINATE) {
                rc = COG_ERROR_LIMIT; goto fail;
            }
    }
    page_receipts_t receipts;
    rc = page_receipts_read(snapshot->contexts, snapshot->context_count, snapshot->turn_event_count, &receipts);
    if (rc != COG_OK) goto fail;
    if (snapshot->turn_event_count > s->max_turn_events) { rc = COG_ERROR_LIMIT; goto fail; }
    for (size_t i = 0U; i < snapshot->turn_event_count; ++i) {
        const cog_turn_admission_t *row = &snapshot->turn_events[i];
        uint64_t sequence;
        rc = page_receipt_admit(s, row->branch_id, &row->event, &sequence, true, true);
        if (rc == COG_OK) s->turn_events[i].node_id = row->node_id;
        if (rc == COG_ERROR_AGAIN) rc = COG_ERROR_LIMIT;
        if (rc != COG_OK) goto fail;
    }
    s->inspection_only = snapshot->inspection_only;
    s->next_node_id = snapshot->node_id_high_water + 1U;
    rc = cog_session_set_parent(s, snapshot->parent_session_id);
    if (rc != COG_OK) goto fail;
    for (size_t i = 0U; i < snapshot->node_count; ++i) {
        rc = restore_node(s, &snapshot->nodes[i]);
        if (rc != COG_OK) goto fail;
    }
    s->active = find_node(s, snapshot->active_node_id);
    if (snapshot->node_count != 0U && (s->active == NULL || s->active->child_count != 0U)) {
        rc = COG_ERROR_PROTOCOL; goto fail;
    }
    s->turn_request_node_id = snapshot->turn_request_node_id;
    s->turn_request_started = snapshot->turn_request_started;
    s->turn_branch_id = snapshot->turn_branch_id;
    s->turn_fork_node_id = snapshot->turn_fork_node_id;
    if (s->turn_fork_node_id) {
        cog_session_node_t *anchor = find_node(s, s->turn_fork_node_id);
        if (!context_chain_at(s->context_bindings, s->context_binding_count, s->selected_context_binding_id,
            anchor->data.context_binding_id, s->turn_fork_node_id))
            s->selected_context_binding_id = anchor->data.context_binding_id;
        for (cog_session_node_t *a = anchor; a; a = a->parent) a->shared = true;
        s->forked = true;
    }
    rc = restore_ledger(s, snapshot);
    if (rc == COG_OK) rc = restore_jobs(s, snapshot);
    if (rc != COG_OK) goto fail;
    *out = s;
    return COG_OK;
fail:
    cog_session_free(s);
    return rc;
}

/* These view-only checks use snapshot arrays as their own bounded lookup table.
 * Store owner/CAS/save admission can validate authoritative records without
 * secretly constructing a temporary heap session. */
static const cog_node_data_t *snapshot_node(const cog_session_snapshot_t *s, uint64_t id)
{
    for (size_t i = 0U; i < s->node_count; ++i) if (s->nodes[i].node_id == id) return &s->nodes[i];
    return NULL;
}
static bool snapshot_path(const cog_session_snapshot_t *s, uint64_t leaf, uint64_t ancestor)
{
    for (size_t depth = 0U; leaf != 0U && depth < s->node_count; ++depth) {
        if (leaf == ancestor) return true;
        const cog_node_data_t *n = snapshot_node(s, leaf);
        if (n == NULL) return false;
        leaf = n->parent_id;
    }
    return false;
}
static const cog_node_data_t *snapshot_assistant(const cog_session_snapshot_t *s, uint64_t parent)
{
    for (size_t depth = 0U; parent != 0U && depth < s->node_count; ++depth) {
        const cog_node_data_t *n = snapshot_node(s, parent);
        if (n == NULL || n->role == COG_NODE_ASSISTANT) return n;
        parent = n->parent_id;
    }
    return NULL;
}
static const cog_tool_ledger_record_t *snapshot_call(const cog_session_snapshot_t *s,
    uint64_t assistant_id, const char *id)
{
    for (size_t i = 0U; i < s->ledger_count; ++i)
        if (s->ledger[i].assistant_node_id == assistant_id && s->ledger[i].call_id != NULL &&
            strcmp(s->ledger[i].call_id, id) == 0) return &s->ledger[i];
    return NULL;
}
static size_t snapshot_results(const cog_session_snapshot_t *s, const cog_tool_ledger_record_t *l)
{
    size_t count_ = 0U;
    for (size_t i = 0U; i < s->node_count; ++i) {
        const cog_node_data_t *n = &s->nodes[i];
        if (n->message == NULL || n->message->role != COG_MESSAGE_ROLE_TOOL ||
            n->message->tool_call_id == NULL || strcmp(n->message->tool_call_id, l->call_id) != 0) continue;
        const cog_node_data_t *a = snapshot_assistant(s, n->parent_id);
        if (a != NULL && a->node_id == l->assistant_node_id) ++count_;
    }
    return count_;
}

static size_t snapshot_path_results(const cog_session_snapshot_t *s, uint64_t leaf,
    const cog_tool_ledger_record_t *l)
{
    size_t count_ = 0U;
    for (size_t depth = 0U; leaf != 0U && depth < s->node_count; ++depth) {
        const cog_node_data_t *n = snapshot_node(s, leaf);
        if (n == NULL) break;
        if (n->message != NULL && n->message->role == COG_MESSAGE_ROLE_TOOL &&
            n->message->tool_call_id != NULL && strcmp(n->message->tool_call_id, l->call_id) == 0) {
            const cog_node_data_t *a = snapshot_assistant(s, n->parent_id);
            if (a != NULL && a->node_id == l->assistant_node_id) ++count_;
        }
        leaf = n->parent_id;
    }
    return count_;
}

static cog_result_t snapshot_contexts(const cog_session_snapshot_t *s)
{
    if ((s->context_count != 0U && s->contexts == NULL) ||
        (s->context_binding_count != 0U && s->context_bindings == NULL)) return COG_ERROR_PROTOCOL;
    uint64_t previous = 0U;
    for (size_t i = 0U; i < s->context_count; ++i) {
        const cog_session_context_t *c = &s->contexts[i];
        if (c->context_id <= previous || c->context_id > s->context_high_water ||
            context_namespace_length(c->namespace_id) == 0U || c->format == 0U ||
            (c->data == NULL) != (c->data_bytes == 0U)) return COG_ERROR_PROTOCOL;
        previous = c->context_id;
    }
    previous = 0U;
    for (size_t i = 0U; i < s->context_binding_count; ++i) {
        const cog_session_context_binding_t *b = &s->context_bindings[i];
        if (b->binding_id <= previous || b->binding_id > s->context_binding_high_water ||
            b->previous_binding_id >= b->binding_id) return COG_ERROR_PROTOCOL;
        bool context = false;
        for (size_t k = 0U; k < s->context_count; ++k)
            if (s->contexts[k].context_id == b->context_id) context = true;
        if (!context || (b->anchor_node_id != 0U && snapshot_node(s, b->anchor_node_id) == NULL)) return COG_ERROR_PROTOCOL;
        if (b->previous_binding_id != 0U) {
            const cog_session_context_binding_t *prior = context_binding_find(s->context_bindings, i, b->previous_binding_id);
            if (prior == NULL || (prior->anchor_node_id != 0U &&
                !snapshot_path(s, b->anchor_node_id, prior->anchor_node_id))) return COG_ERROR_PROTOCOL;
        }
        /* A revision may only advance the context originally recorded at its
         * anchor, through earlier idle revisions at that SAME anchor. */
        const cog_node_data_t *anchor = snapshot_node(s, b->anchor_node_id);
        if (!context_chain_at(s->context_bindings, i, b->previous_binding_id,
            anchor == NULL ? 0U : anchor->context_binding_id, b->anchor_node_id)) return COG_ERROR_PROTOCOL;
        previous = b->binding_id;
    }
    for (size_t i = 0U; i < s->node_count; ++i) {
        const cog_node_data_t *n = &s->nodes[i];
        const cog_node_data_t *parent = snapshot_node(s, n->parent_id);
        if (n->context_binding_id != 0U &&
            context_binding_find(s->context_bindings, s->context_binding_count, n->context_binding_id) == NULL)
            return COG_ERROR_PROTOCOL;
        if (!context_chain_at(s->context_bindings, s->context_binding_count, n->context_binding_id,
            parent == NULL ? 0U : parent->context_binding_id, n->parent_id)) return COG_ERROR_PROTOCOL;
        if (n->message != NULL && n->message->role == COG_MESSAGE_ROLE_TOOL) {
            const cog_node_data_t *a = snapshot_assistant(s, n->parent_id);
            if (a == NULL || n->context_binding_id != a->context_binding_id) return COG_ERROR_PROTOCOL;
        }
    }
    const cog_node_data_t *active_node = snapshot_node(s, s->active_node_id);
    const cog_node_data_t *anchor = snapshot_node(s, s->turn_fork_node_id);
    if (!(anchor && context_chain_at(s->context_bindings, s->context_binding_count,
            s->selected_context_binding_id, anchor->context_binding_id, anchor->node_id)) &&
        !context_chain_at(s->context_bindings, s->context_binding_count, s->selected_context_binding_id,
            active_node == NULL ? 0U : active_node->context_binding_id, s->active_node_id)) return COG_ERROR_PROTOCOL;
    for (size_t i = 0U; i < s->ledger_count; ++i) {
        const cog_tool_ledger_record_t *l = &s->ledger[i];
        if (!final_state(l->state) || snapshot_results(s, l) != 1U) {
            const cog_node_data_t *a = snapshot_node(s, l->assistant_node_id);
            if (a == NULL || s->selected_context_binding_id != a->context_binding_id) return COG_ERROR_PROTOCOL;
        }
    }
    return COG_OK;
}

static cog_result_t snapshot_jobs(const cog_session_snapshot_t *s)
{
    if (s->tool_job_count > s->ledger_count || (s->tool_job_count != 0U && s->tool_jobs == NULL))
        return COG_ERROR_PROTOCOL;
    uint64_t prior = 0U;
    for (size_t i = 0U; i < s->tool_job_count; ++i) {
        const cog_tool_job_record_t *job = &s->tool_jobs[i];
        if (job->call_id == NULL || job->id <= prior || job->state < COG_TOOL_JOB_INTENT ||
            job->state > COG_TOOL_JOB_ACKNOWLEDGED) return COG_ERROR_PROTOCOL;
        prior = job->id;
        const cog_tool_ledger_record_t *call = snapshot_call(s, job->assistant_node_id, job->call_id);
        const cog_node_data_t *assistant = snapshot_node(s, job->assistant_node_id);
        if (call == NULL || assistant == NULL || !launch_call(assistant->message, job->call_id) ||
            call->audit_count == 0U || call->audit[0].next != COG_TOOL_EXECUTION_STARTED ||
            call->audit[0].sequence != job->id) return COG_ERROR_PROTOCOL;
        bool evidence = job->evidence_bytes != 0U;
        if ((job->evidence != NULL) != evidence || job->evidence_bytes > 4095U ||
            (evidence && !valid_text(job->evidence, job->evidence_bytes)) ||
            (evidence && open_job(job)) || (job->state == COG_TOOL_JOB_ACKNOWLEDGED && !evidence) ||
            ((job->outcome != NULL) != (job->state == COG_TOOL_JOB_FINISHED)) ||
            (job->outcome != NULL && !valid_outcome(job->outcome))) return COG_ERROR_PROTOCOL;
        if (open_job(job) && (i + 1U != s->tool_job_count ||
            !snapshot_path(s, s->active_node_id, assistant->node_id) ||
            ((!job->receipt_node_id || !s->turn_event_count) &&
             s->selected_context_binding_id != assistant->context_binding_id))) return COG_ERROR_PROTOCOL;
        if (job->receipt_node_id != 0U) {
            const cog_node_data_t *node = snapshot_node(s, job->receipt_node_id);
            char receipt[128];
            receipt_text(receipt, sizeof(receipt), job->id);
            if (job->state == COG_TOOL_JOB_INTENT || call->state != COG_TOOL_EXECUTION_SUCCEEDED ||
                node == NULL || node->message == NULL || node->message->role != COG_MESSAGE_ROLE_TOOL ||
                snapshot_assistant(s, node->parent_id) != assistant ||
                strcmp(node->message->tool_call_id, job->call_id) != 0 ||
                node->message->content_len != strlen(receipt) ||
                memcmp(node->message->content, receipt, strlen(receipt)) != 0 ||
                (open_job(job) && !snapshot_path(s, s->active_node_id, node->node_id))) return COG_ERROR_PROTOCOL;
        } else {
            cog_tool_execution_state_t expected;
            switch (job->state) {
                case COG_TOOL_JOB_INTENT: expected = COG_TOOL_EXECUTION_STARTED; break;
                case COG_TOOL_JOB_INDETERMINATE: expected = COG_TOOL_EXECUTION_INDETERMINATE; break;
                case COG_TOOL_JOB_ACKNOWLEDGED:
                case COG_TOOL_JOB_FINISHED:
                    expected = outcome_state(job->outcome);
                    if (evidence != call->audit[call->audit_count - 1U].explicit_reconciliation ||
                        (!evidence && (expected == COG_TOOL_EXECUTION_SUCCEEDED || job->outcome->side_effects_possible)))
                        return COG_ERROR_PROTOCOL;
                    break;
                default: return COG_ERROR_PROTOCOL;
            }
            if (call->state != expected) return COG_ERROR_PROTOCOL;
        }
    }
    return COG_OK;
}

cog_result_t cog_session_suspended_branch(const cog_session_snapshot_t *s,
    uint64_t id, uint64_t *branch_id)
{
    if (!s || !branch_id) return COG_ERROR_NULL_PTR;
    const cog_node_data_t *tip = snapshot_node(s, id);
    if (!tip || !tip->message || tip->message->status != COG_MESSAGE_COMPLETE ||
        tip->message->tool_call_count) return COG_ERROR_NOT_FOUND;
    /* A later committed input on this branch is authoritative even if the
     * operator has selected an earlier node that is shared with a fork. */
    uint64_t branch = 0;
    for (const cog_node_data_t *node = tip; node; node = snapshot_node(s, node->parent_id)) {
        bool found = false;
        for (size_t i = 0; i < s->turn_event_count; ++i) {
            if (s->turn_events[i].node_id != node->node_id) continue;
            branch = s->turn_events[i].branch_id;
            found = true;
            break;
        }
        if (found || !node->parent_id || node->parent_id >= node->node_id) break;
    }
    if (branch == s->turn_branch_id) return COG_ERROR_NOT_FOUND;
    bool pending = false;
    for (size_t i = 0; i < s->turn_event_count; ++i) {
        const cog_turn_admission_t *row = &s->turn_events[i];
        if (row->branch_id != branch) continue;
        if (!row->node_id) pending = true;
        else if (!snapshot_path(s, id, row->node_id)) return COG_ERROR_NOT_FOUND;
    }
    if (!pending) return COG_ERROR_NOT_FOUND;
    for (size_t i = 0; i < s->node_count; ++i) {
        if (s->nodes[i].parent_id != id) continue;
        bool other_branch = false;
        for (size_t j = 0; j < s->turn_event_count; ++j)
            if (s->turn_events[j].node_id == s->nodes[i].node_id &&
                s->turn_events[j].branch_id != branch) other_branch = true;
        if (!other_branch) return COG_ERROR_NOT_FOUND;
    }
    *branch_id = branch;
    return COG_OK;
}

cog_result_t cog_session_snapshot_validate(const cog_session_snapshot_t *s)
{
    if (s == NULL || s->session_id == NULL) return COG_ERROR_NULL_PTR;
    if (s->session_id[0] == '\0' || (s->node_count != 0U && s->nodes == NULL) ||
        (s->ledger_count != 0U && s->ledger == NULL) ||
        ((s->node_count == 0U) != (s->active_node_id == 0U))) return COG_ERROR_PROTOCOL;
    if (!valid_working_directory(s->working_directory)) return COG_ERROR_PROTOCOL;
    if ((s->turn_request_started && !s->turn_request_node_id) ||
        (s->turn_request_node_id && (s->turn_fork_node_id || s->turn_request_node_id != s->active_node_id)))
        return COG_ERROR_PROTOCOL;
    if (s->turn_fork_node_id && !snapshot_node(s,s->turn_fork_node_id))
        return COG_ERROR_PROTOCOL;
    if (s->turn_event_count && !s->turn_events) return COG_ERROR_PROTOCOL;
    for (size_t i = 0U; i < s->turn_event_count; ++i) {
        const cog_turn_admission_t *row = &s->turn_events[i];
        char name[COG_TURN_EVENT_NAME_BYTES];
        cog_message_t message;
        if (cog_turn_event_message(&row->event, name, &message) != COG_OK) return COG_ERROR_PROTOCOL;
        if (row->node_id) {
            const cog_node_data_t *node = snapshot_node(s, row->node_id);
            const cog_message_t *m = node ? node->message : NULL;
            if (!m || cog_message_validate(m) != COG_OK) return COG_ERROR_PROTOCOL;
            cog_turn_event_t stored = {.text = m->content, .text_bytes = m->content_len,
                .parts = m->parts, .part_count = m->part_count, .requested_outputs = m->requested_outputs};
            if (m->role != COG_MESSAGE_ROLE_USER || !page_event_content_equal(&stored, &row->event) ||
                (m->name == NULL) != (message.name == NULL) ||
                (m->name && strcmp(m->name, message.name))) return COG_ERROR_PROTOCOL;
        }
        if (row->node_id) {
            for (size_t j = i; j > 0; --j) {
                const cog_turn_admission_t *prior = &s->turn_events[j - 1U];
                if (prior->branch_id != row->branch_id) continue;
                if (!prior->node_id || prior->node_id >= row->node_id ||
                    !snapshot_path(s, row->node_id, prior->node_id)) return COG_ERROR_PROTOCOL;
                break;
            }
        }
        for (size_t j = 0U; j < i; ++j)
            if ((row->node_id && s->turn_events[j].node_id == row->node_id) || same_turn_key(&s->turn_events[j], row->branch_id, &row->event)) return COG_ERROR_PROTOCOL;
    }
    if (s->node_id_high_water == UINT64_MAX) return COG_ERROR_LIMIT;
    size_t roots = 0U, expected_ledger = 0U;
    bool active = s->node_count == 0U;
    for (size_t i = 0U; i < s->node_count; ++i) {
        const cog_node_data_t *n = &s->nodes[i];
        if (n->node_id == 0U || n->node_id > s->node_id_high_water || n->role < COG_NODE_SYSTEM ||
            n->role > COG_NODE_TOOL_RESULT || (n->content == NULL && n->content_len != 0U)) return COG_ERROR_PROTOCOL;
        bool parent = n->parent_id == 0U;
        for (size_t k = 0U; k < i; ++k) {
            if (s->nodes[k].node_id == n->node_id) return COG_ERROR_PROTOCOL;
            if (s->nodes[k].node_id == n->parent_id) parent = true;
        }
        if (!parent || (n->parent_id == 0U && ++roots != 1U)) return COG_ERROR_PROTOCOL;
        if (n->node_id == s->active_node_id) active = true;
        if (n->parent_id == s->active_node_id && s->active_node_id != 0U) return COG_ERROR_PROTOCOL;
        if (n->message == NULL) {
            if (n->role > COG_NODE_ASSISTANT) {
                if (!s->inspection_only) return COG_ERROR_UNSUPPORTED;
            } else {
                const cog_message_t legacy_message = {.role = (cog_message_role_t)n->role,
                    .content = n->content, .content_len = n->content_len};
                if (cog_message_validate(&legacy_message) != COG_OK) return COG_ERROR_PROTOCOL;
            }
        } else {
            const cog_message_t *m = n->message;
            if (cog_message_validate(m) != COG_OK || n->role !=
                (m->role == COG_MESSAGE_ROLE_TOOL ? COG_NODE_TOOL_RESULT : (cog_node_role_t)m->role)) return COG_ERROR_PROTOCOL;
            if (m->tool_call_count > SIZE_MAX - expected_ledger) return COG_ERROR_LIMIT;
            expected_ledger += m->tool_call_count;
        }
    }
    if (!active || (s->node_count != 0U && roots != 1U) || expected_ledger != s->ledger_count) return COG_ERROR_PROTOCOL;
    for (size_t i = 0U; i < s->ledger_count; ++i) {
        const cog_tool_ledger_record_t *l = &s->ledger[i];
        const cog_node_data_t *n = snapshot_node(s, l->assistant_node_id);
        if (n == NULL || n->message == NULL || n->message->role != COG_MESSAGE_ROLE_ASSISTANT ||
            l->call_id == NULL || l->call_id[0] == '\0' ||
            l->state < COG_TOOL_EXECUTION_PROPOSED || l->state > COG_TOOL_EXECUTION_ACKNOWLEDGED ||
            (l->audit_count != 0U && l->audit == NULL)) return COG_ERROR_PROTOCOL;
        if (l->audit_count > AUDITS_PER_CALL) return COG_ERROR_LIMIT;
        bool call = false;
        for (size_t k = 0U; k < n->message->tool_call_count; ++k)
            if (strcmp(n->message->tool_calls[k].id, l->call_id) == 0) call = true;
        if (!call) return COG_ERROR_PROTOCOL;
        for (size_t k = 0U; k < i; ++k)
            if (s->ledger[k].assistant_node_id == l->assistant_node_id && strcmp(s->ledger[k].call_id, l->call_id) == 0)
                return COG_ERROR_PROTOCOL;
        cog_tool_execution_state_t state_ = COG_TOOL_EXECUTION_PROPOSED;
        for (size_t k = 0U; k < l->audit_count; ++k) {
            const cog_tool_audit_record_t *a = &l->audit[k];
            if (a->sequence == 0U || a->sequence > s->audit_high_water || a->previous != state_ ||
                (k != 0U && a->sequence <= l->audit[k - 1U].sequence)) return COG_ERROR_PROTOCOL;
            const cog_message_t evidence = {.role = COG_MESSAGE_ROLE_USER,
                .content = a->evidence, .content_len = a->evidence_len};
            if (cog_message_validate(&evidence) != COG_OK) return COG_ERROR_PROTOCOL;
            if (a->explicit_reconciliation) {
                if (a->previous != COG_TOOL_EXECUTION_INDETERMINATE || !final_state(a->next) ||
                    a->next == COG_TOOL_EXECUTION_DENIED || a->evidence_len == 0U) return COG_ERROR_PROTOCOL;
            } else if (!legal_transition(state_, a->next)) return COG_ERROR_PROTOCOL;
            for (size_t j = 0U; j < i; ++j)
                for (size_t q = 0U; q < s->ledger[j].audit_count; ++q)
                    if (s->ledger[j].audit[q].sequence == a->sequence) return COG_ERROR_PROTOCOL;
            state_ = a->next;
        }
        if (state_ != l->state) return COG_ERROR_PROTOCOL;
        const size_t results = snapshot_results(s, l);
        if (final_state(l->state)) { if (results != 1U) return COG_ERROR_PROTOCOL; }
        else {
            if (results != 0U || !snapshot_path(s, s->active_node_id, l->assistant_node_id)) return COG_ERROR_PROTOCOL;
            uint64_t descendant = s->active_node_id;
            while (descendant != l->assistant_node_id) {
                const cog_node_data_t *d = snapshot_node(s, descendant);
                if (d == NULL || d->message == NULL || d->message->role != COG_MESSAGE_ROLE_TOOL) return COG_ERROR_PROTOCOL;
                descendant = d->parent_id;
            }
        }
    }
    for (size_t i = 0U; i < s->node_count; ++i) {
        const cog_node_data_t *n = &s->nodes[i];
        bool leaf = true;
        for (size_t k = i + 1U; k < s->node_count; ++k)
            if (s->nodes[k].parent_id == n->node_id) leaf = false;
        const bool new_work = n->message == NULL || n->message->role != COG_MESSAGE_ROLE_TOOL;
        for (size_t k = 0U; k < s->ledger_count; ++k) {
            const cog_tool_ledger_record_t *l = &s->ledger[k];
            /* Starting another message requires a completed parent context. */
            if (new_work && snapshot_path(s, n->parent_id, l->assistant_node_id) &&
                (!final_state(l->state) || snapshot_path_results(s, n->parent_id, l) != 1U))
                return COG_ERROR_PROTOCOL;
            /* Every retained leaf includes its own finalized results. Only the
             * active leaf may carry an unresolved assistant turn. */
            if (leaf && snapshot_path(s, n->node_id, l->assistant_node_id)) {
                if (final_state(l->state)) {
                    if (snapshot_path_results(s, n->node_id, l) != 1U) return COG_ERROR_PROTOCOL;
                } else if (n->node_id != s->active_node_id) return COG_ERROR_PROTOCOL;
            }
        }
        if (n->message == NULL || n->message->role != COG_MESSAGE_ROLE_TOOL) continue;
        const cog_node_data_t *a = snapshot_assistant(s, n->parent_id);
        if (a == NULL || n->message->status != COG_MESSAGE_COMPLETE ||
            snapshot_call(s, a->node_id, n->message->tool_call_id) == NULL) return COG_ERROR_PROTOCOL;
    }
    cog_result_t rc = snapshot_contexts(s);
    return rc == COG_OK ? snapshot_jobs(s) : rc;
}

void cog_session_mark_committed(const cog_session_t *session)
{
    if (session == NULL) return;
    cog_session_t *s = (cog_session_t *)session;
    for (size_t i = 0U; i < s->max_nodes; ++i)
        if (s->nodes[i].used) s->nodes[i].committed = true;
}
