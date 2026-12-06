/** @file openrouter_codec.c @brief Strict fixed-pool Chat Completions codec. */
#include "openrouter_internal.h"
#include <math.h>
#include <string.h>

/* Depth preflight does not replace JSON validation. Duplicate detection
 * compares decoded key lengths/bytes, including escaped spellings and embedded
 * NUL. */
static cog_result_t depth_check(const char *s, size_t n, size_t max)
{
    size_t depth = 0U;
    bool quoted = false, escape = false;
    for (size_t i = 0; i < n; ++i)
    {
        char c = s[i];
        if (quoted)
        {
            if (escape)
                escape = false;
            else if (c == '\\')
                escape = true;
            else if (c == '"')
                quoted = false;
        }
        else if (c == '"')
            quoted = true;
        else if (c == '{' || c == '[')
        {
            if (++depth > max)
                return COG_ERROR_LIMIT;
        }
        else if (c == '}' || c == ']')
        {
            if (depth == 0U)
                return COG_ERROR_PROTOCOL;
            --depth;
        }
    }
    return depth == 0U && !quoted ? COG_OK : COG_ERROR_PROTOCOL;
}
static bool unique(yyjson_val *v)
{
    size_t i, n;
    yyjson_val *a;
    if (yyjson_is_arr(v))
    {
        yyjson_arr_foreach(v, i, n, a)
        {
            if (!unique(a))
                return false;
        }
    }
    else if (yyjson_is_obj(v))
    {
        yyjson_val *av;
        yyjson_obj_foreach(v, i, n, a, av)
        {
            size_t j, m;
            yyjson_val *b, *bv;
            yyjson_obj_foreach(v, j, m, b, bv)
            {
                (void)bv;
                if (j >= i)
                    break;
                if (yyjson_get_len(a) == yyjson_get_len(b) &&
                    memcmp(yyjson_get_str(a), yyjson_get_str(b),
                           yyjson_get_len(a)) == 0)
                    return false;
            }
            if (!unique(av))
                return false;
        }
    }
    return true;
}
cog_result_t or_json_read(or_provider *p, const char *s, size_t n,
                          yyjson_doc **out)
{
    *out = NULL;
    cog_result_t depth = depth_check(s, n, p->config.limits.max_json_depth);
    if (depth != COG_OK)
        return depth;
    yyjson_read_err err;
    *out = yyjson_read_opts((char *)(void *)s, n, 0U, &p->parser, &err);
    if (*out == NULL)
        return err.code == YYJSON_READ_ERROR_MEMORY_ALLOCATION
                   ? COG_ERROR_LIMIT
                   : COG_ERROR_PROTOCOL;
    if (!unique(yyjson_doc_get_root(*out)))
    {
        yyjson_doc_free(*out);
        *out = NULL;
        return COG_ERROR_PROTOCOL;
    }
    return COG_OK;
}
static yyjson_mut_val *str(yyjson_mut_doc *d, const char *s, size_t n)
{
    return yyjson_mut_strncpy(d, s == NULL ? "" : s, n);
}
static bool add(yyjson_mut_doc *d, yyjson_mut_val *obj, const char *k,
                yyjson_mut_val *v)
{
    return v != NULL && yyjson_mut_obj_add_val(d, obj, k, v);
}
static cog_result_t json_copy(or_provider *p, yyjson_mut_doc *d, const char *s,
                              size_t n, bool object, yyjson_mut_val **out)
{
    yyjson_doc *parsed = NULL;
    cog_result_t rc = or_json_read(p, s, n, &parsed);
    if (rc != COG_OK)
        return rc;
    yyjson_val *v = yyjson_doc_get_root(parsed);
    if ((object && !yyjson_is_obj(v)) || (!object && !yyjson_is_arr(v)))
        rc = COG_ERROR_PROTOCOL;
    else
    {
        *out = yyjson_val_mut_copy(d, v);
        if (*out == NULL)
            rc = COG_ERROR_LIMIT;
    }
    yyjson_doc_free(parsed);
    return rc;
}
static cog_result_t tools_supported(yyjson_mut_val *tools)
{
    size_t count = yyjson_mut_arr_size(tools);
    for (size_t i = 0; i < count; ++i)
    {
        yyjson_mut_val *tool = yyjson_mut_arr_get(tools, i);
        yyjson_mut_val *type = yyjson_mut_obj_get(tool, "type");
        yyjson_mut_val *fn = yyjson_mut_obj_get(tool, "function");
        if (!yyjson_mut_is_obj(tool) ||
            !yyjson_mut_equals_str(type, "function"))
            return COG_ERROR_UNSUPPORTED;
        yyjson_mut_val *name = yyjson_mut_obj_get(fn, "name");
        yyjson_mut_val *schema = yyjson_mut_obj_get(fn, "parameters");
        yyjson_mut_val *description = yyjson_mut_obj_get(fn, "description");
        if (!yyjson_mut_is_obj(fn) || !yyjson_mut_is_str(name) ||
            yyjson_mut_get_len(name) == 0U ||
            memchr(yyjson_mut_get_str(name), 0, yyjson_mut_get_len(name)) !=
                NULL ||
            (schema != NULL && !yyjson_mut_is_obj(schema)) ||
            (description != NULL && !yyjson_mut_is_str(description)))
            return COG_ERROR_INVALID_ARG;
        for (size_t j = 0; j < i; ++j)
        {
            yyjson_mut_val *prior =
                yyjson_mut_obj_get(yyjson_mut_arr_get(tools, j), "function");
            if (yyjson_mut_equals(name, yyjson_mut_obj_get(prior, "name")))
                return COG_ERROR_INVALID_ARG;
        }
    }
    return COG_OK;
}
/* One pinned member-kind grammar for restored requests and incoming frames.
 * Only the actual kind's payload is recognized; unfamiliar members remain
 * opaque. The optional merge payload excludes encrypted data intentionally. */
