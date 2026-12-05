#ifndef COG_TURN_DIAGNOSTIC_INTERNAL_H
#define COG_TURN_DIAGNOSTIC_INTERNAL_H
#include <cog/turn_diagnostic.h>
#define COG_DIAGNOSTIC_BYTES 512U
cog_result_t cog_turn_diagnostic_encode(const cog_turn_diagnostic_t *d, char out[COG_DIAGNOSTIC_BYTES]);
#endif
