/** @file control.c @brief Pure CGL1 envelopes and typed command bodies. */
#include "control.h"
#include "codec_internal.h"

static bool message_valid(const cog_cli_control_message_t *m, size_t sid)
{
    if (m->kind < COG_CLI_CONTROL_UI_HELLO || m->kind > COG_CLI_CONTROL_CHILD_INPUT_RESULT ||
        m->lane < COG_CLI_LANE_COMMAND || m->lane > COG_CLI_LANE_RESOURCE ||
        m->sender_incarnation == 0U || m->wire_id == 0U ||
        ((m->worker.incarnation == 0U) != (m->worker.number == 0U)) ||
        ((m->agent_id == 0U) != (m->execution_epoch == 0U))) return false;
    if ((m->kind >= COG_CLI_CONTROL_RESOURCE_REQUEST && m->kind <= COG_CLI_CONTROL_RESOURCE_READY) !=
        (m->lane == COG_CLI_LANE_RESOURCE)) return false;
    if (m->kind >= COG_CLI_CONTROL_CHILD_INPUT &&
        (m->lane != COG_CLI_LANE_COMMAND || m->agent_id == 0U ||
         (m->kind == COG_CLI_CONTROL_CHILD_INPUT_RESULT) != (m->reply_to != 0U))) return false;
    if (m->worker.incarnation == 0U) {
        if (m->owner_peer != 0U || m->agent_id != 0U) return false;
    } else if (m->owner_peer == 0U) return false;
    if (m->kind == COG_CLI_CONTROL_UI_HELLO) {
        if (m->worker.incarnation != 0U) return false;
        return sid == 0U || cli_wire_session(m->session_id, sid);
    }
    return m->runtime_incarnation != 0U && cli_wire_session(m->session_id, sid);
}
static bool encode_disjoint(const void *view, size_t view_size, const void *text,
    size_t text_size, const void *payload, size_t payload_size,
    const void *output, size_t capacity, const size_t *required)
{
    return cli_wire_disjoint(output, capacity, required, sizeof(*required)) &&
        cli_wire_disjoint(view, view_size, output, capacity) &&
        cli_wire_disjoint(view, view_size, required, sizeof(*required)) &&
        cli_wire_disjoint(text, text_size, output, capacity) &&
        cli_wire_disjoint(text, text_size, required, sizeof(*required)) &&
        cli_wire_disjoint(payload, payload_size, output, capacity) &&
        cli_wire_disjoint(payload, payload_size, required, sizeof(*required));
}

cog_result_t cli_job_token_parse(const char *token, cog_tool_job_id_t *id)
{
    if (token == NULL || id == NULL) return COG_ERROR_NULL_PTR;
    if (strlen(token) != 20U || strncmp(token, "job-", 4U) != 0) return COG_ERROR_INVALID_ARG;
    cog_tool_job_id_t value = 0U;
    for (size_t i = 4U; i < 20U; ++i) {
        unsigned char digit = (unsigned char)token[i];
        if (digit >= '0' && digit <= '9') value = (value << 4U) | (unsigned)(digit - '0');
        else if (digit >= 'a' && digit <= 'f') value = (value << 4U) | (unsigned)(digit - 'a' + 10);
        else return COG_ERROR_INVALID_ARG;
    }
    if (value == 0U) return COG_ERROR_INVALID_ARG;
    *id = value;
    return COG_OK;
}

static bool job_request_valid(const cog_cli_job_request_t *request)
{
    return request->opcode >= COG_CLI_JOB_QUERY &&
        request->opcode <= COG_CLI_JOB_APPROVAL_DETAIL &&
        request->observed_generation != 0U && request->observed_sequence != 0U &&
        request->key != 0U;
}

