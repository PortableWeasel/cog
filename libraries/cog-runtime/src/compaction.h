/** @file compaction.h @brief Runtime request projection and async summary generation. */
#ifndef COG_RUNTIME_COMPACTION_H
#define COG_RUNTIME_COMPACTION_H
#include <cog/session_summary.h>
#include <cog/provider.h>
typedef struct cli_compaction {
    cog_session_summary_t used, pending;
    const cog_session_node_t *nodes[1024]; /* Selected root-to-tip projection. */
    char text[COG_SUMMARY_TEXT_BYTES + 1U];
    size_t length;
    uint64_t sequence;
    bool active, retried, force, reset;
} cli_compaction_t;
#endif
