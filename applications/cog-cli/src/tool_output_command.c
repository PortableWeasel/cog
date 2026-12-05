/** @file tool_output_command.c @brief Read byte ranges of retained tool output. */
#include "tool_output_command.h"
#include <cog/session_store.h>
#include <stdio.h>
#include <string.h>

static bool decimal(const char **p, uint64_t *out)
{
    const char *start = *p;
    uint64_t number = 0;
    while (**p >= '0' && **p <= '9') {
        unsigned digit = (unsigned)(**p - '0');
        if (number > (UINT64_MAX - digit)/10U) return false;
        number = number*10U + digit;
        ++*p;
    }
    *out = number;
    return *p != start;
}

int cog_cli_tool_output_command(int argc, char **argv)
{
    uint64_t node = 0, ordinal = 0, offset = 0, limit = COG_STORE_TOOL_OUTPUT_BYTES;
    const char *ref = argc >= 3 ? argv[2] : "";
    bool valid = argc >= 3 && argc <= 5 && !strncmp(ref, "tool-", 5);
    if (valid) {
        ref += 5;
        valid = decimal(&ref, &node) && node && *ref++ == '-' &&
            decimal(&ref, &ordinal) && !*ref && ordinal <= SIZE_MAX;
    }
    if (valid && argc > 3) {
        const char *value = argv[3];
        valid = decimal(&value, &offset) && !*value && offset <= SIZE_MAX;
    }
    if (valid && argc > 4) {
        const char *value = argv[4];
        valid = decimal(&value, &limit) && !*value;
    }
    if (!valid) {
        fputs("Usage: cog tool-output STORE SESSION tool-NODE-ORDINAL [OFFSET [LENGTH]]\n", stderr);
        return 2;
    }
    cog_store_t *store = NULL;
    cog_result_t rc = cog_store_new(&store, &(cog_store_config_t){.base_dir=argv[0], .max_record_bytes=1024U});
    unsigned char page[16384];
    while (rc == COG_OK) {
        size_t written, total;
        size_t size = limit < sizeof(page) ? (size_t)limit : sizeof(page);
        rc = cog_store_tool_output_read(store, argv[1], node, (size_t)ordinal, (size_t)offset,
            page, size, &written, &total);
        if (rc != COG_OK) break;
        if (fwrite(page, 1, written, stdout) != written) { rc = COG_ERROR_IO; break; }
        limit -= written; offset += written;
        if (!limit || offset == total) break;
    }
    cog_store_free(store);
    if (rc == COG_OK && fflush(stdout)) rc = COG_ERROR_IO;
    if (rc != COG_OK) fprintf(stderr, "Retained tool output unavailable (Cog status %d).\n", (int)rc);
    return rc == COG_OK ? 0 : 1;
}
