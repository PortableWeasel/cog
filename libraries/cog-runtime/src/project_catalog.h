#ifndef COG_PROJECT_CATALOG_H
#define COG_PROJECT_CATALOG_H

#include "project_internal.h"

typedef struct project_catalog {
    cog_project_history_entry_t *rows;
    size_t count;
    size_t capacity;
    bool published;
} project_catalog_t;

cog_result_t project_catalog_read(cog_project_t *project, project_catalog_t *catalog);
cog_result_t project_catalog_write(cog_project_t *project, const project_catalog_t *catalog);
cog_result_t project_catalog_reserve(project_catalog_t *catalog, size_t count);
int project_history_compare(const void *left, const void *right);

#endif
