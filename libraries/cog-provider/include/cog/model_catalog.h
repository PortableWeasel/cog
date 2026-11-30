/** @file model_catalog.h
 * @brief Read-only model discovery for configured provider contracts.
 */
#ifndef COG_MODEL_CATALOG_H
#define COG_MODEL_CATALOG_H
#include <cog/net.h>
#ifdef __cplusplus
extern "C" {
#endif
/** @brief Submit GET /models for OpenRouter (HTTPS) or OpenAI Chat Completions
 * (HTTP/S). Unknown contracts return UNSUPPORTED before submitting a request.
 * The committed base URL and optional bearer token are borrowed during
 * submission. Pass NULL for an unauthenticated endpoint.
 * The caller owns net, drives the request and releases its ID.
 */
cog_result_t cog_model_catalog_request(cog_net_ctx_t *net, const char *contract,
    const char *base_url, const char *token, cog_request_id_t *id);
/** @brief Validate a complete data[].id response before visiting any IDs.
 * Each NUL-terminated ID is borrowed for one callback. Visitor errors stop
 * iteration. Caller supplies parser scratch (LIMIT on exhaustion).
 */
cog_result_t cog_model_catalog_decode(const char *data, size_t len,
    void *scratch, size_t capacity, cog_result_t (*visit)(void *, const char *), void *user);
#ifdef __cplusplus
}
#endif
#endif
