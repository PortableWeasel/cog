/** @file video.h
 * @brief OpenRouter asynchronous text-to-video operations.
 *
 * Caller-owned HTTPS net context and immutable inputs. Each successful request
 * returns one Cog net ID. The caller services, acknowledges, and releases it.
 * Each POST can start a billed job. Persist submission intent first and never
 * repeat an ambiguous POST automatically. Poll and download are repeatable GETs.
 */
#ifndef COG_VIDEO_H
#define COG_VIDEO_H
#include <cog/net.h>
#ifdef __cplusplus
extern "C" {
#endif

/** The configured HTTPS API root (for example https://openrouter.ai/api/v1)
 * and optional resolved credential, borrowed only during request submission. */
typedef struct cog_video_endpoint {
    const char *base_url;
    const char *token;
} cog_video_endpoint_t;

typedef enum cog_video_status {
    COG_VIDEO_PENDING, COG_VIDEO_IN_PROGRESS, COG_VIDEO_COMPLETED,
    COG_VIDEO_FAILED, COG_VIDEO_CANCELLED, COG_VIDEO_EXPIRED
} cog_video_status_t;

#define COG_VIDEO_JOB_ID_BYTES 129U
#define COG_VIDEO_URL_BYTES 4096U

/** All returned strings are owned by this value. The single selected content
 * URL is available only on completion. No signed URLs or credentials retained. */
typedef struct cog_video_job {
    char id[COG_VIDEO_JOB_ID_BYTES];
    char content_url[COG_VIDEO_URL_BYTES];
    cog_video_status_t status;
} cog_video_job_t;

/** Submit an explicitly selected service model and UTF-8/NUL-free prompt using
 * POST /videos. Caller scratch holds bounded JSON encoding. NULL_PTR, INVALID_ARG
 * or LIMIT before network on malformed input, credential, or exhausted scratch. */
cog_result_t cog_video_submit(cog_net_ctx_t *net, const cog_video_endpoint_t *endpoint,
    const char *model, const char *prompt, size_t prompt_bytes, void *scratch, size_t capacity,
    cog_request_id_t *id);

/** GET the status for one previously accepted restricted-ASCII job ID from
 * the exact configured root; never submits another generation. */
cog_result_t cog_video_poll(cog_net_ctx_t *net, const cog_video_endpoint_t *endpoint,
    const char *job_id, cog_request_id_t *id);

/** Decode a complete successful submit or poll body. Verify exact job identity
 * when expected_id is supplied. A returned polling or unsigned content URL
 * must match the configured origin and this job's endpoint. Accept absolute or
 * origin-relative links. On success replace out; on any error leave unchanged.
 * Scratch is bounded parser storage. Unknown statuses return UNSUPPORTED and
 * mismatched identity, malformed or duplicated job fields, and untrusted links return PROTOCOL. */
cog_result_t cog_video_job_decode(const char *base_url, const char *expected_id,
    const char *json, size_t bytes, void *scratch, size_t capacity, cog_video_job_t *out);

/** Follow the completed job's same-origin unsigned content URL with bearer
 * authentication. Reject redirects and untrusted URLs. The caller streams
 * returned bytes to a size-bounded writer and validates before publication. */
cog_result_t cog_video_download(cog_net_ctx_t *net, const cog_video_endpoint_t *endpoint,
    const cog_video_job_t *job, cog_request_id_t *id);

#ifdef __cplusplus
}
#endif
#endif