cog_result_t cog_cli_job_request_encode(const cog_cli_job_request_t *request,
    void *dst, size_t capacity, size_t *required)
{
    if (request == NULL || required == NULL || (dst == NULL && capacity != 0U))
        return COG_ERROR_NULL_PTR;
    if (!job_request_valid(request) ||
        !encode_disjoint(request, sizeof(*request), NULL, 0U, NULL, 0U, dst, capacity, required))
        return COG_ERROR_INVALID_ARG;
    *required = COG_CLI_JOB_REQUEST_BYTES;
    if (capacity < *required) return COG_ERROR_OVERFLOW;
    cli_wire_writer_t writer = {dst, 0U, true};
    cli_wire_put(&writer, (uint64_t)request->opcode, 1U);
    cli_wire_put(&writer, request->observed_generation, 8U);
    cli_wire_put(&writer, request->observed_sequence, 8U);
    cli_wire_put(&writer, request->key, 8U);
    return COG_OK;
}

cog_result_t cog_cli_job_request_decode(const void *src, size_t bytes,
    cog_cli_job_request_t *request)
{
    if (src == NULL || request == NULL) return COG_ERROR_NULL_PTR;
    if (!cli_wire_disjoint(src, bytes, request, sizeof(*request))) return COG_ERROR_INVALID_ARG;
    if (bytes != COG_CLI_JOB_REQUEST_BYTES) return COG_ERROR_PROTOCOL;
    cli_wire_reader_t reader = {src, bytes, 0U, true};
    cog_cli_job_request_t decoded;
    decoded.opcode = (cog_cli_job_opcode_t)cli_wire_get(&reader, 1U);
    decoded.observed_generation = cli_wire_get(&reader, 8U);
    decoded.observed_sequence = cli_wire_get(&reader, 8U);
    decoded.key = cli_wire_get(&reader, 8U);
    if (!job_request_valid(&decoded)) return COG_ERROR_PROTOCOL;
    *request = decoded;
    return COG_OK;
}

static bool job_reply_valid(const cog_cli_job_reply_t *reply)
{
    return (reply->opcode == COG_CLI_JOB_QUERY || reply->opcode == COG_CLI_JOB_APPROVAL_DETAIL) &&
        reply->key != 0U && reply->bytes != 0U && cli_wire_utf8(reply->text, reply->bytes);
}

cog_result_t cog_cli_job_reply_encode(const cog_cli_job_reply_t *reply,
    void *dst, size_t capacity, size_t *required)
{
    if (reply == NULL || required == NULL || (dst == NULL && capacity != 0U))
        return COG_ERROR_NULL_PTR;
    size_t size = COG_CLI_JOB_REPLY_PREFIX_BYTES;
    if (reply->bytes > UINT32_MAX || !cli_wire_add(&size, reply->bytes)) return COG_ERROR_LIMIT;
    if (!job_reply_valid(reply) ||
        !encode_disjoint(reply, sizeof(*reply), reply->text, reply->bytes, NULL, 0U, dst, capacity, required))
        return COG_ERROR_INVALID_ARG;
    *required = size;
    if (capacity < size) return COG_ERROR_OVERFLOW;
    cli_wire_writer_t writer = {dst, 0U, true};
    cli_wire_put(&writer, (uint64_t)reply->opcode, 1U);
    cli_wire_put(&writer, reply->key, 8U);
    cli_wire_string(&writer, reply->text, reply->bytes);
    return COG_OK;
}

cog_result_t cog_cli_job_reply_decode(const void *src, size_t bytes,
    cog_cli_job_reply_t *reply)
{
    if (src == NULL || reply == NULL) return COG_ERROR_NULL_PTR;
    if (!cli_wire_disjoint(src, bytes, reply, sizeof(*reply))) return COG_ERROR_INVALID_ARG;
    cli_wire_reader_t reader = {src, bytes, 0U, true};
    cog_cli_job_reply_t decoded;
    decoded.opcode = (cog_cli_job_opcode_t)cli_wire_get(&reader, 1U);
    decoded.key = cli_wire_get(&reader, 8U);
    decoded.bytes = (size_t)cli_wire_get(&reader, 4U);
    decoded.text = (const char *)cli_wire_take(&reader, decoded.bytes);
    if (!reader.valid || reader.used != bytes || !job_reply_valid(&decoded)) return COG_ERROR_PROTOCOL;
    *reply = decoded;
    return COG_OK;
}

