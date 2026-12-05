#include "turn_diagnostic_internal.h"
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#define TAG "COG-DIAG2:"
#define OLD_TAG "COG-DIAG1:"
#define FIELDS 32U

static const char *const outcomes[] = {NULL, "completed", "tool-calls", "truncated",
    "content-filter", "cancelled", "timeout", "context-overflow", "error", "uncertain"};
static const char *const categories[] = {"null", "\"dns\"", "\"tls\"", "\"connect\"", "\"timeout\"",
    "\"http\"", "\"protocol\"", "\"capacity\"", "\"cancelled\"", "\"dependency\"", "\"context\""};

static unsigned failure_flags(cog_turn_failure_t f)
{
    return (f.known ? 1U : 0U) | (f.retryable ? 2U : 0U) | (f.replay_safe ? 4U : 0U) |
           (f.output_accepted ? 8U : 0U);
}

static bool failure_valid(cog_turn_failure_t f)
{
    return (unsigned)f.category < sizeof(categories)/sizeof(*categories) &&
        (!f.http_status || (f.http_status >= 100U && f.http_status <= 599U));
}

static bool valid(const cog_turn_diagnostic_t *d)
{
    return (unsigned)d->compaction_event.state <= COG_COMPACTION_FAILED &&
        d->compaction_event.code <= COG_OK && d->compaction_event.code >= COG_ERROR_INDETERMINATE &&
        d->outcome >= COG_TURN_COMPLETED && d->outcome <= COG_TURN_UNCERTAIN &&
        d->code <= COG_OK && d->code >= COG_ERROR_INDETERMINATE &&
        failure_valid(d->failure) && failure_valid(d->last_retry) &&
        (d->summary_id == 0 || (d->first_node_id && d->last_node_id >= d->first_node_id && d->message_count));
}

cog_result_t cog_turn_diagnostic_encode(const cog_turn_diagnostic_t *d, char out[COG_DIAGNOSTIC_BYTES])
{
    if (!d || !out) return COG_ERROR_NULL_PTR;
    if (!valid(d)) return COG_ERROR_INVALID_ARG;
    const uint64_t values[FIELDS] = {(unsigned)d->outcome, (unsigned)(-(int)d->code),
        (unsigned)d->failure.category, d->failure.http_status, d->failure.retry_after_ms, failure_flags(d->failure),
        (unsigned)d->last_retry.category, d->last_retry.http_status, d->last_retry.retry_after_ms, failure_flags(d->last_retry),
        d->retries, d->budget_known, d->tokenizer, d->usage_known, d->input_tokens, d->body_bytes,
        d->reported_input, d->reported_output, d->context_window, d->requested_output, d->allowed_output,
        d->summary_id, d->first_node_id, d->last_node_id, d->message_count,
        (unsigned)d->compaction_event.state,(unsigned)(-(int)d->compaction_event.code),d->compaction_event.attempt,
        d->compaction_event.summary_id,d->compaction_event.first_node_id,d->compaction_event.last_node_id,
        d->compaction_event.message_count};
    memcpy(out, TAG, sizeof(TAG));
    size_t used = sizeof(TAG) - 1U;
    for (size_t i = 0; i < FIELDS; ++i) {
        int n = snprintf(out + used, COG_DIAGNOSTIC_BYTES - used, "%s%" PRIu64, i ? "," : "", values[i]);
        if (n < 0 || (size_t)n >= COG_DIAGNOSTIC_BYTES - used) return COG_ERROR_LIMIT;
        used += (size_t)n;
    }
    return COG_OK;
}

static cog_turn_failure_t read_failure(const uint64_t *v)
{
    return (cog_turn_failure_t){(cog_turn_failure_category_t)v[0],(uint32_t)v[1],(uint32_t)v[2],
        (v[3]&1U)!=0, (v[3]&2U)!=0, (v[3]&4U)!=0, (v[3]&8U)!=0};
}

