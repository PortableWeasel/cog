#include <cog/model_catalog.h>
#include "provider_prefix.h"
#include <yyjson.h>
#include <stdio.h>
#include <string.h>

cog_result_t cog_model_catalog_request(cog_net_ctx_t *net, const char *contract,
    const char *base_url, const char *token, cog_request_id_t *id)
{
    if (!net || !contract || !base_url || !id) return COG_ERROR_NULL_PTR;
    bool standard = !strcmp(contract, "openai.chat-completions");
    if (!standard && strcmp(contract, "openrouter.chat-completions")) return COG_ERROR_UNSUPPORTED;
    if (token != NULL) {
        if (!*token) return COG_ERROR_DENIED;
        for (const unsigned char *p = (const unsigned char *)token; *p; ++p)
            if (*p <= 32U || *p == 127U) return COG_ERROR_INVALID_ARG;
    }
    char url[4112], header[8192];
    size_t n = strlen(base_url);
    if (!n || n >= sizeof(url) - sizeof("/models")) return COG_ERROR_INVALID_ARG;
    memcpy(url, base_url, n);
    if (url[n-1] == '/') --n;
    memcpy(url+n, "/models", sizeof("/models"));
    if (token != NULL) {
        int written = snprintf(header, sizeof(header), "Authorization: Bearer %s", token);
        if (written < 0 || (size_t)written >= sizeof(header)) return COG_ERROR_LIMIT;
    }
    return (standard ? cog_net_request_http_or_https : cog_net_request)(
        net, "GET", url, token != NULL ? header : NULL, NULL, 0, id);
}

static cog_result_t capacity_field(yyjson_val *object, const char *key, uint64_t *out)
{
    yyjson_val *v = yyjson_obj_get(object,key);
    if (!v || yyjson_is_null(v)) return COG_OK;
    if (!yyjson_is_uint(v) || !yyjson_get_uint(v)) return COG_ERROR_PROTOCOL;
    uint64_t n = yyjson_get_uint(v);
    if (!*out || n < *out) *out = n;
    return COG_OK;
}

static cog_result_t read_modalities(yyjson_val *architecture, bool output, uint32_t *flags)
{
    yyjson_val *list = yyjson_obj_get(architecture, output ? "output_modalities" : "input_modalities");
    if (!list || yyjson_is_null(list)) return COG_OK;
    if (!yyjson_is_arr(list)) return COG_ERROR_PROTOCOL;
    *flags |= output ? COG_MODEL_OUTPUT_KNOWN : COG_MODEL_INPUT_KNOWN;
    size_t index, count;
    yyjson_val *item;
    yyjson_arr_foreach(list, index, count, item) {
        const char *name = yyjson_get_str(item);
        size_t bytes = yyjson_get_len(item);
        if (!name || !bytes || memchr(name, 0, bytes)) return COG_ERROR_PROTOCOL;
        uint32_t bit = cog_model_modality_capability(name, bytes, output);
        if (*flags & bit) return COG_ERROR_PROTOCOL;
        *flags |= bit;
    }
    return COG_OK;
}

static cog_result_t decode(const char *data, size_t len, void *scratch, size_t capacity,
    cog_result_t (*visit)(void *, const char *), void *user,
    const char *selected, cog_model_catalog_limits_t *out, uint32_t *modalities)
{
    if (!data || !scratch) return COG_ERROR_NULL_PTR;
    yyjson_alc pool;
    if (!yyjson_alc_pool_init(&pool, scratch, capacity)) return COG_ERROR_LIMIT;
    yyjson_read_err error;
    yyjson_doc *doc = yyjson_read_opts((char *)data, len, 0, &pool, &error);
    if (!doc) return error.code == YYJSON_READ_ERROR_MEMORY_ALLOCATION ?
        COG_ERROR_LIMIT : COG_ERROR_PROTOCOL;
    yyjson_val *rows = yyjson_obj_get(yyjson_doc_get_root(doc), "data");
    cog_result_t rc = yyjson_is_arr(rows) ? COG_OK : COG_ERROR_PROTOCOL;
    size_t i, count;
    yyjson_val *row;
    yyjson_arr_foreach(rows, i, count, row) {
        yyjson_val *id = yyjson_obj_get(row, "id");
        const char *name = yyjson_get_str(id);
        if (!name || !*name) { rc = COG_ERROR_PROTOCOL; break; }
        for (size_t j = 0; j < yyjson_get_len(id); ++j)
            if ((unsigned char)name[j] < 32U || name[j] == 127) { rc = COG_ERROR_PROTOCOL; break; }
        if (rc != COG_OK) break;
    }
    bool found = false;
    uint32_t flags = 0U;
    cog_model_catalog_limits_t values = {0};
    yyjson_arr_foreach(rows, i, count, row) {
        if (rc != COG_OK) break;
        const char *id = yyjson_get_str(yyjson_obj_get(row,"id"));
        if (visit) rc=visit(user,id);
        else if (!strcmp(id,selected)) {
            if (found) { rc=COG_ERROR_PROTOCOL; break; }
            found=true;
            rc=capacity_field(row,"max_model_len",&values.context_tokens);
            if (rc==COG_OK) rc=capacity_field(row,"context_length",&values.context_tokens);
            if (rc==COG_OK) rc=capacity_field(row,"max_output_tokens",&values.output_tokens);
            yyjson_val *provider=yyjson_obj_get(row,"top_provider");
            if (rc==COG_OK && provider && !yyjson_is_null(provider)) {
                if (!yyjson_is_obj(provider)) rc=COG_ERROR_PROTOCOL;
                else rc=capacity_field(provider,"max_completion_tokens",&values.output_tokens);
            }
            if (rc == COG_OK && modalities) {
                yyjson_val *architecture = yyjson_obj_get(row, "architecture");
                if (architecture && !yyjson_is_null(architecture)) {
                    if (!yyjson_is_obj(architecture)) rc = COG_ERROR_PROTOCOL;
                    else rc = read_modalities(architecture, false, &flags);
                    if (rc == COG_OK) rc = read_modalities(architecture, true, &flags);
                }
            }
        }
    }
    if (rc==COG_OK && out) {
        if (found) {
            *out = values;
            if (modalities) *modalities = flags;
        }
        else rc=COG_ERROR_NOT_FOUND;
    }
    yyjson_doc_free(doc);
    return rc;
}


cog_result_t cog_model_catalog_decode(const char *data, size_t len, void *scratch,
    size_t capacity, cog_result_t (*visit)(void *, const char *), void *user)
{
    if (!visit) return COG_ERROR_NULL_PTR;
    return decode(data,len,scratch,capacity,visit,user,NULL,NULL,NULL);
}

cog_result_t cog_model_catalog_limits(const char *data, size_t len, void *scratch,
    size_t capacity, const char *service_id, cog_model_catalog_limits_t *out)
{
    if (!service_id || !out) return COG_ERROR_NULL_PTR;
    if (!*service_id) return COG_ERROR_INVALID_ARG;
    return decode(data,len,scratch,capacity,NULL,NULL,service_id,out,NULL);
}

cog_result_t cog_model_catalog_details(const char *data, size_t len, void *scratch,
    size_t capacity, const char *service_id, cog_model_catalog_limits_t *limits, uint32_t *modalities)
{
    if (!service_id || !limits || !modalities) return COG_ERROR_NULL_PTR;
    if (!*service_id) return COG_ERROR_INVALID_ARG;
    return decode(data,len,scratch,capacity,NULL,NULL,service_id,limits,modalities);
}
