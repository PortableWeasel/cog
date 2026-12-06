/** @file session_store_codec.c
 * @brief Bounded explicit-endian persistence records and legacy migration.
 */
#define _POSIX_C_SOURCE 200809L
#include "session_store_codec.h"
#include <ctype.h>
#include <errno.h>
#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdalign.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* IEEE binary64 is part of this version's wire profile, never native ABI. */
_Static_assert(sizeof(double) == sizeof(uint64_t), "v2 requires binary64 double");
_Static_assert(DBL_MANT_DIG == 53 && DBL_MAX_EXP == 1024, "v2 requires IEEE binary64");

typedef struct wire {
    unsigned char *output;
    const unsigned char *input;
    size_t capacity;
    size_t at;
    cog_store_codec_workspace_t *scratch;
    cog_result_t error;
} wire_t;

static void *scratch(cog_store_codec_workspace_t *w, size_t size)
{
    const size_t a = alignof(max_align_t);
    if (w->used > w->capacity) return NULL;
    const size_t residue = ((size_t)((uintptr_t)w->data % a) + w->used % a) % a;
    const size_t padding = (a - residue) % a;
    if (padding > w->capacity - w->used) return NULL;
    const size_t at = w->used + padding;
    if (size > w->capacity - at) return NULL;
    void *p = w->data + at;
    (void)memset(p, 0, size);
    w->used = at + size;
    return p;
}

static void bytes(wire_t *w, void *value, size_t size)
{
    if (w->error != COG_OK) return;
    if (size > w->capacity - w->at) {
        w->error = w->input == NULL ? COG_ERROR_LIMIT : COG_ERROR_PROTOCOL;
        return;
    }
    if (size != 0U) {
        if (w->input != NULL) (void)memcpy(value, w->input + w->at, size);
        else if (w->output != NULL) (void)memcpy(w->output + w->at, value, size);
    }
    w->at += size;
}

static void u64(wire_t *w, uint64_t *value)
{
    unsigned char data[8] = {0};
    if (w->input == NULL)
        for (size_t k = 0U; k < 8U; ++k) data[k] = (unsigned char)(*value >> (k * 8U));
    bytes(w, data, sizeof(data));
    if (w->input != NULL && w->error == COG_OK) {
        *value = 0U;
        for (size_t k = 0U; k < 8U; ++k) *value |= (uint64_t)data[k] << (k * 8U);
    }
}
static void boolean(wire_t *w, bool *value)
{
    unsigned char v = *value ? 1U : 0U;
    bytes(w, &v, 1U);
    if (v > 1U) w->error = COG_ERROR_PROTOCOL;
    if (w->input != NULL) *value = v != 0U;
}
static void number(wire_t *w, double *value)
{
    uint64_t bits = 0U;
    if (w->input == NULL) (void)memcpy(&bits, value, sizeof(bits));
    u64(w, &bits);
    if (w->input != NULL) (void)memcpy(value, &bits, sizeof(bits));
}
static void count(wire_t *w, size_t *value)
{
    uint64_t v = (uint64_t)*value;
    u64(w, &v);
    if (v > SIZE_MAX || (w->input != NULL && v > w->capacity - w->at)) w->error = COG_ERROR_PROTOCOL;
    if (w->error == COG_OK) *value = (size_t)v;
}
static void *array(wire_t *w, size_t count_, size_t element)
{
    if (w->error != COG_OK) return NULL;
    if (count_ > SIZE_MAX / element) { w->error = COG_ERROR_LIMIT; return NULL; }
    void *p = scratch(w->scratch, count_ * element);
    if (p == NULL) w->error = COG_ERROR_LIMIT;
    return p;
}

/* Presence is explicit: NULL differs from a present empty byte/string value.
 * A terminator is wire data and checked, never read beyond length. */
static void blob(wire_t *w, const unsigned char **data, size_t *length)
{
    bool present = *data != NULL;
    boolean(w, &present);
    if (!present) {
        if (w->input != NULL) { *data = NULL; *length = 0U; }
        else if (*length != 0U) w->error = COG_ERROR_PROTOCOL;
        return;
    }
    count(w, length);
    if (w->error != COG_OK) return;
    if (*length >= w->capacity - w->at) { w->error = w->input == NULL ? COG_ERROR_LIMIT : COG_ERROR_PROTOCOL; return; }
    if (w->input != NULL) {
        *data = w->input + w->at;
        w->at += *length;
    } else {
        if (*length != 0U && w->output != NULL) (void)memcpy(w->output + w->at, *data, *length);
        w->at += *length;
    }
    unsigned char zero = 0U;
    bytes(w, &zero, 1U);
    if (zero != 0U) w->error = COG_ERROR_PROTOCOL;
}
static void text(wire_t *w, const char **data, size_t *length)
{
    const unsigned char *p = (const unsigned char *)*data;
    blob(w, &p, length);
    if (w->input != NULL) *data = (const char *)p;
}
static void string(wire_t *w, const char **value)
{
    size_t length = w->input == NULL && *value != NULL ? strlen(*value) : 0U;
    text(w, value, &length);
    if (w->input != NULL && w->error == COG_OK && *value != NULL && memchr(*value, '\0', length) != NULL)
        w->error = COG_ERROR_PROTOCOL;
}

static void usage(wire_t *w, cog_usage_t *u)
{
    boolean(w, &u->tokens_known); u64(w, &u->input_tokens); u64(w, &u->output_tokens);
    boolean(w, &u->reasoning_tokens_known); u64(w, &u->reasoning_tokens);
    boolean(w, &u->cost_known); number(w, &u->cost); string(w, &u->currency);
}
/* The extension bit versions the individual record. Legacy readers reject
 * the unknown role before attempting to parse any following fields. Keeping
 * the tag local lets earlier text records share a journal with new records. */
#define ORDERED_PARTS_TAG (UINT64_C(1) << 63)