cog_result_t cog_node_turn_diagnostic(const cog_node_data_t *node, cog_turn_diagnostic_t *out)
{
    if (!node || !out) return COG_ERROR_NULL_PTR;
    if (node->role != COG_NODE_ASSISTANT || !node->raw_response) return COG_ERROR_NOT_FOUND;
    size_t fields = FIELDS;
    if (strncmp(node->raw_response, TAG, sizeof(TAG)-1U)) {
        if (strncmp(node->raw_response, OLD_TAG, sizeof(OLD_TAG)-1U)) return COG_ERROR_NOT_FOUND;
        fields = 25U;
    }
    const char *p = node->raw_response + sizeof(TAG)-1U;
    uint64_t v[FIELDS] = {0};
    for (size_t i = 0; i < fields; ++i) {
        if (*p < '0' || *p > '9') return COG_ERROR_PROTOCOL;
        do {
            unsigned val = (unsigned)(*p++ - '0');
            if (v[i] > (UINT64_MAX - val)/10U) return COG_ERROR_PROTOCOL;
            v[i] = v[i] * 10U + val;
        } while (*p >= '0' && *p <= '9');
        if (*p++ != (i+1U == fields ? '\0' : ',')) return COG_ERROR_PROTOCOL;
    }
    if (v[0] > COG_TURN_UNCERTAIN || v[1] > (uint64_t)(-COG_ERROR_INDETERMINATE) ||
        v[2] > COG_TURN_CAUSE_CONTEXT || v[3] > 599U || v[4] > UINT32_MAX || v[5] > 15U ||
        v[6] > COG_TURN_CAUSE_CONTEXT || v[7] > 599U || v[8] > UINT32_MAX || v[9] > 15U ||
        v[10] > UINT32_MAX || v[11] > 1 || v[12] > 1 || v[13] > 1 ||
        v[25] > COG_COMPACTION_FAILED || v[26] > (unsigned)(-COG_ERROR_INDETERMINATE) ||
        v[18] > UINT32_MAX || v[19] > UINT32_MAX || v[20] > UINT32_MAX) return COG_ERROR_PROTOCOL;
    cog_turn_diagnostic_t d = {.outcome=(cog_turn_outcome_t)v[0], .code=(cog_result_t)(-(int)v[1]),
        .failure=read_failure(v+2), .last_retry=read_failure(v+6), .retries=(uint32_t)v[10],
        .budget_known=v[11]!=0,.tokenizer=v[12]!=0,.usage_known=v[13]!=0,.input_tokens=v[14],
        .body_bytes=v[15],.reported_input=v[16],.reported_output=v[17],.context_window=(uint32_t)v[18],
        .requested_output=(uint32_t)v[19],.allowed_output=(uint32_t)v[20],
        .summary_id=v[21],.first_node_id=v[22],.last_node_id=v[23],.message_count=v[24],
        .compaction_event={(cog_turn_compaction_state_t)v[25], (cog_result_t)(-(int)v[26]),
            v[27],v[28],v[29],v[30],v[31]}};
    if (!valid(&d)) return COG_ERROR_PROTOCOL;
    *out = d;
    return COG_OK;
}

cog_result_t cog_snapshot_turn_diagnostic(const cog_session_snapshot_t *s, uint64_t node_id,
    cog_turn_diagnostic_t *out)
{
    if (!s || !out || (s->node_count && !s->nodes)) return COG_ERROR_NULL_PTR;
    if (!node_id) return COG_ERROR_INVALID_ARG;
    if (s->turn_request_started && node_id == s->turn_request_node_id) {
        *out = (cog_turn_diagnostic_t){.outcome=COG_TURN_UNCERTAIN,.code=COG_ERROR_INDETERMINATE};
        return COG_OK;
    }
    for (size_t i=0; i<s->node_count; ++i)
        if (s->nodes[i].node_id == node_id) return cog_node_turn_diagnostic(&s->nodes[i], out);
    return COG_ERROR_NOT_FOUND;
}

static const char *boolean(bool known, bool value)
{
    return known ? (value ? "true" : "false") : "null";
}

static void optional(uint64_t n, char text[32])
{
    if (!n) memcpy(text,"null",5);
    else (void)snprintf(text,32,"%" PRIu64,n);
}