static cog_result_t opaque_entry_supported(yyjson_val *entry,
                                           const char **out_merge_payload)
{
    if (!yyjson_is_obj(entry))
        return COG_ERROR_PROTOCOL;
    yyjson_val *type = yyjson_obj_get(entry, "type");
    const char *payload = NULL, *merge_payload = NULL;
    if (yyjson_equals_str(type, "reasoning.text"))
        payload = merge_payload = "text";
    else if (yyjson_equals_str(type, "reasoning.summary"))
        payload = merge_payload = "summary";
    else if (yyjson_equals_str(type, "reasoning.encrypted"))
        payload = "data";
    else
        return COG_ERROR_UNSUPPORTED;
    yyjson_val *value = yyjson_obj_get(entry, payload);
    yyjson_val *id = yyjson_obj_get(entry, "id");
    yyjson_val *format = yyjson_obj_get(entry, "format");
    yyjson_val *index = yyjson_obj_get(entry, "index");
    yyjson_val *signature = yyjson_obj_get(entry, "signature");
    if ((value != NULL && !yyjson_is_str(value)) ||
        (id != NULL && !yyjson_is_str(id) && !yyjson_is_null(id)) ||
        (format != NULL && !yyjson_is_str(format)) ||
        (index != NULL &&
         (!yyjson_is_num(index) || !isfinite(yyjson_get_num(index)))))
        return COG_ERROR_PROTOCOL;
    if (yyjson_is_null(signature))
        return COG_ERROR_UNSUPPORTED;
    if (signature != NULL && !yyjson_is_str(signature))
        return COG_ERROR_PROTOCOL;
    if (out_merge_payload != NULL)
        *out_merge_payload = merge_payload;
    return COG_OK;
}
static cog_result_t opaque_entries_supported(yyjson_val *details)
{
    size_t i, n;
    yyjson_val *entry;
    yyjson_arr_foreach(details, i, n, entry)
    {
        cog_result_t rc = opaque_entry_supported(entry, NULL);
        if (rc != COG_OK)
            return rc;
    }
    return COG_OK;
}
static cog_result_t count_input(or_provider *p, const cog_provider_request_t *r,
                                const char *json, size_t bytes, cog_chat_request_budget_t *budget)
{
    if (p->token_counter) {
        cog_result_t rc = p->token_counter(p->counter_context, r->model_id, json, bytes, &budget->input_tokens);
        if (rc == COG_OK) {
            budget->method = COG_CHAT_COUNT_MODEL_TOKENIZER;
            return COG_OK;
        }
        if (rc != COG_ERROR_UNSUPPORTED) return rc;
    }
    /* Count the entire escaped entity, excluding only the decimal reply cap.
     * This leaves room for byte-fallback tokenization and role/generation
     * markers. A remote template is opaque; this is explicitly an estimate. */
    size_t digits = 1;
    for (uint32_t n = r->max_tokens; n >= 10U; n /= 10U) ++digits;
    if (bytes < digits) return COG_ERROR_PROTOCOL;
    uint64_t estimate = bytes - digits;
    if (estimate > UINT64_MAX - 16U ||
        r->message_count > (UINT64_MAX - 16U - estimate) / 8U) return COG_ERROR_OVERFLOW;
    budget->method = COG_CHAT_COUNT_WIRE_ESTIMATE;
    budget->input_tokens = estimate + 16U + 8U * (uint64_t)r->message_count;
    return COG_OK;
}