static void ordered_parts(wire_t *w, const cog_message_part_t **parts, size_t *length, uint32_t *outputs)
{
    uint64_t requested = *outputs;
    u64(w, &requested);
    if (requested > UINT32_MAX) { w->error = COG_ERROR_PROTOCOL; return; }
    *outputs = (uint32_t)requested;
    count(w, length);
    if (w->error != COG_OK) return;
    if (!*length || (!w->input && !*parts)) { w->error = COG_ERROR_PROTOCOL; return; }
    cog_message_part_t *decoded = w->input ? array(w, *length, sizeof(*decoded)) : NULL;
    if (w->input) *parts = decoded;
    for (size_t i = 0; i < *length && w->error == COG_OK; ++i) {
        cog_message_part_t part = w->input ? (cog_message_part_t){0} : (*parts)[i];
        uint64_t kind = (uint64_t)part.kind;
        u64(w, &kind);
        if (kind > COG_PART_VIDEO) { w->error = COG_ERROR_PROTOCOL; return; }
        part.kind = (cog_part_kind_t)kind;
        if (part.kind == COG_PART_TEXT) text(w, &part.text, &part.text_len);
        else {
            string(w, &part.asset_id);
            string(w, &part.mime_type);
            u64(w, &part.byte_size);
        }
        if (decoded) decoded[i] = part;
    }
}
static void message(wire_t *w, cog_message_t *m)
{
    uint64_t role = (uint64_t)m->role, status = (uint64_t)m->status;
    if (!w->input && m->part_count) role |= ORDERED_PARTS_TAG;
    u64(w, &role); u64(w, &status);
    bool extended = (role & ORDERED_PARTS_TAG) != 0;
    role &= ~ORDERED_PARTS_TAG;
    if (role > COG_MESSAGE_ROLE_TOOL || status > COG_MESSAGE_FAILED) { w->error = COG_ERROR_PROTOCOL; return; }
    m->role = (cog_message_role_t)role; m->status = (cog_message_status_t)status;
    text(w, &m->content, &m->content_len); string(w, &m->name); string(w, &m->tool_call_id);
    usage(w, &m->usage);
    count(w, &m->tool_call_count);
    cog_message_tool_call_t *calls = w->input == NULL ? NULL : array(w, m->tool_call_count, sizeof(*calls));
    if (w->input != NULL) m->tool_calls = calls;
    if (w->error != COG_OK) return;
    if (m->tool_call_count != 0U && m->tool_calls == NULL) { w->error = COG_ERROR_PROTOCOL; return; }
    for (size_t k = 0U; k < m->tool_call_count && w->error == COG_OK; ++k) {
        cog_message_tool_call_t c = w->input == NULL ? m->tool_calls[k] : (cog_message_tool_call_t){0};
        string(w, &c.id); string(w, &c.name); text(w, &c.arguments, &c.arguments_len);
        if (w->input != NULL) calls[k] = c;
    }
    count(w, &m->opaque_count);
    cog_message_opaque_t *opaque = w->input == NULL ? NULL : array(w, m->opaque_count, sizeof(*opaque));
    if (w->input != NULL) m->opaque = opaque;
    if (w->error != COG_OK) return;
    if (m->opaque_count != 0U && m->opaque == NULL) { w->error = COG_ERROR_PROTOCOL; return; }
    for (size_t k = 0U; k < m->opaque_count && w->error == COG_OK; ++k) {
        cog_message_opaque_t o = w->input == NULL ? m->opaque[k] : (cog_message_opaque_t){0};
        string(w, &o.namespace_id); string(w, &o.format); blob(w, &o.data, &o.size);
        if (w->input != NULL) opaque[k] = o;
    }
    if (extended && w->error == COG_OK) ordered_parts(w, &m->parts, &m->part_count, &m->requested_outputs);
    if (w->error == COG_OK && cog_message_validate(m) != COG_OK) w->error = COG_ERROR_PROTOCOL;
}

static void node(wire_t *w, cog_node_data_t *n)
{
    uint64_t role = (uint64_t)n->role;
    u64(w, &n->node_id); u64(w, &n->parent_id); u64(w, &role);
    if (role > COG_NODE_TOOL_RESULT) { w->error = COG_ERROR_PROTOCOL; return; }
    n->role = (cog_node_role_t)role;
    text(w, &n->content, &n->content_len);
    string(w, &n->tool_name); string(w, &n->tool_args); string(w, &n->tool_result);
    string(w, &n->raw_request); string(w, &n->raw_response);
    uint64_t chunks = (uint64_t)n->chunk_count;
    u64(w, &chunks);
    if (chunks > SIZE_MAX) w->error = COG_ERROR_PROTOCOL;
    n->chunk_count = (size_t)chunks;
    u64(w, &n->timing.request_sent_ms); u64(w, &n->timing.first_token_ms);
    u64(w, &n->timing.last_token_ms); u64(w, &n->timing.duration_ms);
    u64(w, &n->timing.ttft_ms); number(w, &n->timing.tokens_per_second);
    u64(w, &n->cost.input_tokens); u64(w, &n->cost.output_tokens);
    number(w, &n->cost.cost_per_input_token); number(w, &n->cost.cost_per_output_token);
    number(w, &n->cost.total_cost); boolean(w, &n->cost.tokens_known); boolean(w, &n->cost.total_cost_known);
    string(w, &n->model); string(w, &n->provider);
    bool present = n->message != NULL;
    boolean(w, &present);
    if (!present || w->error != COG_OK) return;
    cog_message_t m = w->input == NULL ? *n->message : (cog_message_t){0};
    message(w, &m);
    if (w->input != NULL && w->error == COG_OK) {
        cog_message_t *owned = array(w, 1U, sizeof(*owned));
        if (owned != NULL) { *owned = m; n->message = owned; }
    }
}
static void audit(wire_t *w, cog_tool_audit_record_t *a)
{
    uint64_t previous = (uint64_t)a->previous, next = (uint64_t)a->next;
    u64(w, &a->sequence); u64(w, &previous); u64(w, &next);
    if (previous > COG_TOOL_EXECUTION_ACKNOWLEDGED || next > COG_TOOL_EXECUTION_ACKNOWLEDGED) {
        w->error = COG_ERROR_PROTOCOL; return;
    }
    a->previous = (cog_tool_execution_state_t)previous; a->next = (cog_tool_execution_state_t)next;
    boolean(w, &a->explicit_reconciliation); text(w, &a->evidence, &a->evidence_len);
}
static void ledger(wire_t *w, cog_tool_ledger_record_t *l)
{
    uint64_t state = (uint64_t)l->state;
    u64(w, &l->assistant_node_id); string(w, &l->call_id); u64(w, &state);
    if (state > COG_TOOL_EXECUTION_ACKNOWLEDGED) { w->error = COG_ERROR_PROTOCOL; return; }
    l->state = (cog_tool_execution_state_t)state;
    count(w, &l->audit_count);
    cog_tool_audit_record_t *records = w->input == NULL ? NULL : array(w, l->audit_count, sizeof(*records));
    if (w->input != NULL) l->audit = records;
    if (w->error != COG_OK) return;
    if (l->audit_count != 0U && l->audit == NULL) { w->error = COG_ERROR_PROTOCOL; return; }
    for (size_t k = 0U; k < l->audit_count && w->error == COG_OK; ++k) {
        cog_tool_audit_record_t a = w->input == NULL ? l->audit[k] : (cog_tool_audit_record_t){0};
        audit(w, &a); if (w->input != NULL) records[k] = a;
    }
}
/* V4 signed scalars use two's complement little endian, independent of the
 * host signed representation. Reject non-representable values before casting. */
static void signed_int(wire_t *w, int *value)
{
    uint64_t raw = (uint64_t)(int64_t)*value;
    u64(w, &raw);
    if (w->input == NULL || w->error != COG_OK) return;
    if (raw <= (uint64_t)INT_MAX) *value = (int)raw;
    else if (raw >= (uint64_t)(int64_t)INT_MIN) *value = -1 - (int)(UINT64_MAX - raw);
    else w->error = COG_ERROR_PROTOCOL;
}