cog_result_t cog_cli_control_encode(const cog_cli_control_message_t *message,
    void *output, size_t capacity, size_t *required)
{
    if (message == NULL || required == NULL || (output == NULL && capacity != 0U)) return COG_ERROR_NULL_PTR;
    size_t sid;
    if (!cli_wire_cstr(message->session_id, 127U, &sid) ||
        !message_valid(message, sid) || (message->payload == NULL && message->payload_len != 0U) ||
        message->payload_len > UINT32_MAX) return COG_ERROR_INVALID_ARG;
    if (!encode_disjoint(message, sizeof(*message), message->session_id, sid + 1U,
        message->payload, message->payload_len, output, capacity, required)) return COG_ERROR_INVALID_ARG;
    size_t size = 83U + sid;
    if (!cli_wire_add(&size, message->payload_len)) return COG_ERROR_LIMIT;
    *required = size;
    if (capacity < size) return COG_ERROR_OVERFLOW;
    cli_wire_writer_t w = {output, 0U, true};
    cli_wire_bytes(&w, "CGL1", 4U); cli_wire_put(&w, (uint64_t)message->kind, 1U);
    cli_wire_put(&w, (uint64_t)message->lane, 1U);
    cli_wire_put(&w, message->runtime_incarnation, 8U); cli_wire_put(&w, message->sender_incarnation, 8U);
    cli_wire_put(&w, message->wire_id, 8U); cli_wire_put(&w, message->reply_to, 8U);
    cli_wire_put(&w, message->worker.incarnation, 8U); cli_wire_put(&w, message->worker.number, 8U);
    cli_wire_put(&w, message->owner_peer, 8U); cli_wire_put(&w, message->agent_id, 8U);
    cli_wire_put(&w, message->execution_epoch, 8U); cli_wire_put(&w, sid, 1U);
    cli_wire_bytes(&w, message->session_id, sid); cli_wire_put(&w, message->payload_len, 4U);
    cli_wire_bytes(&w, message->payload, message->payload_len);
    return COG_OK;
}
cog_result_t cog_cli_control_decode(const void *input, size_t input_len,
    cog_cli_control_message_t *message, void *storage, size_t capacity, size_t *required)
{
    if (input == NULL || message == NULL || required == NULL ||
        (storage == NULL && capacity != 0U)) return COG_ERROR_NULL_PTR;
    if (input_len < 4U || memcmp(input, "CGL", 3U) != 0) return COG_ERROR_PROTOCOL;
    const unsigned char *p = input;
    if (p[3] != '1') return COG_ERROR_UNSUPPORTED;
    cli_wire_reader_t r = {p, input_len, 4U, true};
    cog_cli_control_message_t m = {0};
    m.kind = (cog_cli_control_kind_t)cli_wire_get(&r, 1U);
    m.lane = (cog_cli_control_lane_t)cli_wire_get(&r, 1U);
    m.runtime_incarnation = cli_wire_get(&r, 8U); m.sender_incarnation = cli_wire_get(&r, 8U);
    m.wire_id = cli_wire_get(&r, 8U); m.reply_to = cli_wire_get(&r, 8U);
    m.worker.incarnation = cli_wire_get(&r, 8U); m.worker.number = cli_wire_get(&r, 8U);
    m.owner_peer = cli_wire_get(&r, 8U); m.agent_id = cli_wire_get(&r, 8U);
    m.execution_epoch = cli_wire_get(&r, 8U);
    size_t sid = (size_t)cli_wire_get(&r, 1U);
    m.session_id = (const char *)cli_wire_take(&r, sid);
    m.payload_len = (size_t)cli_wire_get(&r, 4U);
    m.payload = cli_wire_take(&r, m.payload_len);
    if (!r.valid || r.used != input_len || !message_valid(&m, sid)) return COG_ERROR_PROTOCOL;
    const cli_wire_region_t regions[] = {{input, input_len}, {message, sizeof(*message)},
        {storage, capacity}, {required, sizeof(*required)}};
    if (!cli_wire_regions(regions, 4U)) return COG_ERROR_PROTOCOL;
    size_t need = sid + 1U;
    if (!cli_wire_add(&need, m.payload_len)) return COG_ERROR_LIMIT;
    *required = need;
    if (capacity < need) return COG_ERROR_OVERFLOW;
    char *out = storage;
    m.session_id = cli_wire_copy(&out, m.session_id, sid);
    if (m.payload_len != 0U) memcpy(out, m.payload, m.payload_len);
    m.payload = out; *message = m;
    return COG_OK;
}