static cog_result_t write_budgeted(or_provider *p, const cog_provider_request_t *r, const cog_model_t *model,
                                   yyjson_mut_doc *doc, yyjson_mut_val *cap, cog_chat_request_budget_t *budget)
{
    size_t bytes = 0;
    char *json = yyjson_mut_write_opts(doc, 0U, &p->writer, &bytes, NULL);
    if (!json) return COG_ERROR_LIMIT;
    *budget = (cog_chat_request_budget_t){.context_window = model->context_window,
        .requested_output = r->max_tokens, .allowed_output = r->max_tokens};
    cog_result_t rc = count_input(p, r, json, bytes, budget);
    if (rc == COG_OK && model->context_window) {
        if (budget->input_tokens >= model->context_window) rc = COG_ERROR_LIMIT;
        else {
            uint32_t remaining = model->context_window - (uint32_t)budget->input_tokens;
            if (budget->allowed_output > remaining) {
                budget->allowed_output = remaining;
                yyjson_mut_set_uint(cap, remaining);
                p->writer.free(p->writer.ctx, json);
                json = yyjson_mut_write_opts(doc, 0U, &p->writer, &bytes, NULL);
                if (!json) return COG_ERROR_LIMIT;
            }
        }
    }
    if (rc == COG_OK && (bytes >= p->config.limits.request_bytes ||
        (p->body_limit && bytes > p->body_limit))) rc = COG_ERROR_LIMIT;
    if (rc == COG_OK) {
        memcpy(p->request, json, bytes + 1U);
        budget->body_bytes = bytes;
    }
    p->writer.free(p->writer.ctx, json);
    return rc;
}

