#include <cog/model_capabilities.h>
#include <string.h>

uint32_t cog_model_modality_capability(const char *name, size_t bytes, bool output)
{
    static const struct modality {
        const char *name;
        uint32_t input, output;
    } types[] = {
        {"text", COG_MODEL_CAPABILITY_TEXT_INPUT, COG_MODEL_CAPABILITY_TEXT_OUTPUT},
        {"image", COG_MODEL_CAPABILITY_IMAGE_INPUT, COG_MODEL_CAPABILITY_IMAGE_OUTPUT},
        {"audio", COG_MODEL_CAPABILITY_AUDIO_INPUT, COG_MODEL_CAPABILITY_AUDIO_OUTPUT},
        {"video", COG_MODEL_CAPABILITY_VIDEO_INPUT, COG_MODEL_CAPABILITY_VIDEO_OUTPUT}
    };
    if (!name) return 0U;
    for (size_t i = 0; i < sizeof(types)/sizeof(types[0]); ++i)
        if (strlen(types[i].name) == bytes && !memcmp(name, types[i].name, bytes))
            return output ? types[i].output : types[i].input;
    return 0U;
}
