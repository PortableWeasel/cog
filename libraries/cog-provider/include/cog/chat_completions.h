/** @file chat_completions.h
 * @brief Stateless OpenAI-compatible Chat Completions wire adapter.
 */
#ifndef COG_CHAT_COMPLETIONS_H
#define COG_CHAT_COMPLETIONS_H
#include <cog/net.h>
#include <cog/provider_prompt.h>
#include <cog/provider_vtable.h>
#ifdef __cplusplus
extern "C" {
#endif
/** @brief Explicit net context, bounded codec pools and polling limits. */
typedef struct cog_chat_completions_config {
    cog_net_ctx_t *net; /**< Borrowed until disconnect. */
    cog_provider_limits_t limits; /**< Nonzero codec and turn bounds. */
    uint32_t service_quantum; /**< Events per poll; zero selects 16. */
    bool parallel_tool_calls_set; /**< Emit parallel_tool_calls on requests with tools. */
    bool parallel_tool_calls; /**< Effective model offering setting when present. */
    bool allow_unauthenticated; /**< Explicitly allow a NULL endpoint credential. */
} cog_chat_completions_config_t;
/** @brief Source of the input count used for admission. */
typedef enum cog_chat_count_method {
    COG_CHAT_COUNT_WIRE_ESTIMATE, /**< Conservative byte/framing estimate, not billed usage. */
    COG_CHAT_COUNT_MODEL_TOKENIZER /**< Host-supplied matching tokenizer and chat template. */
} cog_chat_count_method_t;

/** @brief Local, deterministic, side-effect-free count of the model input.
 * Receives the selected model ID and complete adapter-rendered HTTP JSON entity
 * before output clamping. Apply the model's actual chat template to messages
 * and tools, including generation prompt and continuation. Exclude HTTP control
 * fields such as max_tokens. All inputs are borrowed for this call only.
 * Preflight and send may call repeatedly. Return UNSUPPORTED when this exact
 * model/template is unavailable to use the wire estimate. Other errors abort
 * admission. Never initiate network I/O or reenter the provider.
 */
typedef cog_result_t (*cog_chat_token_counter_t)(void *context, const char *model_id,
    const char *json, size_t bytes, uint64_t *input_tokens);

/** @brief Admission and later usage of one transport-accepted chat request. */
typedef struct cog_chat_request_budget {
    cog_chat_count_method_t method;
    uint64_t input_tokens; /**< Pre-send count, interpreted according to method. */
    uint32_t context_window; /**< Zero if unknown. */
    uint32_t requested_output, allowed_output;
    size_t body_bytes; /**< Exact serialized request size, excluding NUL/headers. */
    bool reported_input_known; /**< Provider separately supplied token usage. */
    uint64_t reported_input_tokens;
} cog_chat_request_budget_t;

/** @brief Set an optional local model counter on an idle instance of either
 * built-in Chat Completions adapter. NULL restores the default wire estimate.
 * Borrowed context must live until replacement or disconnect. Returns
 * UNSUPPORTED for other adapters; INVALID_STATE while a turn is active.
 */
cog_result_t cog_chat_completions_set_counter(cog_provider_t *provider,
    cog_chat_token_counter_t counter, void *context);

/** @brief Set a separate serialized HTTP entity ceiling on an idle built-in
 * chat adapter. The limit excludes the local NUL, URL and headers. Zero clears
 * this additional ceiling. Existing codec and transport bounds still apply.
 */
cog_result_t cog_chat_completions_set_body_limit(cog_provider_t *provider, size_t bytes);

/** @brief Pure COMPLETE preflight with a forecast of the final wire budget.
 * Uses the identical encoder and local counter as send. No transport effects.
 * An unavailable or invalid request leaves out unchanged.
 */
cog_result_t cog_chat_completions_request_budget(cog_provider_t *provider,
    const cog_provider_request_t *request, cog_chat_request_budget_t *out);

/** @brief Read the last transport-accepted request from either built-in adapter.
 * Later preflight and refused sends leave this record intact. Reported usage
 * is available once decoded, independently of prediction. NOT_FOUND before
 * first send and UNSUPPORTED on other adapters leave out unchanged.
 */
cog_result_t cog_chat_completions_last_budget(const cog_provider_t *provider,
    cog_chat_request_budget_t *out);

/** @brief Reads canonical messages for each request; the caller owns history.
 * Uses the exact HTTP(S) endpoint and optional resolved bearer credential. Emits
 * text, structured tool calls, usage and FINISH. Locally preflights opaque
 * continuation compatibility before send. No previous-response IDs or
 * adapter-owned conversation state. Single choice, text replies and function tools.
 * User input additionally accepts ordered text, image_url (PNG/JPEG/WebP)
 * and input_audio (WAV/MP3) parts when allowed by the selected model.
 * Canonical SYSTEM instructions render as developer messages. Streamed
 * reasoning or reasoning_content extension strings are retained as bounded
 * protocol-specific continuation bytes; ordinary history remains portable.
 */
extern const cog_provider_vtable_t cog_chat_completions_provider_vtable;
/** @brief Encode one compiled function tool declaration for Chat Completions.
 * @param tool Descriptor with a name and a trusted JSON parameter schema.
 * @param output Caller-owned buffer, including space for a trailing NUL.
 * @param capacity Output capacity in bytes.
 * @param written On success, declaration length excluding the trailing NUL.
 * @return COG_ERROR_LIMIT if the declaration does not fit. Discard output on error.
 */
cog_result_t cog_chat_completions_render_tool(const cog_tool_t *tool,
    char *output, size_t capacity, size_t *written);
/** @brief Pure system instruction and function tool rendering for this adapter. */
extern const cog_provider_prompt_template_t cog_chat_completions_prompt_template;
#ifdef __cplusplus
}
#endif
#endif