static bool command_valid(const cog_cli_command_t *c, size_t *sid)
{
    *sid = 0U;
    if (c->kind < COG_CLI_COMMAND_SUBMIT || (c->kind > COG_CLI_COMMAND_FORK && c->kind != COG_CLI_COMMAND_MEDIA && c->kind != COG_CLI_COMMAND_MEDIA_READ) ||
        c->observed_generation == 0U || c->observed_sequence == 0U) return false;
    bool text = c->kind == COG_CLI_COMMAND_MEDIA || c->kind == COG_CLI_COMMAND_SUBMIT || c->kind == COG_CLI_COMMAND_CONTINUE || c->kind == COG_CLI_COMMAND_RELOAD;
    if (c->kind == COG_CLI_COMMAND_MEDIA_READ) {
        if (c->range.limit > COG_CLI_MEDIA_RANGE_BYTES) return false;
    } else if (c->range.part || c->range.offset || c->range.limit) return false;
    bool node = c->kind == COG_CLI_COMMAND_MEDIA_READ || c->kind == COG_CLI_COMMAND_CONTINUE || c->kind == COG_CLI_COMMAND_POLICY || c->kind == COG_CLI_COMMAND_FORK;
    bool policy = c->kind == COG_CLI_COMMAND_POLICY;
    if ((!text && (c->text != NULL || c->text_len != 0U)) ||
        (text && (c->text_len > UINT32_MAX || !cli_wire_utf8(c->text, c->text_len))) ||
        (node ? c->node_id == 0U : c->node_id != 0U) ||
        (policy ? c->nonce == 0U || c->call_ordinal > 15U || c->decision < 1U || c->decision > 2U :
            c->nonce != 0U || c->call_ordinal != 0U || c->decision != 0U) ||
        (c->kind == COG_CLI_COMMAND_RELOAD ? c->reload_field < 1U || c->reload_field > 3U : c->reload_field != 0U) ||
        (c->kind != COG_CLI_COMMAND_CANCEL && c->agent_id != 0U)) return false;
    if (policy) {
        if (!cli_wire_cstr(c->target_session_id, 127U, sid) || !cli_wire_session(c->target_session_id, *sid)) return false;
    } else if (c->target_session_id != NULL) return false;
    if (c->kind == COG_CLI_COMMAND_HANDOFF)
        return (c->target.incarnation == 0U) == (c->target.number == 0U);
    return c->target.incarnation == 0U && c->target.number == 0U;
}
static void command_write(cli_wire_writer_t *w, const cog_cli_command_t *c, size_t sid)
{
    cli_wire_put(w, (uint64_t)c->kind, 1U); cli_wire_put(w, c->observed_generation, 8U);
    cli_wire_put(w, c->observed_sequence, 8U);
    switch (c->kind) {
    case COG_CLI_COMMAND_MEDIA_READ:
        cli_wire_put(w, c->node_id, 8U); cli_wire_put(w, c->range.part, 2U);
        cli_wire_put(w, c->range.offset, 4U); cli_wire_put(w, c->range.limit, 2U); break;
    case COG_CLI_COMMAND_MEDIA:
    case COG_CLI_COMMAND_SUBMIT: cli_wire_string(w, c->text, c->text_len); break;
    case COG_CLI_COMMAND_CONTINUE:
        cli_wire_put(w, c->node_id, 8U); cli_wire_string(w, c->text, c->text_len); break;
    case COG_CLI_COMMAND_POLICY:
        cli_wire_string(w, c->target_session_id, sid); cli_wire_put(w, c->node_id, 8U);
        cli_wire_put(w, c->call_ordinal, 2U); cli_wire_put(w, c->nonce, 8U);
        cli_wire_put(w, c->decision, 1U); break;
    case COG_CLI_COMMAND_CANCEL: cli_wire_put(w, c->agent_id, 8U); break;
    case COG_CLI_COMMAND_RELOAD:
        cli_wire_put(w, c->reload_field, 1U); cli_wire_string(w, c->text, c->text_len); break;
    case COG_CLI_COMMAND_HANDOFF:
        cli_wire_put(w, c->target.incarnation, 8U); cli_wire_put(w, c->target.number, 8U); break;
    case COG_CLI_COMMAND_FORK: cli_wire_put(w, c->node_id, 8U); break;
    case COG_CLI_COMMAND_SHUTDOWN: case COG_CLI_COMMAND_RESYNC: break;
    }
}
cog_result_t cog_cli_command_encode(const cog_cli_command_t *command,
    void *output, size_t capacity, size_t *required)
{
    if (command == NULL || required == NULL || (output == NULL && capacity != 0U)) return COG_ERROR_NULL_PTR;
    size_t sid;
    if (!command_valid(command, &sid) ||
        !encode_disjoint(command, sizeof(*command), command->target_session_id, sid == 0U ? 0U : sid + 1U,
            command->text, command->text_len, output, capacity, required)) return COG_ERROR_INVALID_ARG;
    cli_wire_writer_t w = {NULL, 0U, true}; command_write(&w, command, sid);
    if (!w.valid) return COG_ERROR_LIMIT;
    *required = w.used;
    if (capacity < w.used) return COG_ERROR_OVERFLOW;
    w = (cli_wire_writer_t){output, 0U, true}; command_write(&w, command, sid);
    return COG_OK;
}
cog_result_t cog_cli_command_decode(const void *input, size_t input_len,
    cog_cli_command_t *command, void *storage, size_t capacity, size_t *required)
{
    if (input == NULL || command == NULL || required == NULL || (storage == NULL && capacity != 0U)) return COG_ERROR_NULL_PTR;
    cli_wire_reader_t r = {input, input_len, 0U, true};
    cog_cli_command_t c = {0};
    c.kind = (cog_cli_command_kind_t)cli_wire_get(&r, 1U);
    c.observed_generation = cli_wire_get(&r, 8U); c.observed_sequence = cli_wire_get(&r, 8U);
    size_t sid = 0U, need = 0U;
    switch (c.kind) {
    case COG_CLI_COMMAND_MEDIA_READ:
        c.node_id = cli_wire_get(&r, 8U); c.range.part = (uint16_t)cli_wire_get(&r, 2U);
        c.range.offset = (uint32_t)cli_wire_get(&r, 4U); c.range.limit = (uint16_t)cli_wire_get(&r, 2U); break;
    case COG_CLI_COMMAND_MEDIA:
    case COG_CLI_COMMAND_SUBMIT: c.text = cli_wire_read_string(&r, &c.text_len); break;
    case COG_CLI_COMMAND_CONTINUE:
        c.node_id = cli_wire_get(&r, 8U); c.text = cli_wire_read_string(&r, &c.text_len); break;
    case COG_CLI_COMMAND_POLICY:
        c.target_session_id = cli_wire_read_string(&r, &sid); c.node_id = cli_wire_get(&r, 8U);
        c.call_ordinal = (uint16_t)cli_wire_get(&r, 2U); c.nonce = cli_wire_get(&r, 8U);
        c.decision = (uint8_t)cli_wire_get(&r, 1U); break;
    case COG_CLI_COMMAND_CANCEL: c.agent_id = cli_wire_get(&r, 8U); break;
    case COG_CLI_COMMAND_RELOAD:
        c.reload_field = (uint8_t)cli_wire_get(&r, 1U); c.text = cli_wire_read_string(&r, &c.text_len); break;
    case COG_CLI_COMMAND_HANDOFF:
        c.target.incarnation = cli_wire_get(&r, 8U); c.target.number = cli_wire_get(&r, 8U); break;
    case COG_CLI_COMMAND_FORK: c.node_id = cli_wire_get(&r, 8U); break;
    case COG_CLI_COMMAND_SHUTDOWN: case COG_CLI_COMMAND_RESYNC: break;
    default: return COG_ERROR_PROTOCOL;
    }
    if (!r.valid || r.used != input_len) return COG_ERROR_PROTOCOL;
    /* Wire strings have no trailing NUL yet; validate scalars with a bounded ID copy. */
    char id[128];
    if (c.kind == COG_CLI_COMMAND_POLICY) {
        if (!cli_wire_session(c.target_session_id, sid)) return COG_ERROR_PROTOCOL;
        memcpy(id, c.target_session_id, sid); id[sid] = '\0'; c.target_session_id = id;
    }
    size_t checked_sid;
    if (!command_valid(&c, &checked_sid)) return COG_ERROR_PROTOCOL;
    const cli_wire_region_t regions[] = {{input, input_len}, {command, sizeof(*command)},
        {storage, capacity}, {required, sizeof(*required)}};
    if (!cli_wire_regions(regions, 4U)) return COG_ERROR_PROTOCOL;
    if (c.text != NULL && (!cli_wire_add(&need, c.text_len) || !cli_wire_add(&need, 1U))) return COG_ERROR_LIMIT;
    if (c.target_session_id != NULL && !cli_wire_add(&need, sid + 1U)) return COG_ERROR_LIMIT;
    *required = need;
    if (capacity < need) return COG_ERROR_OVERFLOW;
    char *out = storage;
    if (c.text != NULL) c.text = cli_wire_copy(&out, c.text, c.text_len);
    if (c.target_session_id != NULL) c.target_session_id = cli_wire_copy(&out, id, sid);
    *command = c;
    return COG_OK;
}

