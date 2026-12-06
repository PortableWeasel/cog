/** @file video.c @brief Bounded OpenRouter video job wire operations. */
#include "openrouter_internal.h"
#include <cog/video.h>
#include <stdio.h>
#include <string.h>

static bool valid_id(const char *id)
{
    if (!id || !*id) return false;
    size_t n = strspn(id, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-");
    return n < COG_VIDEO_JOB_ID_BYTES && !id[n];
}

static cog_result_t job_url(const char *base, const char *id, char url[COG_VIDEO_URL_BYTES])
{
    if (!base) return COG_ERROR_NULL_PTR;
    if (!or_valid_base_url(base, false) || (id && !valid_id(id))) return COG_ERROR_INVALID_ARG;
    size_t n = strlen(base);
    if (n >= COG_VIDEO_URL_BYTES) return COG_ERROR_LIMIT;
    if (base[n-1] == '/') --n;
    int count = snprintf(url, COG_VIDEO_URL_BYTES, "%.*s/videos%s%s", (int)n, base, id ? "/" : "", id ? id : "");
    return count < 0 || (size_t)count >= COG_VIDEO_URL_BYTES ? COG_ERROR_LIMIT : COG_OK;
}

/* Only accept the exact path for this job at this API root. With an
 * origin-relative link, retain the known HTTPS scheme and authority. */
static bool link_matches(const char *url, const char *expected)
{
    const char *path = strchr(expected + sizeof("https://") - 1U, '/');
    return !strcmp(expected, url) || (path && !strcmp(path, url));
}

static cog_result_t content_url(const char *base, const char *id, const char *link,
                                char absolute[COG_VIDEO_URL_BYTES])
{
    char poll_url[COG_VIDEO_URL_BYTES];
    cog_result_t rc = job_url(base, id, poll_url);
    if (rc != COG_OK) return rc;
    int n = snprintf(absolute, COG_VIDEO_URL_BYTES, "%s/content?index=0", poll_url);
    if (n < 0 || (size_t)n >= COG_VIDEO_URL_BYTES) return COG_ERROR_LIMIT;
    if (link_matches(link, absolute)) return COG_OK;
    absolute[(size_t)n - (sizeof("?index=0") - 1U)] = 0;
    return link_matches(link, absolute) ? COG_OK : COG_ERROR_PROTOCOL;
}

static cog_result_t request(cog_net_ctx_t *net, const cog_video_endpoint_t *endpoint,
                            const char *method, const char *url, const char *body, size_t length,
                            cog_request_id_t *id)
{
    char headers[8192] = "Content-Type: application/json";
    if (endpoint->token) {
        const char *token = endpoint->token;
        if (!*token) return COG_ERROR_DENIED;
        for (const unsigned char *p = (const unsigned char *)token; *p; ++p)
            if (*p <= 32U || *p >= 127U) return COG_ERROR_INVALID_ARG;
        int n = snprintf(headers, sizeof(headers), "Content-Type: application/json\nAuthorization: Bearer %s", token);
        if (n < 0 || (size_t)n >= sizeof(headers)) return COG_ERROR_LIMIT;
    }
    return cog_net_request(net, method, url, headers, body, length, id);
}

cog_result_t cog_video_submit(cog_net_ctx_t *net, const cog_video_endpoint_t *ep,
    const char *model, const char *prompt, size_t prompt_bytes, void *scratch, size_t capacity,
    cog_request_id_t *id)
{
    if (!net || !ep || !model || !prompt || !scratch || !id) return COG_ERROR_NULL_PTR;
    cog_message_t m = {.role=COG_MESSAGE_ROLE_USER,.content=prompt,.content_len=prompt_bytes,.name=model};
    if (!*model || !prompt_bytes || cog_message_validate(&m) != COG_OK) return COG_ERROR_INVALID_ARG;
    char url[COG_VIDEO_URL_BYTES];
    cog_result_t rc = job_url(ep->base_url, NULL, url);
    if (rc != COG_OK) return rc;
    yyjson_alc pool;
    if (!yyjson_alc_pool_init(&pool, scratch, capacity)) return COG_ERROR_LIMIT;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(&pool);
    if (!doc) return COG_ERROR_LIMIT;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    rc = COG_ERROR_LIMIT;
    if (root && yyjson_mut_obj_add_str(doc, root, "model", model) &&
        yyjson_mut_obj_add_strn(doc, root, "prompt", prompt, prompt_bytes)) {
        size_t bytes;
        char *body = yyjson_mut_write_opts(doc, 0, &pool, &bytes, NULL);
        if (body) {
            rc = request(net, ep, "POST", url, body, bytes, id);
            pool.free(pool.ctx, body);
        }
    }
    yyjson_mut_doc_free(doc);
    return rc;
}

cog_result_t cog_video_poll(cog_net_ctx_t *net, const cog_video_endpoint_t *ep,
    const char *job_id, cog_request_id_t *id)
{
    if (!net || !ep || !job_id || !id) return COG_ERROR_NULL_PTR;
    char url[COG_VIDEO_URL_BYTES];
    cog_result_t rc = job_url(ep->base_url, job_id, url);
    return rc == COG_OK ? request(net, ep, "GET", url, NULL, 0U, id) : rc;
}

static const char *cstring(yyjson_val *v)
{
    const char *s = yyjson_get_str(v);
    return s && yyjson_get_len(v) == strlen(s) ? s : NULL;
}

static cog_result_t parse_job(const char *base_url, const char *expected_id, yyjson_val *root, cog_video_job_t *out)
{
    if (!yyjson_is_obj(root)) return COG_ERROR_PROTOCOL;
    yyjson_val *identifier = NULL, *state = NULL, *poll = NULL, *urls = NULL, *key, *value;
    size_t i, count;
    yyjson_obj_foreach(root, i, count, key, value) {
        yyjson_val **field = NULL;
        if (yyjson_equals_str(key, "id")) field = &identifier;
        else if (yyjson_equals_str(key, "status")) field = &state;
        else if (yyjson_equals_str(key, "polling_url")) field = &poll;
        else if (yyjson_equals_str(key, "unsigned_urls")) field = &urls;
        if (field) {
            if (*field) return COG_ERROR_PROTOCOL;
            *field = value;
        }
    }
    const char *id = cstring(identifier);
    if (!valid_id(id) || (expected_id && strcmp(id, expected_id)) || !cstring(state)) return COG_ERROR_PROTOCOL;
    static const char *const statuses[] = {"pending","in_progress","completed","failed","cancelled","expired"};
    size_t status = 0;
    while (status < sizeof(statuses)/sizeof(statuses[0]) && !yyjson_equals_str(state, statuses[status])) ++status;
    if (status == sizeof(statuses)/sizeof(statuses[0])) return COG_ERROR_UNSUPPORTED;
    char expected[COG_VIDEO_URL_BYTES];
    cog_result_t rc = job_url(base_url, id, expected);
    if (rc != COG_OK) return rc;
    if ((!expected_id || poll) && (!cstring(poll) || !link_matches(cstring(poll), expected))) return COG_ERROR_PROTOCOL;
    cog_video_job_t job = {.status=(cog_video_status_t)status};
    memcpy(job.id, id, strlen(id) + 1U);
    if (job.status == COG_VIDEO_COMPLETED) {
        const char *link = cstring(yyjson_arr_get_first(urls));
        if (yyjson_arr_size(urls) != 1U || !link) return COG_ERROR_PROTOCOL;
        rc = content_url(base_url, id, link, job.content_url);
        if (rc != COG_OK) return rc;
    }
    *out = job;
    return COG_OK;
}

cog_result_t cog_video_job_decode(const char *base_url, const char *expected_id,
    const char *json, size_t bytes, void *scratch, size_t capacity, cog_video_job_t *out)
{
    if (!base_url || !json || !scratch || !out) return COG_ERROR_NULL_PTR;
    yyjson_alc pool;
    if (!yyjson_alc_pool_init(&pool, scratch, capacity)) return COG_ERROR_LIMIT;
    yyjson_read_err err;
    yyjson_doc *doc = yyjson_read_opts((char *)(void *)json, bytes, 0, &pool, &err);
    if (!doc) return err.code == YYJSON_READ_ERROR_MEMORY_ALLOCATION ? COG_ERROR_LIMIT : COG_ERROR_PROTOCOL;
    cog_result_t rc = parse_job(base_url, expected_id, yyjson_doc_get_root(doc), out);
    yyjson_doc_free(doc);
    return rc;
}

cog_result_t cog_video_download(cog_net_ctx_t *net, const cog_video_endpoint_t *ep,
    const cog_video_job_t *job, cog_request_id_t *id)
{
    if (!net || !ep || !job || !id) return COG_ERROR_NULL_PTR;
    if (job->status != COG_VIDEO_COMPLETED) return COG_ERROR_INVALID_STATE;
    if (!memchr(job->id, 0, sizeof(job->id)) || !memchr(job->content_url, 0, sizeof(job->content_url)))
        return COG_ERROR_INVALID_ARG;
    char url[COG_VIDEO_URL_BYTES];
    cog_result_t rc = content_url(ep->base_url, job->id, job->content_url, url);
    return rc == COG_OK ? request(net, ep, "GET", url, NULL, 0U, id) : rc;
}