static void job_record(wire_t *w, cog_tool_job_record_t *j)
{
    uint64_t state = (uint64_t)j->state;
    u64(w, &j->id); u64(w, &j->assistant_node_id); string(w, &j->call_id);
    u64(w, &j->receipt_node_id); u64(w, &state); string(w, &j->evidence);
    if (w->error != COG_OK) return;
    if (j->id == 0U || j->assistant_node_id == 0U || j->call_id == NULL || *j->call_id == 0 ||
        state > COG_TOOL_JOB_ACKNOWLEDGED || (j->evidence != NULL && *j->evidence == 0)) {
        w->error = COG_ERROR_PROTOCOL; return;
    }
    j->state = (cog_tool_job_state_t)state;
    size_t evidence_len = j->evidence == NULL ? 0U : strlen(j->evidence);
    if (evidence_len > 4095U || (w->input == NULL && evidence_len != j->evidence_bytes)) {
        w->error = COG_ERROR_PROTOCOL; return;
    }
    j->evidence_bytes = evidence_len;
    if (j->state != COG_TOOL_JOB_FINISHED) {
        if (j->outcome != NULL) w->error = COG_ERROR_PROTOCOL;
        return;
    }
    if (w->input == NULL && j->outcome == NULL) { w->error = COG_ERROR_PROTOCOL; return; }
    cog_tool_output_t o = w->input == NULL ? *j->outcome : (cog_tool_output_t){0};
    int status = (int)o.status;
    uint64_t flags = (o.truncated ? 1U : 0U) | (o.side_effects_possible ? 2U : 0U) |
        (o.exit_status_known ? 4U : 0U);
    signed_int(w, &status); u64(w, &flags); signed_int(w, &o.exit_status); string(w, &o.output);
    if (w->error != COG_OK) return;
    if (status > COG_OK || status <= COG_ERROR_INDETERMINATE || status == COG_ERROR_AGAIN ||
        flags > 7U || ((flags & 4U) == 0U && o.exit_status != 0) || o.output == NULL ||
        (w->input == NULL && strlen(o.output) != o.output_len)) {
        w->error = COG_ERROR_PROTOCOL; return;
    }
    if (w->input != NULL) {
        o.status = (cog_result_t)status;
        o.truncated = (flags & 1U) != 0U; o.side_effects_possible = (flags & 2U) != 0U;
        o.exit_status_known = (flags & 4U) != 0U; o.output_len = strlen(o.output);
        cog_tool_output_t *out = array(w, 1U, sizeof(*out));
        if (out != NULL) { *out = o; j->outcome = out; }
    }
}

static void context_record(wire_t *w, cog_session_context_t *c)
{
    uint64_t format = c->format;
    u64(w, &c->context_id); string(w, &c->namespace_id); u64(w, &format);
    blob(w, &c->data, &c->data_bytes);
    if (w->error != COG_OK) return;
    if (format == 0U || format > UINT32_MAX || c->namespace_id == NULL || c->namespace_id[0] == '\0' ||
        ((c->data == NULL) != (c->data_bytes == 0U))) {
        w->error = COG_ERROR_PROTOCOL;
        return;
    }
    c->format = (uint32_t)format;
}

static void binding_record(wire_t *w, cog_session_context_binding_t *b)
{
    u64(w, &b->binding_id); u64(w, &b->previous_binding_id);
    u64(w, &b->anchor_node_id); u64(w, &b->context_id);
}

static void admission_record(wire_t *w, cog_turn_admission_t *row)
{
    uint64_t kind = (uint64_t)row->event.kind;
    if (!w->input && row->event.part_count) kind |= ORDERED_PARTS_TAG;
    u64(w, &row->branch_id); u64(w, &row->node_id); u64(w, &kind);
    bool extended = (kind & ORDERED_PARTS_TAG) != 0;
    kind &= ~ORDERED_PARTS_TAG;
    if (kind > COG_TURN_CHILD_RESULT) { w->error = COG_ERROR_PROTOCOL; return; }
    row->event.kind = (cog_turn_event_kind_t)kind;
    u64(w, &row->event.source_id); u64(w, &row->event.ordinal);
    text(w, &row->event.text, &row->event.text_bytes);
    if (extended && w->error == COG_OK)
        ordered_parts(w, &row->event.parts, &row->event.part_count, &row->event.requested_outputs);
}

static void snapshot(wire_t *w, cog_session_snapshot_t *s, bool early_inbox)
{
    unsigned char magic[8] = {'C','O','G','S','N','A','P','2'};
    if (w->input == NULL) {
        bool context = s->context_count != 0U || s->context_binding_count != 0U ||
            s->context_high_water != 0U || s->context_binding_high_water != 0U ||
            s->selected_context_binding_id != 0U;
        for (size_t i = 0U; s->nodes != NULL && i < s->node_count && !context; ++i)
            context = s->nodes[i].context_binding_id != 0U;
        if (s->turn_request_node_id) magic[7] = '7';
        else if (s->turn_event_count || s->turn_branch_id) magic[7] = '6';
        else if (s->working_directory != NULL) magic[7] = '5';
        else if (s->tool_job_count != 0U) magic[7] = '4';
        else if (context) magic[7] = '3';
    }
    bytes(w, magic, sizeof(magic));
    if (w->error != COG_OK) return;
    if (memcmp(magic, "COGSNAP", 7U) != 0 || (magic[7] < '2' || magic[7] > '7')) {
        w->error = COG_ERROR_UNSUPPORTED; return;
    }
    const bool v3 = magic[7] >= '3';
    string(w, &s->session_id); string(w, &s->parent_session_id);
    if (magic[7] >= '5') {
        string(w, &s->working_directory);
        if (magic[7] == '5' && s->working_directory == NULL) { w->error = COG_ERROR_PROTOCOL; return; }
    }
    u64(w, &s->active_node_id); u64(w, &s->node_id_high_water); u64(w, &s->audit_high_water);
    boolean(w, &s->inspection_only); count(w, &s->node_count);
    cog_node_data_t *nodes = w->input == NULL ? NULL : array(w, s->node_count, sizeof(*nodes));
    if (w->input != NULL) s->nodes = nodes;
    if (w->error != COG_OK) return;
    if (s->node_count != 0U && s->nodes == NULL) { w->error = COG_ERROR_PROTOCOL; return; }
    for (size_t k = 0U; k < s->node_count && w->error == COG_OK; ++k) {
        cog_node_data_t n = w->input == NULL ? s->nodes[k] : (cog_node_data_t){0};
        node(w, &n); if (w->input != NULL) nodes[k] = n;
    }
    count(w, &s->ledger_count);
    cog_tool_ledger_record_t *records = w->input == NULL ? NULL : array(w, s->ledger_count, sizeof(*records));
    if (w->input != NULL) s->ledger = records;
    if (w->error != COG_OK) return;
    if (s->ledger_count != 0U && s->ledger == NULL) { w->error = COG_ERROR_PROTOCOL; return; }
    for (size_t k = 0U; k < s->ledger_count && w->error == COG_OK; ++k) {
        cog_tool_ledger_record_t l = w->input == NULL ? s->ledger[k] : (cog_tool_ledger_record_t){0};
        ledger(w, &l); if (w->input != NULL) records[k] = l;
    }
    if (!v3 || w->error != COG_OK) return;
    u64(w, &s->context_high_water); u64(w, &s->context_binding_high_water);
    u64(w, &s->selected_context_binding_id); count(w, &s->context_count);
    cog_session_context_t *contexts = w->input == NULL ? NULL : array(w, s->context_count, sizeof(*contexts));
    if (w->input != NULL) s->contexts = contexts;
    if (w->error != COG_OK) return;
    if (s->context_count != 0U && s->contexts == NULL) { w->error = COG_ERROR_PROTOCOL; return; }
    for (size_t k = 0U; k < s->context_count && w->error == COG_OK; ++k) {
        cog_session_context_t c = w->input == NULL ? s->contexts[k] : (cog_session_context_t){0};
        context_record(w, &c);
        if (w->input != NULL) contexts[k] = c;
    }
    count(w, &s->context_binding_count);
    cog_session_context_binding_t *bindings = w->input == NULL ? NULL :
        array(w, s->context_binding_count, sizeof(*bindings));
    if (w->input != NULL) s->context_bindings = bindings;
    if (w->error != COG_OK) return;
    if (s->context_binding_count != 0U && s->context_bindings == NULL) { w->error = COG_ERROR_PROTOCOL; return; }
    for (size_t k = 0U; k < s->context_binding_count && w->error == COG_OK; ++k) {
        cog_session_context_binding_t b = w->input == NULL ? s->context_bindings[k] : (cog_session_context_binding_t){0};
        binding_record(w, &b);
        if (w->input != NULL) bindings[k] = b;
    }
    size_t node_bindings = s->node_count;
    count(w, &node_bindings);
    if (w->error != COG_OK) return;
    if (node_bindings != s->node_count) { w->error = COG_ERROR_PROTOCOL; return; }
    for (size_t k = 0U; k < node_bindings && w->error == COG_OK; ++k) {
        uint64_t node_id = s->nodes[k].node_id, binding_id = s->nodes[k].context_binding_id;
        u64(w, &node_id); u64(w, &binding_id);
        if (node_id != s->nodes[k].node_id) { w->error = COG_ERROR_PROTOCOL; return; }
        if (w->input != NULL) nodes[k].context_binding_id = binding_id;
    }
    if (magic[7] < '4' || w->error != COG_OK) return;
    count(w, &s->tool_job_count);
    if (w->error != COG_OK) return;
    if ((s->tool_job_count == 0U && magic[7] == '4') ||
        (s->tool_job_count != 0U && w->input == NULL && s->tool_jobs == NULL)) {
        w->error = COG_ERROR_PROTOCOL; return;
    }
    cog_tool_job_record_t *jobs = w->input == NULL ? NULL : array(w, s->tool_job_count, sizeof(*jobs));
    if (w->input != NULL) s->tool_jobs = jobs;
    uint64_t previous_id = 0U;
    for (size_t i = 0U; i < s->tool_job_count && w->error == COG_OK; ++i) {
        cog_tool_job_record_t j = w->input == NULL ? s->tool_jobs[i] : (cog_tool_job_record_t){0};
        job_record(w, &j);
        if (w->error != COG_OK) return;
        if (j.id <= previous_id) { w->error = COG_ERROR_PROTOCOL; return; }
        if (w->input != NULL) jobs[i] = j;
        previous_id = j.id;
    }
    if (magic[7] < '6' || w->error != COG_OK) return;
    if (!early_inbox) { u64(w, &s->turn_branch_id); u64(w, &s->turn_fork_node_id); }
    count(w, &s->turn_event_count);
    if ((!s->turn_event_count && !s->turn_branch_id && magic[7] == '6') || (!w->input && s->turn_event_count && !s->turn_events)) { w->error = COG_ERROR_PROTOCOL; return; }
    cog_turn_admission_t *rows = w->input ? array(w, s->turn_event_count, sizeof(*rows)) : NULL;
    if (w->input) s->turn_events = rows;
    for (size_t i = 0; i < s->turn_event_count && w->error == COG_OK; ++i) {
        cog_turn_admission_t row = w->input ? (cog_turn_admission_t){0} : s->turn_events[i];
        admission_record(w, &row);
        if (w->input) rows[i] = row;
    }
    if (magic[7] == '7') {
        u64(w, &s->turn_request_node_id);
        boolean(w, &s->turn_request_started);
        if (!s->turn_request_node_id) w->error = COG_ERROR_PROTOCOL;
    }

}