cog_result_t cog_turn_compaction_json(const cog_turn_compaction_t *e, char *out, size_t cap, size_t *required)
{
    if (!e || !required || (!out && cap)) return COG_ERROR_NULL_PTR;
    static const char *const states[] = {NULL,"running","completed","failed"};
    if ((unsigned)e->state >= sizeof(states)/sizeof(*states) || e->code > COG_OK ||
        e->code < COG_ERROR_INDETERMINATE) return COG_ERROR_INVALID_ARG;
    int n;
    if (!e->state) n = snprintf(out,cap,"null");
    else {
        char summary[32] = "null", first[32] = "null", last[32] = "null";
        if (e->summary_id) (void)snprintf(summary,sizeof(summary),"\"%" PRIu64 "\"",e->summary_id);
        if (e->first_node_id) (void)snprintf(first,sizeof(first),"\"%" PRIu64 "\"",e->first_node_id);
        if (e->last_node_id) (void)snprintf(last,sizeof(last),"\"%" PRIu64 "\"",e->last_node_id);
        n = snprintf(out,cap,"{\"state\":\"%s\",\"code\":%d,\"attempt\":\"%" PRIu64
            "\",\"summary_id\":%s,\"first_node_id\":%s,\"last_node_id\":%s,\"message_count\":%" PRIu64 "}",
            states[e->state],(int)e->code,e->attempt,summary,first,last,e->message_count);
    }
    if (n < 0) return COG_ERROR_IO;
    *required = (size_t)n+1U;
    return *required <= cap ? COG_OK : COG_ERROR_OVERFLOW;
}

cog_result_t cog_turn_diagnostic_json(const cog_turn_diagnostic_t *d,
    char *out, size_t capacity, size_t *required)
{
    if (!d || !required || (!out && capacity)) return COG_ERROR_NULL_PTR;
    if (!valid(d)) return COG_ERROR_INVALID_ARG;
    char budget[320]="null", usage[128]="null", compact[256]="null", retry[160]="null";
    char http[32], after[32], window[32], retry_http[32], retry_after[32];
    optional(d->failure.http_status,http); optional(d->failure.retry_after_ms,after);
    optional(d->last_retry.http_status,retry_http); optional(d->last_retry.retry_after_ms,retry_after);
    optional(d->context_window,window);
    if (d->budget_known) (void)snprintf(budget,sizeof(budget),
        "{\"method\":\"%s\",\"input_tokens\":%" PRIu64 ",\"context_window\":%s,\"requested_output\":%u,"
        "\"allowed_output\":%u,\"body_bytes\":%" PRIu64 "}",d->tokenizer?"model-tokenizer":"wire-estimate",
        d->input_tokens,window,d->requested_output,d->allowed_output,d->body_bytes);
    if (d->usage_known) (void)snprintf(usage,sizeof(usage),
        "{\"input_tokens\":%" PRIu64 ",\"output_tokens\":%" PRIu64 "}",d->reported_input,d->reported_output);
    if (d->summary_id) (void)snprintf(compact,sizeof(compact),
        "{\"summary_id\":\"%" PRIu64 "\",\"first_node_id\":\"%" PRIu64 "\",\"last_node_id\":\"%" PRIu64
        "\",\"message_count\":%" PRIu64 "}",d->summary_id,d->first_node_id,d->last_node_id,d->message_count);
    if (d->last_retry.known) (void)snprintf(retry,sizeof(retry),
        "{\"category\":%s,\"http_status\":%s,\"retry_after_ms\":%s}",categories[d->last_retry.category],retry_http,retry_after);
    char event[320];
    size_t event_bytes;
    cog_result_t rc = cog_turn_compaction_json(&d->compaction_event,event,sizeof(event),&event_bytes);
    if (rc != COG_OK) return rc;
    int n = snprintf(out,capacity,"{\"outcome\":\"%s\",\"code\":%d,\"category\":%s,\"http_status\":%s,"
        "\"retry_after_ms\":%s,\"retries\":%u,\"retryable\":%s,\"replay_safe\":%s,\"output_accepted\":%s,"
        "\"last_retry\":%s,\"budget\":%s,\"usage\":%s,\"compaction\":%s,\"compaction_event\":%s}", outcomes[d->outcome],(int)d->code,
        categories[d->failure.category],http,after,d->retries,boolean(d->failure.known,d->failure.retryable),
        boolean(d->failure.known,d->failure.replay_safe),boolean(d->failure.known,d->failure.output_accepted),
        retry,budget,usage,compact,event);
    if (n < 0) return COG_ERROR_IO;
    *required = (size_t)n + 1U;
    return *required <= capacity ? COG_OK : COG_ERROR_OVERFLOW;
}
