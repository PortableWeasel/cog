/** @file model_capabilities.h
 * @brief Directional capabilities of one exact model offering.
 */
#ifndef COG_MODEL_CAPABILITIES_H
#define COG_MODEL_CAPABILITIES_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/** Bits describe the model. Each provider operation independently checks its codec. */
typedef enum cog_model_capability {
    COG_MODEL_CAPABILITY_STREAMING = 0x01u,
    COG_MODEL_CAPABILITY_TOOLS = 0x02u,
    COG_MODEL_CAPABILITY_VISION = 0x04u,
    COG_MODEL_CAPABILITY_IMAGE_INPUT = COG_MODEL_CAPABILITY_VISION,
    COG_MODEL_CAPABILITY_AUDIO_INPUT = 0x08u,
    COG_MODEL_CAPABILITY_VIDEO_INPUT = 0x10u,
    COG_MODEL_CAPABILITY_IMAGE_OUTPUT = 0x20u,
    COG_MODEL_CAPABILITY_AUDIO_OUTPUT = 0x40u,
    COG_MODEL_CAPABILITY_VIDEO_OUTPUT = 0x80u,
    COG_MODEL_CAPABILITY_TEXT_INPUT = 0x100u,
    COG_MODEL_CAPABILITY_TEXT_OUTPUT = 0x200u,
    COG_MODEL_INPUT_KNOWN = 0x400u, /**< A complete input list was supplied. */
    COG_MODEL_OUTPUT_KNOWN = 0x800u /**< A complete output list was supplied. */
} cog_model_capability_t;

/** All six binary media flags, excluding text, tools and declaration state. */
#define COG_MODEL_MEDIA_CAPABILITIES (COG_MODEL_CAPABILITY_IMAGE_INPUT | COG_MODEL_CAPABILITY_AUDIO_INPUT | \
    COG_MODEL_CAPABILITY_VIDEO_INPUT | COG_MODEL_CAPABILITY_IMAGE_OUTPUT | \
    COG_MODEL_CAPABILITY_AUDIO_OUTPUT | COG_MODEL_CAPABILITY_VIDEO_OUTPUT)
#define COG_MODEL_MODALITY_FLAGS (COG_MODEL_MEDIA_CAPABILITIES | COG_MODEL_CAPABILITY_TEXT_INPUT | \
    COG_MODEL_CAPABILITY_TEXT_OUTPUT | COG_MODEL_INPUT_KNOWN | COG_MODEL_OUTPUT_KNOWN)

/** Map a borrowed length-delimited service name (text/image/audio/video) to its
 * directional bit. Returns zero for NULL, empty or unrecognized names. */
uint32_t cog_model_modality_capability(const char *name, size_t bytes, bool output);

#ifdef __cplusplus
}
#endif
#endif