cog_result_t or_encode(or_provider *p, const cog_provider_request_t *r,
                       const cog_model_t *model, cog_chat_request_budget_t *budget)
{
    yyjson_mut_doc *d = yyjson_mut_doc_new(&p->writer);
    if (d == NULL)
        return COG_ERROR_LIMIT;
    cog_result_t rc = COG_ERROR_LIMIT;
    yyjson_mut_val *root = yyjson_mut_obj(d), *messages = yyjson_mut_arr(d);
    yyjson_mut_doc_set_root(d, root);
    yyjson_mut_val *cap = yyjson_mut_uint(d, r->max_tokens);
    if (!add(d, root, "model", str(d, r->model_id, strlen(r->model_id))) ||
        !add(d, root, "messages", messages) ||
        !add(d, root, "stream", yyjson_mut_bool(d, r->stream)) ||
        !add(d, root, p->standard ? "max_completion_tokens" : "max_tokens", cap))
        goto end;
    if (r->requested_outputs) {
        yyjson_mut_val *outputs = yyjson_mut_obj_add_arr(d, root, "modalities");
        if (!outputs ||
            ((r->requested_outputs & COG_MODEL_CAPABILITY_TEXT_OUTPUT) &&
             !yyjson_mut_arr_add_str(d, outputs, "text")) ||
            ((r->requested_outputs & COG_MODEL_CAPABILITY_IMAGE_OUTPUT) &&
             !yyjson_mut_arr_add_str(d, outputs, "image"))) goto end;
        if (r->requested_outputs & COG_MODEL_CAPABILITY_AUDIO_OUTPUT) {
            yyjson_mut_val *audio = yyjson_mut_obj_add_obj(d, root, "audio");
            if (!audio || !yyjson_mut_arr_add_str(d, outputs, "audio") ||
                !yyjson_mut_obj_add_str(d, audio, "format", "pcm16") ||
                !yyjson_mut_obj_add_str(d, audio, "voice", "alloy")) goto end;
        }
    }
    if (!p->standard) {
        yyjson_mut_val *reasoning = yyjson_mut_obj(d);
        if (!add(d, reasoning, "enabled", yyjson_mut_false(d)) ||
            !add(d, root, "reasoning", reasoning)) goto end;
    }
    if (r->temperature != 0.0f &&
        !add(d, root, "temperature",
             yyjson_mut_real(d, (double)r->temperature)))
        goto end;
    /* No reasoning is requested. Preserve only the pinned continuation field.
     */
    if (r->stream)
    {
        yyjson_mut_val *opts = yyjson_mut_obj(d);
        if (!add(d, opts, "include_usage", yyjson_mut_true(d)) ||
            !add(d, root, "stream_options", opts))
            goto end;
    }
    if (r->tools_json != NULL)
    {
        if (p->parallel_set && !add(d, root, "parallel_tool_calls", yyjson_mut_bool(d, p->parallel))) goto end;
        yyjson_mut_val *tools = NULL;
        rc = json_copy(p, d, r->tools_json, r->tools_json_len, false, &tools);
        if (rc != COG_OK)
            goto end;
        rc = tools_supported(tools);
        if (rc != COG_OK)
            goto end;
        rc = COG_ERROR_LIMIT;
        if (!add(d, root, "tools", tools))
            goto end;
    }
    static const char *const roles[] = {"system", "user", "assistant", "tool"};
    for (size_t i = 0; i < r->message_count; ++i)
    {
        const cog_message_t *m = &r->messages[i];
        if (m->status != COG_MESSAGE_COMPLETE)
        {
            rc = COG_ERROR_INVALID_ARG;
            goto end;
        }
        const char *role = p->standard && m->role == COG_MESSAGE_ROLE_SYSTEM
                         ? "developer" : roles[m->role];
        yyjson_mut_val *msg = yyjson_mut_obj(d);
        yyjson_mut_val *content = NULL;
        if (m->part_count) {
            rc = or_media_content(p, r, m, d, &content);
            if (rc != COG_OK) goto end;
            rc = COG_ERROR_LIMIT;
        } else content = str(d, m->content, m->content_len);
        if (!yyjson_mut_arr_append(messages, msg) ||
            !add(d, msg, "role", yyjson_mut_str(d, role)) ||
            !add(d, msg, "content", content))
            goto end;
        if (m->name != NULL &&
            !add(d, msg, "name", str(d, m->name, strlen(m->name))))
            goto end;
        if (m->tool_call_id != NULL &&
            !add(d, msg, "tool_call_id",
                 str(d, m->tool_call_id, strlen(m->tool_call_id))))
            goto end;
        if (m->tool_call_count != 0U)
        {
            yyjson_mut_val *calls = yyjson_mut_arr(d);
            if (!add(d, msg, "tool_calls", calls))
                goto end;
            for (size_t j = 0; j < m->tool_call_count; ++j)
            {
                const cog_message_tool_call_t *t = &m->tool_calls[j];
                yyjson_mut_val *validated = NULL;
                rc = json_copy(p, d, t->arguments, t->arguments_len, true,
                               &validated);
                if (rc != COG_OK)
                    goto end;
                rc = COG_ERROR_LIMIT;
                yyjson_mut_val *call = yyjson_mut_obj(d),
                               *fn = yyjson_mut_obj(d);
                if (!yyjson_mut_arr_append(calls, call) ||
                    !add(d, call, "id", str(d, t->id, strlen(t->id))) ||
                    !add(d, call, "type", yyjson_mut_str(d, "function")) ||
                    !add(d, call, "function", fn) ||
                    !add(d, fn, "name", str(d, t->name, strlen(t->name))) ||
                    !add(d, fn, "arguments",
                         str(d, t->arguments, t->arguments_len)))
                    goto end;
            }
        }
        if (m->opaque_count > 1U)
        {
            rc = COG_ERROR_UNSUPPORTED;
            goto end;
        }
        for (size_t j = 0; j < m->opaque_count; ++j)
        {
            const cog_message_opaque_t *o = &m->opaque[j];
            if (p->standard) {
                if (strcmp(o->namespace_id, "openai.chat-completions") ||
                    (strcmp(o->format, "reasoning") && strcmp(o->format, "reasoning_content"))) {
                    rc = COG_ERROR_UNSUPPORTED;
                    goto end;
                }
                if (o->size >= p->config.limits.max_opaque_bytes) { rc = COG_ERROR_LIMIT; goto end; }
                if (!o->size || memchr(o->data, 0, o->size)) {
                    rc = COG_ERROR_PROTOCOL;
                    goto end;
                }
                if (!add(d, msg, o->format, str(d, (const char *)o->data, o->size))) goto end;
                continue;
            }
            if (strcmp(o->namespace_id, "openrouter.chat-completions") != 0 ||
                strcmp(o->format, "json-v1") != 0)
            {
                rc = COG_ERROR_UNSUPPORTED;
                goto end;
            }
            if (o->size > p->config.limits.max_opaque_bytes)
            {
                rc = COG_ERROR_LIMIT;
                goto end;
            }
            yyjson_doc *od = NULL;
            rc = or_json_read(p, (const char *)o->data, o->size, &od);
            if (rc != COG_OK)
                goto end;
            yyjson_val *ov = yyjson_doc_get_root(od),
                       *details = yyjson_obj_get(ov, "reasoning_details");
            if (!yyjson_is_obj(ov) || yyjson_obj_size(ov) != 1U ||
                !yyjson_is_arr(details))
                rc = COG_ERROR_UNSUPPORTED;
            else
            {
                rc = opaque_entries_supported(details);
                if (rc == COG_OK)
                {
                    yyjson_mut_val *copy = yyjson_val_mut_copy(d, details);
                    rc = add(d, msg, "reasoning_details", copy) ? COG_OK
                                                               : COG_ERROR_LIMIT;
                }
            }
            yyjson_doc_free(od);
            if (rc != COG_OK)
                goto end;
            rc = COG_ERROR_LIMIT;
        }
    }
    rc = write_budgeted(p, r, model, d, cap, budget);
end:
    yyjson_mut_doc_free(d);
    return rc;
}
static cog_result_t append_value(yyjson_val *v, char *buf, size_t *len,
                                 size_t cap)
{
    if (v == NULL || yyjson_is_null(v))
        return COG_OK;
    if (!yyjson_is_str(v) ||
        memchr(yyjson_get_str(v), 0, yyjson_get_len(v)) != NULL)
        return COG_ERROR_PROTOCOL;
    size_t n = yyjson_get_len(v);
    if (n >= cap - *len)
        return COG_ERROR_LIMIT;
    memcpy(buf + *len, yyjson_get_str(v), n);
    *len += n;
    buf[*len] = '\0';
    return COG_OK;
}
static cog_result_t opaque_update(or_provider *p, yyjson_val *incoming)
{
    if (!yyjson_is_arr(incoming))
        return COG_ERROR_PROTOCOL;
    p->opaque_present = true;
    size_t i, n;
    yyjson_val *entry;
    yyjson_arr_foreach(incoming, i, n, entry)
    {
        const char *payload = NULL;
        cog_result_t rc = opaque_entry_supported(entry, &payload);
        if (rc != COG_OK)
            return rc;
        yyjson_val *type = yyjson_obj_get(entry, "type");
        yyjson_mut_val *last = yyjson_mut_arr_get_last(p->details);
        /* Nonstream entries are an already-final ordered array, even when
         * adjacent entries share a type/identity. Only stream fragments merge.
         */
        bool merge = p->stream && payload != NULL && last != NULL &&
                     yyjson_mut_equals_str(yyjson_mut_obj_get(last, "type"),
                                           yyjson_get_str(type)) &&
                     yyjson_mut_obj_get(last, "signature") == NULL;
        if (!merge)
        {
            yyjson_mut_val *copy = yyjson_val_mut_copy(p->opaque_doc, entry);
            if (copy == NULL || !yyjson_mut_arr_append(p->details, copy))
                return COG_ERROR_LIMIT;
            continue;
        }
        size_t j, m;
        yyjson_val *key, *value;
        yyjson_obj_foreach(entry, j, m, key, value)
        {
            const char *k = yyjson_get_str(key);
            size_t kn = yyjson_get_len(key);
            yyjson_mut_val *old = yyjson_mut_obj_getn(last, k, kn);
            yyjson_mut_val *copy = NULL;
            if (kn == strlen(payload) && memcmp(k, payload, kn) == 0 &&
                old != NULL)
            {
                if (!yyjson_mut_is_str(old))
                    return COG_ERROR_PROTOCOL;
                size_t a = yyjson_mut_get_len(old), b = yyjson_get_len(value);
                if (a >= p->config.limits.max_opaque_bytes ||
                    b >= p->config.limits.max_opaque_bytes - a)
                    return COG_ERROR_LIMIT;
                memcpy(p->opaque_bytes, yyjson_mut_get_str(old), a);
                memcpy(p->opaque_bytes + a, yyjson_get_str(value), b);
                copy = str(p->opaque_doc, p->opaque_bytes, a + b);
            }
            else
            {
                copy = yyjson_val_mut_copy(p->opaque_doc, value);
                if (copy == NULL)
                    return COG_ERROR_LIMIT;
                if (old != NULL)
                {
                    if (!yyjson_mut_equals(old, copy))
                        return COG_ERROR_UNSUPPORTED;
                    continue;
                }
            }
            yyjson_mut_val *mk = str(p->opaque_doc, k, kn);
            if (mk == NULL || copy == NULL ||
                !yyjson_mut_obj_put(last, mk, copy))
                return COG_ERROR_LIMIT;
        }
    }
    /* Enforce the opaque byte ceiling on every frame, independently of pool. */
    size_t bytes = 0U;
    char *encoded =
        yyjson_mut_write_opts(p->opaque_doc, 0U, &p->writer, &bytes, NULL);
    if (encoded == NULL)
        return COG_ERROR_LIMIT;
    bool fits = bytes < p->config.limits.max_opaque_bytes;
    p->writer.free(p->writer.ctx, encoded);
    return fits ? COG_OK : COG_ERROR_LIMIT;
}
static cog_result_t usage_read(or_provider *p, yyjson_val *u)
{
    if (u == NULL || yyjson_is_null(u))
        return COG_OK;
    if (!yyjson_is_obj(u))
        return COG_ERROR_PROTOCOL;
    cog_usage_t next = {0};
    yyjson_val *a = yyjson_obj_get(u, "prompt_tokens"),
               *b = yyjson_obj_get(u, "completion_tokens");
    if (a != NULL || b != NULL)
    {
        if (!yyjson_is_uint(a) || !yyjson_is_uint(b))
            return COG_ERROR_PROTOCOL;
        next.tokens_known = true;
        next.input_tokens = yyjson_get_uint(a);
        next.output_tokens = yyjson_get_uint(b);
    }
    yyjson_val *reason = yyjson_obj_get(
        yyjson_obj_get(u, "completion_tokens_details"), "reasoning_tokens");
    if (reason != NULL)
    {
        if (!yyjson_is_uint(reason))
            return COG_ERROR_PROTOCOL;
        next.reasoning_tokens_known = true;
        next.reasoning_tokens = yyjson_get_uint(reason);
    }
    yyjson_val *cost = yyjson_obj_get(u, "cost");
    if (cost != NULL && !yyjson_is_null(cost))
    {
        if (!yyjson_is_num(cost) || !isfinite(yyjson_get_num(cost)) ||
            yyjson_get_num(cost) < 0.0)
            return COG_ERROR_PROTOCOL;
        next.cost_known = true;
        next.cost = yyjson_get_num(cost);
        next.currency = "USD";
    }
    if (p->usage_final &&
        ((p->usage.tokens_known && next.tokens_known &&
          (p->usage.input_tokens != next.input_tokens ||
           p->usage.output_tokens != next.output_tokens)) ||
         (p->usage.cost_known && next.cost_known &&
          p->usage.cost != next.cost) ||
         (p->usage.reasoning_tokens_known && next.reasoning_tokens_known &&
          p->usage.reasoning_tokens != next.reasoning_tokens)))
        return COG_ERROR_PROTOCOL;
    /* Later snapshots may add availability but must not erase prior facts. */
    if (!next.tokens_known && p->usage.tokens_known)
    {
        next.tokens_known = true;
        next.input_tokens = p->usage.input_tokens;
        next.output_tokens = p->usage.output_tokens;
    }
    if (!next.cost_known && p->usage.cost_known)
    {
        next.cost_known = true;
        next.cost = p->usage.cost;
        next.currency = "USD";
    }
    if (!next.reasoning_tokens_known && p->usage.reasoning_tokens_known)
    {
        next.reasoning_tokens_known = true;
        next.reasoning_tokens = p->usage.reasoning_tokens;
    }
    p->usage = next;
    p->usage_present = true;
    if (p->finish_seen)
        p->usage_final = true;
    return COG_OK;
}
cog_result_t or_decode(or_provider *p, const char *s, size_t n)
{
    yyjson_doc *d = NULL;
    cog_result_t rc = or_json_read(p, s, n, &d);
    if (rc != COG_OK)
        return rc;
    yyjson_val *root = yyjson_doc_get_root(d), *text = NULL, *images = NULL;
    size_t combined_text = 0U;
    rc = COG_ERROR_PROTOCOL;
    if (!yyjson_is_obj(root))
        goto end;
    if (yyjson_obj_get(root, "error") != NULL)
    {
        rc = COG_ERROR_UNAVAILABLE;
        goto end;
    }
    yyjson_val *choices = yyjson_obj_get(root, "choices");
    if (!yyjson_is_arr(choices) || yyjson_arr_size(choices) > 1U)
        goto end;
    yyjson_val *choice = yyjson_arr_get_first(choices);
    if (choice != NULL)
    {
        yyjson_val *idx = yyjson_obj_get(choice, "index");
        if (!yyjson_is_uint(idx) || yyjson_get_uint(idx) != 0U)
            goto end;
        yyjson_val *delta =
            yyjson_obj_get(choice, p->stream ? "delta" : "message");
        if (!yyjson_is_obj(delta))
            goto end;
        yyjson_val *role = yyjson_obj_get(delta, "role");
        if (role != NULL && !yyjson_equals_str(role, "assistant") &&
            !yyjson_equals_str(role, ""))
            goto end;
        text = yyjson_obj_get(delta, "content");
        if (text != NULL && !yyjson_is_null(text) &&
            (!yyjson_is_str(text) ||
             memchr(yyjson_get_str(text), 0, yyjson_get_len(text)) != NULL))
            goto end;
        size_t tn = yyjson_is_str(text) ? yyjson_get_len(text) : 0U;
        images = yyjson_obj_get(delta, "images");
        if (images && !yyjson_is_null(images) && !yyjson_is_arr(images)) goto end;
        if (yyjson_arr_size(images) && !(p->requested_outputs & COG_MODEL_CAPABILITY_IMAGE_OUTPUT)) {
            rc = COG_ERROR_UNSUPPORTED;
            goto end;
        }
        yyjson_val *audio = yyjson_obj_get(delta, "audio");
        if (audio && !yyjson_is_null(audio)) {
            if (!(p->requested_outputs & COG_MODEL_CAPABILITY_AUDIO_OUTPUT)) {
                rc = COG_ERROR_UNSUPPORTED;
                goto end;
            }
            if (p->finish_seen) goto end;
            rc = or_audio_data(p, audio);
            if (rc != COG_OK) goto end;
            rc = COG_ERROR_PROTOCOL;
            yyjson_val *transcript = yyjson_obj_get(audio, "transcript");
            if (transcript && !yyjson_is_null(transcript)) {
                if (!yyjson_is_str(transcript) ||
                    memchr(yyjson_get_str(transcript), 0, yyjson_get_len(transcript))) goto end;
                /* A chat frame may carry both a spoken transcript and ordinary
                 * content. Retain both, in content-then-transcript order. */
                if (tn && yyjson_get_len(transcript)) {
                    size_t transcript_size = yyjson_get_len(transcript);
                    if (transcript_size > p->config.limits.max_frame_bytes - tn) {
                        rc = COG_ERROR_LIMIT;
                        goto end;
                    }
                    memcpy(p->line, yyjson_get_str(text), tn);
                    memcpy(p->line + tn, yyjson_get_str(transcript), transcript_size);
                    tn += transcript_size;
                    combined_text = tn;
                    text = NULL;
                } else if (!tn) {
                    text = transcript;
                    tn = yyjson_get_len(text);
                }
            }
        }
        yyjson_val *tools = yyjson_obj_get(delta, "tool_calls");
        if (tools != NULL && !yyjson_is_null(tools) && !yyjson_is_arr(tools))
            goto end;
        yyjson_val *opaque = yyjson_obj_get(delta, "reasoning_details");
        if (p->finish_seen &&
            (tn != 0U || yyjson_arr_size(tools) != 0U || yyjson_arr_size(images) != 0U || opaque != NULL))
            goto end;
        /* Unknown explicit continuation/signature channels are not discarded.
         */
        if (p->standard) {
            /* A text-only canonical message cannot carry a typed refusal or
             * legacy function_call without changing its meaning. */
            yyjson_val *refusal = yyjson_obj_get(delta, "refusal");
            yyjson_val *legacy = yyjson_obj_get(delta, "function_call");
            if ((refusal && !yyjson_is_null(refusal) && !yyjson_equals_str(refusal, "")) ||
                (legacy && !yyjson_is_null(legacy))) {
                rc = COG_ERROR_UNSUPPORTED;
                goto end;
            }
            if ((opaque && !yyjson_is_null(opaque)) || yyjson_obj_get(delta, "signature")) {
                rc = COG_ERROR_UNSUPPORTED;
                goto end;
            }
            opaque = NULL;
            static const char *const keys[] = {"reasoning", "reasoning_content"};
            for (size_t k = 0; k < 2U; ++k) {
                yyjson_val *part = yyjson_obj_get(delta, keys[k]);
                if (!part || yyjson_is_null(part)) continue;
                if (p->finish_seen || (p->reasoning_field && strcmp(p->reasoning_field, keys[k]))) goto end;
                rc = append_value(part, p->opaque_bytes, &p->opaque_len, p->config.limits.max_opaque_bytes);
                if (rc != COG_OK) goto end;
                rc = COG_ERROR_PROTOCOL;
                p->reasoning_field = keys[k];
                p->opaque_present = p->opaque_len != 0U;
            }
        } else if (yyjson_obj_get(delta, "reasoning") != NULL ||
            yyjson_obj_get(delta, "signature") != NULL ||
            yyjson_obj_get(delta, "reasoning_content") != NULL)
        {
            rc = COG_ERROR_UNSUPPORTED;
            goto end;
        }
        size_t i, count;
        yyjson_val *call;
        yyjson_arr_foreach(tools, i, count, call)
        {
            yyjson_val *index = yyjson_obj_get(call, "index");
            size_t slot = i;
            if (p->stream)
            {
                if (!yyjson_is_uint(index))
                    goto end;
                if (yyjson_get_uint(index) >= p->config.limits.max_tool_calls)
                {
                    rc = COG_ERROR_LIMIT;
                    goto end;
                }
                slot = (size_t)yyjson_get_uint(index);
            }
            else if (slot >= p->config.limits.max_tool_calls)
            {
                rc = COG_ERROR_LIMIT;
                goto end;
            }
            or_tool *t = &p->tools[slot];
            yyjson_val *type = yyjson_obj_get(call, "type"),
                       *fn = yyjson_obj_get(call, "function");
            if ((type != NULL && !yyjson_equals_str(type, "function")) ||
                (fn != NULL && !yyjson_is_obj(fn)))
                goto end;
            rc = append_value(yyjson_obj_get(call, "id"), t->id, &t->id_len,
                              p->config.limits.max_tool_id_bytes);
            if (rc != COG_OK)
                goto end;
            rc = append_value(yyjson_obj_get(fn, "name"), t->name, &t->name_len,
                              p->config.limits.max_tool_name_bytes);
            if (rc != COG_OK)
                goto end;
            rc = append_value(yyjson_obj_get(fn, "arguments"), t->arguments,
                              &t->arguments_len,
                              p->config.limits.max_tool_arguments_bytes);
            if (rc != COG_OK)
                goto end;
            t->seen = true;
            rc = COG_ERROR_PROTOCOL;
        }
        if (opaque != NULL)
        {
            rc = opaque_update(p, opaque);
            if (rc != COG_OK)
                goto end;
            rc = COG_ERROR_PROTOCOL;
        }
        yyjson_val *finish = yyjson_obj_get(choice, "finish_reason");
        if (finish != NULL && !yyjson_is_null(finish))
        {
            cog_finish_reason_t f;
            if (yyjson_equals_str(finish, "stop"))
                f = COG_FINISH_REASON_STOP;
            else if (yyjson_equals_str(finish, "tool_calls"))
                f = COG_FINISH_REASON_TOOL_CALLS;
            else if (yyjson_equals_str(finish, "length"))
                f = COG_FINISH_REASON_LENGTH;
            else if (yyjson_equals_str(finish, "content_filter"))
                f = COG_FINISH_REASON_CONTENT_FILTER;
            else
                goto end;
            if (p->finish_seen && p->finish != f)
                goto end;
            p->finish = f;
            p->finish_seen = true;
        }
        if (tn > p->config.limits.max_text_bytes - p->text_len)
        {
            rc = COG_ERROR_LIMIT;
            goto end;
        }
    }
    rc = usage_read(p, yyjson_obj_get(root, "usage"));
    if (rc != COG_OK)
        goto end;
    if (combined_text || (yyjson_is_str(text) && yyjson_get_len(text) != 0U))
    {
        cog_provider_delta_t item = {.kind = COG_PROVIDER_DELTA_TEXT,
                                     .data = combined_text ? p->line : yyjson_get_str(text),
                                     .data_len = combined_text ? combined_text : yyjson_get_len(text)};
        rc = or_emit(p, &item);
        if (rc == COG_OK)
            p->text_len += item.data_len;
    }
    else
        rc = COG_OK;
    if (rc == COG_OK && yyjson_arr_size(images)) {
        yyjson_arr_iter_init(images, &p->image_iter);
        p->image_doc = d;
        d = NULL;
        rc = or_emit_image(p);
    }
end:
    yyjson_doc_free(d);
    return rc;
}
cog_result_t or_eof(or_provider *p)
{
    if (!p->finish_seen ||
        (p->stream && (!p->done || p->line_len != 0U || p->frame_len != 0U)))
        return COG_ERROR_PROTOCOL;
    size_t seen = 0U;
    for (size_t i = 0; i < p->config.limits.max_tool_calls; ++i)
    {
        or_tool *t = &p->tools[i];
        if (!t->seen)
            continue;
        ++seen;
        if (t->id_len == 0U || t->name_len == 0U)
            return COG_ERROR_PROTOCOL;
        for (size_t j = 0; j < i; ++j)
            if (p->tools[j].seen && strcmp(t->id, p->tools[j].id) == 0)
                return COG_ERROR_PROTOCOL;
        yyjson_doc *d = NULL;
        cog_result_t rc = or_json_read(p, t->arguments, t->arguments_len, &d);
        if (rc != COG_OK)
            return rc;
        bool object = yyjson_is_obj(yyjson_doc_get_root(d));
        yyjson_doc_free(d);
        if (!object)
            return COG_ERROR_PROTOCOL;
    }
    if ((seen != 0U) != (p->finish == COG_FINISH_REASON_TOOL_CALLS))
        return COG_ERROR_PROTOCOL;
    if (p->opaque_present && !p->standard)
    {
        size_t n = 0U;
        char *s =
            yyjson_mut_write_opts(p->opaque_doc, 0U, &p->writer, &n, NULL);
        if (s == NULL)
            return COG_ERROR_LIMIT;
        if (n >= p->config.limits.max_opaque_bytes)
        {
            p->writer.free(p->writer.ctx, s);
            return COG_ERROR_LIMIT;
        }
        memcpy(p->opaque_bytes, s, n + 1U);
        p->opaque_len = n;
        p->writer.free(p->writer.ctx, s);
    }
    if ((p->requested_outputs & COG_MODEL_CAPABILITY_AUDIO_OUTPUT) && p->finish == COG_FINISH_REASON_STOP) {
        cog_result_t rc = or_finish_audio(p);
        if (rc != COG_OK) return rc;
    }
    p->finalizing = true;
    p->final_stage = 0U;
    p->final_tool = 0U;
    return COG_OK;
}
cog_result_t or_expand(or_provider *p)
{
    if (p->item_ready || !p->finalizing)
        return COG_OK;
    cog_provider_delta_t item = {0};
    if (p->audio_pending) {
        item.kind = COG_PROVIDER_DELTA_MEDIA;
        item.media_type = "audio/wav";
        item.data = p->preflight_request;
        item.data_len = p->pcm_bytes + 44U;
        p->audio_pending = false;
        return or_emit(p, &item);
    }
    while (p->final_tool < p->config.limits.max_tool_calls)
    {
        size_t i = p->final_tool;
        or_tool *t = &p->tools[i];
        if (!t->seen)
        {
            ++p->final_tool;
            continue;
        }
        item.tool_index = i;
        item.tool_call_id = t->id;
        if (p->final_stage == 0U)
        {
            item.kind = COG_PROVIDER_DELTA_TOOL_BEGIN;
            item.tool_name = t->name;
        }
        else if (p->final_stage == 1U)
        {
            item.kind = COG_PROVIDER_DELTA_TOOL_ARGUMENTS;
            item.data = t->arguments;
            item.data_len = t->arguments_len;
        }
        else
            item.kind = COG_PROVIDER_DELTA_TOOL_END;
        cog_result_t rc = or_emit(p, &item);
        if (rc != COG_OK)
            return rc;
        if (++p->final_stage == 3U)
        {
            p->final_stage = 0U;
            ++p->final_tool;
        }
        return COG_OK;
    }
    if (p->final_stage == 0U)
    {
        p->final_stage = 1U;
        if (p->opaque_present)
        {
            item.kind = COG_PROVIDER_DELTA_OPAQUE;
            item.opaque = (cog_message_opaque_t){
                p->standard ? "openai.chat-completions" : "openrouter.chat-completions",
                p->standard ? p->reasoning_field : "json-v1",
                (const unsigned char *)p->opaque_bytes, p->opaque_len};
            return or_emit(p, &item);
        }
    }
    if (p->final_stage == 1U)
    {
        p->final_stage = 2U;
        if (p->usage_present)
        {
            item.kind = COG_PROVIDER_DELTA_USAGE;
            item.usage = p->usage;
            return or_emit(p, &item);
        }
    }
    p->finalizing = false;
    p->terminal = true;
    p->outcome = COG_OK;
    return COG_OK;
}