cog_result_t cog_store_codec_encode(const cog_session_snapshot_t *s,
    unsigned char *output, size_t capacity, size_t *out_size)
{
    if (s == NULL || output == NULL || out_size == NULL) return COG_ERROR_NULL_PTR;
    cog_session_snapshot_t copy = *s;
    wire_t w = {output, NULL, capacity, 0U, NULL, COG_OK};
    snapshot(&w, &copy, false);
    if (w.error == COG_OK) *out_size = w.at;
    return w.error;
}
cog_result_t cog_store_codec_decode(const unsigned char *input, size_t size,
    cog_store_codec_workspace_t *workspace, cog_session_snapshot_t *out)
{
    if (input == NULL || workspace == NULL || out == NULL || workspace->data == NULL) return COG_ERROR_NULL_PTR;
    cog_session_snapshot_t decoded = {0};
    wire_t w = {NULL, input, size, 0U, workspace, COG_OK};
    size_t initial = workspace->used;
    snapshot(&w, &decoded, false);
    if ((w.error != COG_OK || w.at != size) && size >= 8U && !memcmp(input, "COGSNAP6", 8U)) {
        /* The first V6 writer stored the rows immediately after the jobs. */
        workspace->used = initial;
        decoded = (cog_session_snapshot_t){0};
        w = (wire_t){NULL, input, size, 0U, workspace, COG_OK};
        snapshot(&w, &decoded, true);
    }
    if (w.error == COG_OK && w.at != size) return COG_ERROR_PROTOCOL;
    if (w.error == COG_OK) *out = decoded;
    return w.error;
}

cog_result_t cog_store_codec_measure(const cog_session_snapshot_t *s, size_t capacity, size_t *out_size)
{
    cog_session_snapshot_t copy = *s;
    wire_t w = {NULL, NULL, capacity, 0U, NULL, COG_OK};
    snapshot(&w, &copy, false);
    if (w.error == COG_OK) *out_size = w.at;
    return w.error;
}

/* Journal layouts have fixed-width counts even when there are no changed rows. */
static void log_size(wire_t *w, size_t *size)
{
    uint64_t n = (uint64_t)*size;
    u64(w, &n);
    if (n > SIZE_MAX) w->error = COG_ERROR_PROTOCOL;
    if (w->error == COG_OK) *size = (size_t)n;
}

static void log_layout(wire_t *w, cog_session_snapshot_t *s, bool early_inbox)
{
    /* UINT64_MAX is never a valid node ID. Older layouts start with the
     * active node directly and remain byte-identical for sessions without events. */
    uint64_t first = (s->turn_event_count || s->turn_branch_id) ? UINT64_MAX : s->active_node_id;
    u64(w, &first);
    if (first == UINT64_MAX) {
        if (!early_inbox) { u64(w, &s->turn_branch_id); u64(w, &s->turn_fork_node_id); }
        log_size(w, &s->turn_event_count);
        if (!s->turn_event_count && !s->turn_branch_id) { w->error = COG_ERROR_PROTOCOL; return; }
        u64(w, &s->active_node_id);
    } else s->active_node_id = first;
    u64(w, &s->node_id_high_water); u64(w, &s->audit_high_water);
    u64(w, &s->context_high_water); u64(w, &s->context_binding_high_water);
    u64(w, &s->selected_context_binding_id); boolean(w, &s->inspection_only);
    log_size(w, &s->node_count); log_size(w, &s->ledger_count);
    log_size(w, &s->context_count); log_size(w, &s->context_binding_count);
    log_size(w, &s->tool_job_count);
}

/* The two experimental V6 headers used the same marker. Walk the bounded
 * row envelopes to distinguish them without allocating or altering the index. */
static bool log_envelopes(wire_t w, const cog_session_snapshot_t *s, bool first)
{
    if (first) {
        size_t size = 0;
        log_size(&w, &size);
        if (!size || size > w.capacity - w.at) return false;
        w.at += size;
    }
    const size_t totals[] = {s->node_count, s->ledger_count, s->context_count,
        s->context_binding_count, s->tool_job_count, s->turn_event_count};
    for (size_t section = 0; section < (s->turn_event_count ? 6U : 5U); ++section) {
        bool aliases = false;
        if (section == 1U) boolean(&w, &aliases);
        while (w.error == COG_OK) {
            uint64_t index = 0;
            u64(&w, &index);
            if (index == UINT64_MAX) break;
            if (index >= totals[section]) return false;
            size_t bytes = 0;
            log_size(&w, &bytes);
            if (!bytes && aliases) bytes = 8U;
            if (!bytes || bytes > w.capacity - w.at) return false;
            w.at += bytes;
        }
    }
    if (w.error == COG_OK && w.at < w.capacity) {
        uint64_t id = 0;
        bool started = false;
        u64(&w, &id); boolean(&w, &started);
        if (!id || id != s->active_node_id) return false;
    }
    return w.error == COG_OK && w.at == w.capacity;
}

