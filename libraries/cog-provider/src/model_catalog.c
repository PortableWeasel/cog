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

cog_result_t cog_model_catalog_decode(const char *data, size_t len, void *scratch,
    size_t capacity, cog_result_t (*visit)(void *, const char *), void *user)
{
    if (!data || !scratch || !visit) return COG_ERROR_NULL_PTR;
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
    yyjson_arr_foreach(rows, i, count, row) {
        if (rc != COG_OK) break;
        rc = visit(user, yyjson_get_str(yyjson_obj_get(row, "id")));
    }
    yyjson_doc_free(doc);
    return rc;
}
