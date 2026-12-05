#ifndef COG_CLI_PROCESS_LIMIT_H
#define COG_CLI_PROCESS_LIMIT_H
#include <cog/result.h>
#include <stdint.h>
#include <stdlib.h>

/* Operator-set HTTP body ceiling for this process. An unset variable is
   unbounded. A malformed value must never silently disable the ceiling. */
static inline cog_result_t cli_process_request_body_limit(size_t *limit)
{
    if (!limit) return COG_ERROR_NULL_PTR;
    const char *value = getenv("COG_MAX_REQUEST_BYTES");
    if (!value) { *limit = 0; return COG_OK; }
    size_t result = 0;
    for (const char *p = value; *p; ++p) {
        if (*p < '0' || *p > '9') return COG_ERROR_INVALID_ARG;
        unsigned digit = (unsigned)(*p - '0');
        if (result > (SIZE_MAX - digit) / 10U) return COG_ERROR_LIMIT;
        result = result * 10U + digit;
    }
    if (!result) return COG_ERROR_INVALID_ARG;
    *limit = result;
    return COG_OK;
}
#endif