static void read_log_layout(wire_t *w, cog_session_snapshot_t *s, bool first)
{
    wire_t start = *w;
    log_layout(w, s, false);
    static const unsigned char legacy[8] = {255,255,255,255,255,255,255,255};
    if (start.capacity < sizeof(legacy) || memcmp(start.input, legacy, sizeof(legacy))) return;
    if (w->error == COG_OK && (!s->turn_branch_id || log_envelopes(*w, s, first))) return;
    *w = start;
    *s = (cog_session_snapshot_t){0};
    log_layout(w, s, true);
    if (w->error == COG_OK && !log_envelopes(*w, s, first)) w->error = COG_ERROR_PROTOCOL;
}

static void log_node(wire_t *w, cog_node_data_t *n)
{
    node(w, n);
    u64(w, &n->context_binding_id);
}

static size_t log_row_begin(wire_t *w, uint64_t index)
{
    u64(w, &index);
    size_t at = w->at, zero = 0U;
    log_size(w, &zero);
    return at;
}

static void log_row_end(wire_t *w, size_t at)
{
    if (w->error != COG_OK) return;
    wire_t patch = *w;
    patch.at = at;
    size_t size = w->at - at - sizeof(uint64_t);
    log_size(&patch, &size);
}

static void log_section_end(wire_t *w)
{
    uint64_t end = UINT64_MAX;
    u64(w, &end);
}

static bool same_ledger_key(const cog_tool_ledger_record_t *a, const cog_tool_ledger_record_t *b)
{
    return a->assistant_node_id == b->assistant_node_id && strcmp(a->call_id, b->call_id) == 0;
}

static void log_write_ledger(wire_t *w, const cog_session_snapshot_t *s,
    const cog_session_snapshot_t *old)
{
    bool aliases = false;
    size_t flag_at = w->at;
    boolean(w, &aliases);
    for (size_t i = 0U; i < s->ledger_count && w->error == COG_OK; ++i) {
        cog_tool_ledger_record_t row = s->ledger[i];
        size_t prior = i;
        if (prior >= old->ledger_count || !same_ledger_key(&row, &old->ledger[prior])) {
            for (prior = 0U; prior < old->ledger_count; ++prior)
                if (same_ledger_key(&row, &old->ledger[prior])) break;
        }
        if (prior < old->ledger_count && row.audit_count == old->ledger[prior].audit_count) {
            if (prior != i) {
                (void)log_row_begin(w, (uint64_t)i); /* Size zero denotes an alias. */
                log_size(w, &prior);
                aliases = true;
            }
        } else {
            size_t at = log_row_begin(w, (uint64_t)i);
            ledger(w, &row);
            log_row_end(w, at);
        }
    }
    if (w->error == COG_OK && aliases) w->output[flag_at] = 1U;
    log_section_end(w);
}

cog_result_t cog_store_log_encode(const cog_session_snapshot_t *s,
    const cog_session_snapshot_t *previous, unsigned char *output, size_t capacity,
    size_t *out_size)
{
    const cog_session_snapshot_t empty = {0};
    const cog_session_snapshot_t *old = previous == NULL ? &empty : previous;
    wire_t w = {output, NULL, capacity, 0U, NULL, COG_OK};
    cog_session_snapshot_t layout = *s;
    log_layout(&w, &layout, false);
    if (previous == NULL) {
        size_t at = w.at, zero = 0U;
        log_size(&w, &zero);
        string(&w, &layout.session_id); string(&w, &layout.parent_session_id);
        if (layout.working_directory != NULL) string(&w, &layout.working_directory);
        log_row_end(&w, at);
    }
    size_t old_node = 0U;
    for (size_t i = 0U; i < s->node_count && w.error == COG_OK; ++i) {
        cog_node_data_t row = s->nodes[i];
        if (old_node < old->node_count && row.node_id == old->nodes[old_node].node_id) {
            ++old_node;
            continue;
        }
        size_t at = log_row_begin(&w, (uint64_t)i);
        log_node(&w, &row);
        log_row_end(&w, at);
    }
    log_section_end(&w);
    log_write_ledger(&w, s, old);
    for (size_t i = old->context_count; i < s->context_count && w.error == COG_OK; ++i) {
        cog_session_context_t row = s->contexts[i];
        size_t at = log_row_begin(&w, (uint64_t)i);
        context_record(&w, &row);
        log_row_end(&w, at);
    }
    log_section_end(&w);
    for (size_t i = old->context_binding_count; i < s->context_binding_count && w.error == COG_OK; ++i) {
        cog_session_context_binding_t row = s->context_bindings[i];
        size_t at = log_row_begin(&w, (uint64_t)i);
        binding_record(&w, &row);
        log_row_end(&w, at);
    }
    log_section_end(&w);
    for (size_t i = 0U; i < s->tool_job_count && w.error == COG_OK; ++i) {
        cog_tool_job_record_t row = s->tool_jobs[i];
        if (i < old->tool_job_count && old->tool_jobs[i].state == row.state) continue;
        size_t at = log_row_begin(&w, (uint64_t)i);
        job_record(&w, &row);
        log_row_end(&w, at);
    }
    log_section_end(&w);
    if (s->turn_event_count) {
        for (size_t i = 0; i < s->turn_event_count && w.error == COG_OK; ++i) {
            if (i < old->turn_event_count && old->turn_events[i].node_id == s->turn_events[i].node_id) continue;
            cog_turn_admission_t row = s->turn_events[i];
            size_t at = log_row_begin(&w, (uint64_t)i);
            admission_record(&w, &row);
            log_row_end(&w, at);
        }
        log_section_end(&w);
    }
    if (layout.turn_request_node_id) {
        u64(&w, &layout.turn_request_node_id);
        boolean(&w, &layout.turn_request_started);
    }
    if (w.error == COG_OK) *out_size = w.at;
    return w.error;
}

cog_result_t cog_store_log_index_init(cog_store_log_index_t *index,
    const unsigned char *input, size_t size, bool first, cog_store_codec_workspace_t *workspace)
{
    wire_t w = {NULL, input, size, 0U, workspace, COG_OK};
    *index = (cog_store_log_index_t){0};
    cog_session_snapshot_t *s = &index->layout;
    read_log_layout(&w, s, first);
    const size_t width = sizeof(cog_store_log_span_t);
    index->nodes = array(&w, s->node_count, width);
    index->ledger = array(&w, s->ledger_count, width);
    index->prior_ledger = array(&w, s->ledger_count, width);
    index->contexts = array(&w, s->context_count, width);
    index->bindings = array(&w, s->context_binding_count, width);
    if (s->turn_event_count) index->events = array(&w, s->turn_event_count, width);
    index->jobs = array(&w, s->tool_job_count, width);
    return w.error;
}

static cog_store_log_span_t log_span(wire_t *w, uint64_t offset, size_t size)
{
    if (w->error != COG_OK || size == 0U || size > w->capacity - w->at ||
        UINT64_MAX - offset < w->at) {
        w->error = COG_ERROR_PROTOCOL;
        return (cog_store_log_span_t){0};
    }
    cog_store_log_span_t span = {offset + w->at, size};
    w->at += size;
    return span;
}

