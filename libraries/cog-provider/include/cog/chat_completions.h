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
/** @brief Reads canonical messages for each request; the caller owns history.
 * Uses the exact HTTP(S) endpoint and optional resolved bearer credential. Emits
 * text, structured tool calls, usage and FINISH. Locally preflights opaque
 * continuation compatibility before send. No previous-response IDs or
 * adapter-owned conversation state. Single choice, text and function tools.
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
