/** @file model_catalog.h
 * @brief Read-only model discovery for configured provider contracts.
 */
#ifndef COG_MODEL_CATALOG_H
#define COG_MODEL_CATALOG_H
#include <cog/net.h>
#include <cog/model_capabilities.h>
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
/** @brief Numeric capacities advertised for one exact service model.
 * Zero means the endpoint omitted the corresponding capacity. The total
 * token window is independent of a distinct generation ceiling. */
typedef struct cog_model_catalog_limits {
    uint64_t context_tokens, output_tokens;
} cog_model_catalog_limits_t;

/** @brief Read the exact service_id from a GET /models response using caller scratch.
 * Recognizes vLLM max_model_len, context_length and explicit output limits.
 * NOT_FOUND denotes an absent ID, PROTOCOL a malformed or duplicate selected
 * entry, LIMIT insufficient parser space. Output is unchanged on failure. */
cog_result_t cog_model_catalog_limits(const char *data, size_t len, void *scratch,
    size_t capacity, const char *service_id, cog_model_catalog_limits_t *out);
/** @brief Read exact-model limits and directional capability flags together.
 * Reads architecture.input_modalities and architecture.output_modalities. Missing
 * or null lists leave that direction unknown. Empty lists declare no supported
 * modality. New service modality names are ignored. Malformed arrays and
 * duplicate exact model rows return PROTOCOL. Both outputs change only on
 * success; parser memory and error codes match cog_model_catalog_limits().
 */
cog_result_t cog_model_catalog_details(const char *data, size_t len, void *scratch,
    size_t capacity, const char *service_id, cog_model_catalog_limits_t *limits,
    uint32_t *modality_flags);
#ifdef __cplusplus
}
#endif
#endif