typedef enum log_row_mode {
    LOG_INSERT, LOG_REPLACE, LOG_EXTEND
} log_row_mode_t;

static void log_apply_section(wire_t *w, uint64_t offset, cog_store_log_span_t *rows,
    size_t *count_, size_t total, log_row_mode_t mode, const cog_store_log_span_t *prior)
{
    size_t count = *count_, prior_count = count, next = 0U;
    while (w->error == COG_OK) {
        uint64_t index = 0U;
        u64(w, &index);
        if (index == UINT64_MAX || w->error != COG_OK) break;
        if (index < next || index > count || index >= total ||
            (mode == LOG_INSERT && count == total) || (mode == LOG_EXTEND && index != count)) {
            w->error = COG_ERROR_PROTOCOL;
            return;
        }
        size_t at = (size_t)index, size = 0U;
        log_size(w, &size);
        cog_store_log_span_t span;
        if (size == 0U && prior != NULL) {
            size_t alias = 0U;
            log_size(w, &alias);
            if (w->error != COG_OK) return;
            if (alias >= prior_count) { w->error = COG_ERROR_PROTOCOL; return; }
            span = prior[alias];
        } else {
            span = log_span(w, offset, size);
            if (w->error != COG_OK) return;
        }
        if (mode == LOG_INSERT) {
            (void)memmove(rows + at + 1U, rows + at, (count - at) * sizeof(*rows));
            ++count;
        } else if (at == count) ++count;
        rows[at] = span;
        next = at + 1U;
    }
    if (count != total) w->error = COG_ERROR_PROTOCOL;
    if (w->error == COG_OK) *count_ = count;
}

cog_result_t cog_store_log_index_apply(cog_store_log_index_t *index,
    const unsigned char *input, size_t size, uint64_t offset)
{
    wire_t w = {NULL, input, size, 0U, NULL, COG_OK};
    cog_session_snapshot_t step = {0};
    read_log_layout(&w, &step, index->identity.size == 0);
    if (w.error != COG_OK) return w.error;
    const cog_session_snapshot_t *cap = &index->layout;
    if (step.node_count > cap->node_count || step.ledger_count > cap->ledger_count ||
        step.context_count > cap->context_count || step.context_binding_count > cap->context_binding_count ||
        step.tool_job_count > cap->tool_job_count || step.turn_event_count > cap->turn_event_count) return COG_ERROR_PROTOCOL;
    if (index->identity.size == 0U) {
        size_t length = 0U;
        log_size(&w, &length);
        index->identity = log_span(&w, offset, length);
    }
    log_apply_section(&w, offset, index->nodes, &index->node_count, step.node_count, LOG_INSERT, NULL);
    bool aliases = false;
    boolean(&w, &aliases);
    if (w.error != COG_OK) return w.error;
    if (aliases && index->ledger_count != 0U)
        (void)memcpy(index->prior_ledger, index->ledger, index->ledger_count * sizeof(*index->ledger));
    log_apply_section(&w, offset, index->ledger, &index->ledger_count, step.ledger_count,
        LOG_REPLACE, aliases ? index->prior_ledger : NULL);
    log_apply_section(&w, offset, index->contexts, &index->context_count, step.context_count, LOG_EXTEND, NULL);
    log_apply_section(&w, offset, index->bindings, &index->binding_count, step.context_binding_count, LOG_EXTEND, NULL);
    log_apply_section(&w, offset, index->jobs, &index->job_count, step.tool_job_count, LOG_REPLACE, NULL);
    if (step.turn_event_count)
        log_apply_section(&w, offset, index->events, &index->event_count, step.turn_event_count, LOG_REPLACE, NULL);
    else if (index->event_count) return COG_ERROR_PROTOCOL;
    if (w.error == COG_OK && w.at < size) {
        u64(&w, &step.turn_request_node_id);
        boolean(&w, &step.turn_request_started);
        if (!step.turn_request_node_id || step.turn_request_node_id != step.active_node_id)
            return COG_ERROR_PROTOCOL;
    }
    index->layout.turn_request_node_id = step.turn_request_node_id;
    index->layout.turn_request_started = step.turn_request_started;
    if (w.error == COG_OK && w.at != size) return COG_ERROR_PROTOCOL;
    return w.error;
}

static wire_t log_record(cog_store_log_span_t span, cog_store_log_read_fn read, void *context,
    cog_store_codec_workspace_t *payload, cog_store_codec_workspace_t *descriptors)
{
    wire_t w = {NULL, payload->data + payload->used, span.size, 0U, descriptors, COG_OK};
    if (span.size > payload->capacity - payload->used) w.error = COG_ERROR_LIMIT;
    else {
        w.error = read(context, span.offset, payload->data + payload->used, span.size);
        if (w.error == COG_OK) payload->used += span.size;
    }
    return w;
}

static cog_result_t log_record_end(const wire_t *w)
{
    if (w->error != COG_OK) return w->error;
    return w->at == w->capacity ? COG_OK : COG_ERROR_PROTOCOL;
}

cog_result_t cog_store_log_materialize(const cog_store_log_index_t *index,
    cog_store_log_read_fn read, void *context, cog_store_codec_workspace_t *payload,
    cog_store_codec_workspace_t *descriptors, cog_session_snapshot_t *out)
{
    cog_session_snapshot_t v = index->layout;
    if (index->node_count != v.node_count || index->ledger_count != v.ledger_count ||
        index->context_count != v.context_count || index->binding_count != v.context_binding_count ||
        index->job_count != v.tool_job_count || index->event_count != v.turn_event_count) return COG_ERROR_PROTOCOL;
    wire_t w = log_record(index->identity, read, context, payload, descriptors);
    string(&w, &v.session_id); string(&w, &v.parent_session_id);
    if (w.error == COG_OK && w.at < w.capacity) {
        string(&w, &v.working_directory);
        if (v.working_directory == NULL) return COG_ERROR_PROTOCOL;
    }
    cog_result_t rc = log_record_end(&w);
    if (rc != COG_OK) return rc;
    cog_node_data_t *nodes = array(&w, v.node_count, sizeof(*nodes));
    cog_tool_ledger_record_t *records = array(&w, v.ledger_count, sizeof(*records));
    cog_session_context_t *contexts = array(&w, v.context_count, sizeof(*contexts));
    cog_session_context_binding_t *bindings = array(&w, v.context_binding_count, sizeof(*bindings));
    cog_turn_admission_t *events = v.turn_event_count ? array(&w, v.turn_event_count, sizeof(*events)) : NULL;
    cog_tool_job_record_t *jobs = array(&w, v.tool_job_count, sizeof(*jobs));
    if (w.error != COG_OK) return w.error;
    for (size_t i = 0U; i < v.node_count; ++i) {
        w = log_record(index->nodes[i], read, context, payload, descriptors);
        log_node(&w, &nodes[i]);
        rc = log_record_end(&w);
        if (rc != COG_OK) return rc;
    }
    for (size_t i = 0U; i < v.ledger_count; ++i) {
        w = log_record(index->ledger[i], read, context, payload, descriptors);
        ledger(&w, &records[i]);
        rc = log_record_end(&w);
        if (rc != COG_OK) return rc;
    }
    for (size_t i = 0U; i < v.context_count; ++i) {
        w = log_record(index->contexts[i], read, context, payload, descriptors);
        context_record(&w, &contexts[i]);
        rc = log_record_end(&w);
        if (rc != COG_OK) return rc;
    }
    for (size_t i = 0U; i < v.context_binding_count; ++i) {
        w = log_record(index->bindings[i], read, context, payload, descriptors);
        binding_record(&w, &bindings[i]);
        rc = log_record_end(&w);
        if (rc != COG_OK) return rc;
    }
    for (size_t i = 0U; i < v.tool_job_count; ++i) {
        w = log_record(index->jobs[i], read, context, payload, descriptors);
        job_record(&w, &jobs[i]);
        rc = log_record_end(&w);
        if (rc != COG_OK) return rc;
    }
    for (size_t i = 0; i < v.turn_event_count; ++i) {
        w = log_record(index->events[i], read, context, payload, descriptors);
        admission_record(&w, &events[i]);
        rc = log_record_end(&w);
        if (rc != COG_OK) return rc;
    }
    v.turn_events = events;
    v.nodes = nodes; v.ledger = records; v.contexts = contexts;
    v.context_bindings = bindings; v.tool_jobs = jobs;
    *out = v;
    return COG_OK;
}

