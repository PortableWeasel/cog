#ifndef COG_CLI_CAPACITY_H
#define COG_CLI_CAPACITY_H
#include <stddef.h>

#define CLI_NODES 1024U
#define CLI_ARGUMENT_BYTES 65536U

/* Caller validates the context byte reservation before sizing these arenas. */
static inline size_t cli_provider_request_bytes(size_t context_bytes)
{
    return context_bytes * 4U;
}

static inline size_t cli_transport_request_bytes(size_t context_bytes)
{
    return context_bytes * 8U;
}
#endif