static bool child_identity_valid(const cog_cli_instruction_identity_t *id)
{
    if (id->catalog_generation != 0U && id->snapshot_id != 0U) return true;
    if (id->catalog_generation != 0U || id->snapshot_id != 0U) return false;
    for (size_t i=0U;i<sizeof(id->sha256);++i) if(id->sha256[i]!=0U) return false;
    return true;
}
cog_result_t cli_child_start_wrap(const cog_cli_instruction_identity_t *identity,
    const void *legacy, size_t legacy_bytes, void *output, size_t capacity, size_t *required)
{
    if(identity==NULL || legacy==NULL || required==NULL || (output==NULL && capacity!=0U))
        return COG_ERROR_NULL_PTR;
    if(!child_identity_valid(identity) || legacy_bytes==0U) return COG_ERROR_INVALID_ARG;
    if(legacy_bytes>UINT32_MAX || legacy_bytes>SIZE_MAX-56U) return COG_ERROR_LIMIT;
    size_t need=legacy_bytes+56U;
    if(capacity<need) { *required=need;return COG_ERROR_OVERFLOW; }
    if(!cli_wire_disjoint(legacy,legacy_bytes,output,need)) return COG_ERROR_INVALID_ARG;
    cli_wire_writer_t w={output,0U,true};
    memcpy(w.bytes,"CGS2",4U);w.used=4U;
    cli_wire_put(&w,identity->catalog_generation,8U);cli_wire_put(&w,identity->snapshot_id,8U);
    memcpy(w.bytes+w.used,identity->sha256,32U);w.used+=32U;
    cli_wire_put(&w,legacy_bytes,4U);memcpy(w.bytes+w.used,legacy,legacy_bytes);
    *required=need;return COG_OK;
}
cog_result_t cli_child_start_unwrap(const void *input,size_t length,
    cog_cli_instruction_identity_t *identity,const void **legacy,size_t *legacy_bytes)
{
    if(input==NULL || identity==NULL || legacy==NULL || legacy_bytes==NULL) return COG_ERROR_NULL_PTR;
    if(length<4U) return COG_ERROR_PROTOCOL;
    if(memcmp(input,"CGS2",4U)!=0)
        return memcmp(input,"CGS",3U)==0 ? COG_ERROR_UNSUPPORTED : COG_ERROR_PROTOCOL;
    if(length<56U) return COG_ERROR_PROTOCOL;
    cli_wire_reader_t r={input,length,4U,true};
    cog_cli_instruction_identity_t id={0};
    id.catalog_generation=cli_wire_get(&r,8U);id.snapshot_id=cli_wire_get(&r,8U);
    memcpy(id.sha256,r.bytes+r.used,32U);r.used+=32U;
    size_t n=(size_t)cli_wire_get(&r,4U);
    if(!r.valid || n==0U || n!=length-r.used || !child_identity_valid(&id)) return COG_ERROR_PROTOCOL;
    *identity=id;*legacy=r.bytes+r.used;*legacy_bytes=n;return COG_OK;
}