/* The v1 writer emitted a deliberately narrow JSON schema: all payload strings
 * are base64, numeric fields plain JSON numbers, fixed nested timing/cost maps.
 * This parser rejects duplicates/unknown fields/escapes and malformed canonical
 * base64 rather than applying permissive repair to authoritative history. */
typedef struct json {
    const unsigned char *at;
    const unsigned char *end;
    cog_store_codec_workspace_t *scratch;
    cog_result_t error;
} json_t;
static void whitespace(json_t *j)
{
    while (j->at != j->end && (*j->at == ' ' || *j->at == '\n' || *j->at == '\r' || *j->at == '\t')) ++j->at;
}
static bool character(json_t *j, unsigned char c)
{
    whitespace(j);
    if (j->at == j->end || *j->at != c) return false;
    ++j->at; return true;
}
static bool span(json_t *j, const unsigned char **out, size_t *size)
{
    if (!character(j, '"')) return false;
    const unsigned char *start = j->at;
    while (j->at != j->end && *j->at != '"') {
        if (*j->at < 32U || *j->at == '\\') return false;
        ++j->at;
    }
    if (j->at == j->end) return false;
    *out = start; *size = (size_t)(j->at - start); ++j->at;
    return true;
}
static bool integer(json_t *j, uint64_t *out)
{
    whitespace(j);
    const unsigned char *start = j->at;
    uint64_t value = 0U;
    while (j->at != j->end && *j->at >= '0' && *j->at <= '9') {
        const unsigned int digit = (unsigned int)(*j->at - '0');
        if (value > (UINT64_MAX - digit) / 10U) return false;
        value = value * 10U + digit; ++j->at;
    }
    if (start == j->at || (j->at - start > 1 && *start == '0')) return false;
    *out = value; return true;
}
static bool decimal(json_t *j, double *out)
{
    whitespace(j);
    const unsigned char *start = j->at;
    if (j->at != j->end && *j->at == '-') ++j->at;
    const unsigned char *whole = j->at;
    while (j->at != j->end && *j->at >= '0' && *j->at <= '9') ++j->at;
    if (whole == j->at || (j->at - whole > 1 && *whole == '0')) return false;
    if (j->at != j->end && *j->at == '.') {
        const unsigned char *fraction = ++j->at;
        while (j->at != j->end && *j->at >= '0' && *j->at <= '9') ++j->at;
        if (fraction == j->at) return false;
    }
    if (j->at != j->end && (*j->at == 'e' || *j->at == 'E')) {
        ++j->at;
        if (j->at != j->end && (*j->at == '+' || *j->at == '-')) ++j->at;
        const unsigned char *exponent = j->at;
        while (j->at != j->end && *j->at >= '0' && *j->at <= '9') ++j->at;
        if (exponent == j->at) return false;
    }
    const size_t size = (size_t)(j->at - start);
    char buf[128];
    if (size >= sizeof(buf)) return false;
    (void)memcpy(buf, start, size); buf[size] = '\0';
    char *end = NULL;
    errno = 0; *out = strtod(buf, &end);
    return errno == 0 && end == buf + size && isfinite(*out);
}
static int base64_value(unsigned char c)
{
    if (c >= 'A' && c <= 'Z') return (int)(c - 'A');
    if (c >= 'a' && c <= 'z') return (int)(c - 'a') + 26;
    if (c >= '0' && c <= '9') return (int)(c - '0') + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}
static bool legacy_string(json_t *j, const char **out, size_t *length)
{
    whitespace(j);
    if ((size_t)(j->end - j->at) >= 4U && memcmp(j->at, "null", 4U) == 0) {
        j->at += 4U; *out = NULL; *length = 0U; return true;
    }
    const unsigned char *encoded = NULL;
    size_t size = 0U;
    if (!span(j, &encoded, &size) || size % 4U != 0U || size / 4U > (SIZE_MAX - 1U) / 3U) return false;
    const size_t maximum = size / 4U * 3U;
    unsigned char *decoded = scratch(j->scratch, maximum + 1U);
    if (decoded == NULL) { j->error = COG_ERROR_LIMIT; return false; }
    size_t at = 0U;
    for (size_t k = 0U; k < size; k += 4U) {
        const int a = base64_value(encoded[k]), b = base64_value(encoded[k + 1U]);
        const bool pad2 = encoded[k + 2U] == '=', pad3 = encoded[k + 3U] == '=';
        const int c = pad2 ? 0 : base64_value(encoded[k + 2U]);
        const int d = pad3 ? 0 : base64_value(encoded[k + 3U]);
        if (a < 0 || b < 0 || c < 0 || d < 0 || (pad2 && !pad3) ||
            ((pad2 || pad3) && k + 4U != size) || (pad2 && (b & 15) != 0) ||
            (pad3 && !pad2 && (c & 3) != 0)) return false;
        decoded[at++] = (unsigned char)((unsigned int)a * 4U + (unsigned int)b / 16U);
        if (!pad2) decoded[at++] = (unsigned char)(((unsigned int)b & 15U) * 16U + (unsigned int)c / 4U);
        if (!pad3) decoded[at++] = (unsigned char)(((unsigned int)c & 3U) * 64U + (unsigned int)d);
    }
    decoded[at] = 0U; *out = (const char *)decoded; *length = at;
    return true;
}
static bool legacy_cstring(json_t *j, const char **out)
{
    size_t length = 0U;
    if (!legacy_string(j, out, &length)) return false;
    if (*out != NULL && memchr(*out, '\0', length) != NULL) {
        j->error = COG_ERROR_UNSUPPORTED; return false;
    }
    return true;
}
static bool key(json_t *j, const char *const *names, size_t count_, size_t *index, uint64_t *seen)
{
    const unsigned char *name;
    size_t length;
    if (!span(j, &name, &length) || !character(j, ':')) return false;
    for (size_t k = 0U; k < count_; ++k) if (strlen(names[k]) == length && memcmp(names[k], name, length) == 0) {
        const uint64_t bit = UINT64_C(1) << k;
        if ((*seen & bit) != 0U) return false;
        *seen |= bit; *index = k; return true;
    }
    return false;
}
static bool timing(json_t *j, cog_timing_t *t)
{
    static const char *const keys[] = {"request_sent_ms", "first_token_ms", "last_token_ms", "duration_ms", "ttft_ms", "tokens_per_second"};
    uint64_t *const values[] = {&t->request_sent_ms, &t->first_token_ms, &t->last_token_ms, &t->duration_ms, &t->ttft_ms};
    uint64_t seen = 0U;
    if (!character(j, '{')) return false;
    do {
        size_t k;
        if (!key(j, keys, 6U, &k, &seen)) return false;
        if (k == 5U) { if (!decimal(j, &t->tokens_per_second)) return false; }
        else if (!integer(j, values[k])) return false;
        if (character(j, '}')) return seen == 63U;
    } while (character(j, ','));
    return false;
}
static bool cost(json_t *j, cog_cost_t *c)
{
    static const char *const keys[] = {"input_tokens", "output_tokens", "cost_per_input_token", "cost_per_output_token", "total_cost"};
    uint64_t seen = 0U;
    if (!character(j, '{')) return false;
    do {
        size_t k;
        if (!key(j, keys, 5U, &k, &seen)) return false;
        if (k == 0U) { if (!integer(j, &c->input_tokens)) return false; }
        else if (k == 1U) { if (!integer(j, &c->output_tokens)) return false; }
        else if (k == 2U) { if (!decimal(j, &c->cost_per_input_token)) return false; }
        else if (k == 3U) { if (!decimal(j, &c->cost_per_output_token)) return false; }
        else if (!decimal(j, &c->total_cost)) return false;
        if (character(j, '}')) return seen == 31U;
    } while (character(j, ','));
    return false;
}
static bool legacy_node(json_t *j, cog_node_data_t *n)
{
    static const char *const keys[] = {"node_id", "parent_id", "role", "content", "tool_name", "tool_args", "tool_result", "raw_request", "raw_response", "chunk_count", "timing", "cost", "model", "provider"};
    uint64_t seen = 0U;
    if (!character(j, '{')) return false;
    do {
        size_t k;
        uint64_t v;
        if (!key(j, keys, 14U, &k, &seen)) return false;
        if (k == 0U) { if (!integer(j, &n->node_id)) return false; }
        else if (k == 1U) { if (!integer(j, &n->parent_id)) return false; }
        else if (k == 2U) { if (!integer(j, &v) || v > COG_NODE_TOOL_RESULT) return false; n->role = (cog_node_role_t)v; }
        else if (k == 3U) { if (!legacy_string(j, &n->content, &n->content_len)) return false; }
        else if (k == 4U) { if (!legacy_cstring(j, &n->tool_name)) return false; }
        else if (k == 5U) { if (!legacy_cstring(j, &n->tool_args)) return false; }
        else if (k == 6U) { if (!legacy_cstring(j, &n->tool_result)) return false; }
        else if (k == 7U) { if (!legacy_cstring(j, &n->raw_request)) return false; }
        else if (k == 8U) { if (!legacy_cstring(j, &n->raw_response)) return false; }
        else if (k == 9U) { if (!integer(j, &v) || v > SIZE_MAX) return false; n->chunk_count = (size_t)v; }
        else if (k == 10U) { if (!timing(j, &n->timing)) return false; }
        else if (k == 11U) { if (!cost(j, &n->cost)) return false; }
        else if (k == 12U) { if (!legacy_cstring(j, &n->model)) return false; }
        else if (!legacy_cstring(j, &n->provider)) return false;
        if (character(j, '}')) {
            whitespace(j);
            return seen == 16383U && j->at == j->end;
        }
    } while (character(j, ','));
    return false;
}

cog_result_t cog_store_codec_decode_v1(const char *id,
    const unsigned char *metadata, size_t metadata_size,
    const unsigned char *input, size_t size, cog_store_load_mode_t mode,
    bool recover_tail, cog_store_codec_workspace_t *workspace,
    cog_session_snapshot_t *out, cog_store_load_report_t *report)
{
    static const char *const keys[] = {"version", "id", "parent_id", "max_nodes", "node_count", "next_node_id", "active_node_id"};
    uint64_t seen = 0U, version = 0U, count_ = 0U, next = 0U, maximum = 0U;
    if (id == NULL || metadata == NULL || input == NULL || workspace == NULL || workspace->data == NULL || out == NULL || report == NULL)
        return COG_ERROR_NULL_PTR;
    if (mode != COG_STORE_LOAD_REPLAY && mode != COG_STORE_LOAD_INSPECT) return COG_ERROR_INVALID_ARG;
    cog_session_snapshot_t s = {0};
    cog_store_load_report_t r = {.source_version = 1U, .migrated_in_memory = true, .replay_safe = true};
    bool closed = false;
    json_t j = {metadata, metadata + metadata_size, workspace, COG_OK};
    if (!character(&j, '{')) return COG_ERROR_PROTOCOL;
    do {
        size_t k;
        if (!key(&j, keys, 7U, &k, &seen)) return COG_ERROR_PROTOCOL;
        bool ok;
        if (k == 0U) ok = integer(&j, &version);
        else if (k == 1U) ok = legacy_cstring(&j, &s.session_id);
        else if (k == 2U) ok = legacy_cstring(&j, &s.parent_session_id);
        else if (k == 3U) ok = integer(&j, &maximum);
        else if (k == 4U) ok = integer(&j, &count_);
        else if (k == 5U) ok = integer(&j, &next);
        else ok = integer(&j, &s.active_node_id);
        if (!ok) return j.error == COG_OK ? COG_ERROR_PROTOCOL : j.error;
        if (character(&j, '}')) { closed = true; break; }
        if (!character(&j, ',')) return COG_ERROR_PROTOCOL;
    } while (j.at != j.end);
    whitespace(&j);
    if (!closed || j.at != j.end || seen != 127U || s.session_id == NULL || strcmp(s.session_id, id) != 0 ||
        next == 0U || count_ > SIZE_MAX || maximum > SIZE_MAX) return COG_ERROR_PROTOCOL;
    if (version != 1U) return COG_ERROR_UNSUPPORTED;
    s.node_id_high_water = next - 1U; s.node_count = (size_t)count_;
    if (s.node_count > SIZE_MAX / sizeof(cog_node_data_t)) return COG_ERROR_LIMIT;
    cog_node_data_t *nodes = scratch(workspace, s.node_count * sizeof(*nodes));
    if (nodes == NULL) return COG_ERROR_LIMIT;
    s.nodes = nodes;
    size_t at = 0U;
    for (size_t k = 0U; k < s.node_count; ++k) {
        const unsigned char *end = memchr(input + at, '\n', size - at);
        if (end == NULL) return COG_ERROR_IO;
        json_t line = {input + at, end, workspace, COG_OK};
        if (!legacy_node(&line, &nodes[k])) return line.error == COG_OK ? COG_ERROR_PROTOCOL : line.error;
        at = (size_t)(end - input) + 1U;
        if (nodes[k].role == COG_NODE_TOOL_CALL || nodes[k].role == COG_NODE_TOOL_RESULT) r.replay_safe = false;
        else {
            const cog_message_t m = {.role = (cog_message_role_t)nodes[k].role,
                .content = nodes[k].content, .content_len = nodes[k].content_len};
            if (cog_message_validate(&m) != COG_OK) return COG_ERROR_UNSUPPORTED;
        }
    }
    if (at != size) {
        if (!recover_tail || memchr(input + at, '\n', size - at) != NULL) return COG_ERROR_IO;
        r.recovered_truncated_tail = true; r.discarded_tail_bytes = size - at;
    }
    if (!r.replay_safe && mode == COG_STORE_LOAD_REPLAY) return COG_ERROR_UNSUPPORTED;
    s.inspection_only = !r.replay_safe || mode == COG_STORE_LOAD_INSPECT;
    *out = s; *report = r;
    return COG_OK;
}
