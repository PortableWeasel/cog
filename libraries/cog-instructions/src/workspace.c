#include "internal.h"
#include <cog/workspace_instructions.h>

static cog_result_t read_items(cog_instruction_source_reader_t *reader,
    cog_instruction_source_operation_t operation, const char *root, const char *path,
    const cog_instruction_source_item_t **items, size_t *count)
{
    cog_instruction_source_request_t request = {operation, root, path, false};
    cog_result_t rc = cog_instruction_source_begin(reader, &request);
    bool done = false;
    while (rc == COG_OK && !done)
        rc = cog_instruction_source_poll(reader, &done);
    if (rc == COG_OK) rc = cog_instruction_source_view(reader, items, count);
    return rc;
}

static cog_result_t discover(cog_instruction_source_reader_t *listing,
    cog_instruction_source_reader_t *content, const char *root, const char *directory,
    cog_instruction_kind_t kind, const cog_instruction_limits_t *limits, ci_arena *arena,
    cog_instruction_source_t *sources, size_t *used)
{
    if (directory == NULL) return COG_OK;
    const cog_instruction_source_item_t *items = NULL;
    size_t count = 0;
    cog_instruction_source_operation_t scan = kind == COG_INSTRUCTION_AGENT
        ? COG_INSTRUCTION_SOURCE_AGENT_SCAN : COG_INSTRUCTION_SOURCE_SKILL_SCAN;
    cog_result_t rc = read_items(listing, scan, root, directory, &items, &count);
    if (rc == COG_ERROR_NOT_FOUND) return COG_OK;
    if (rc != COG_OK) return rc;
    if (count > limits->max_sources - *used) return COG_ERROR_LIMIT;
    for (size_t i = 0; i < count; ++i) {
        const cog_instruction_source_item_t *file = NULL;
        size_t files = 0;
        rc = read_items(content, COG_INSTRUCTION_SOURCE_READ, root, items[i].path, &file, &files);
        if (rc != COG_OK) return rc;
        if (files != 1 || !file->content_loaded) return COG_ERROR_PROTOCOL;
        cog_instruction_source_t source = {.kind = kind, .root_id = root, .path = file->path,
            .scope = "", .text = file->text, .text_bytes = file->text_bytes};
        rc = ci_source_copy(arena, limits, &source, &sources[*used]);
        if (rc != COG_OK) return rc;
        ++*used;
    }
    return COG_OK;
}

cog_result_t cog_workspace_instruction_snapshot_new(cog_instruction_snapshot_t **out,
    const cog_workspace_instructions_t *workspace, const cog_instruction_limits_t *limits,
    const cog_instruction_selection_t *selection)
{
    if (out == NULL) return COG_ERROR_NULL_PTR;
    *out = NULL;
    if (workspace == NULL || selection == NULL || limits == NULL ||
        (workspace->base_count && workspace->base_sources == NULL)) return COG_ERROR_NULL_PTR;
    if (!ci_limits(limits)) return COG_ERROR_INVALID_ARG;
    size_t used = workspace->base_count;
    if (used > limits->max_sources) return COG_ERROR_LIMIT;
    ci_arena arena = {.data = malloc(limits->max_total_bytes), .capacity = limits->max_total_bytes};
    cog_instruction_source_t *sources = ci_array(limits->max_sources, sizeof(*sources));
    cog_instruction_source_reader_t *listing = NULL, *content = NULL;
    cog_instruction_catalog_t *catalog = NULL;
    cog_result_t rc = sources && arena.data ? COG_OK : COG_ERROR_NOMEM;
    if (rc == COG_OK && used) memcpy(sources, workspace->base_sources, used * sizeof(*sources));
    if (rc == COG_OK) rc = cog_instruction_source_reader_new(&listing, workspace->reader, NULL);
    if (rc == COG_OK && (workspace->agent_directory || workspace->skill_directory))
        rc = cog_instruction_source_reader_new(&content, workspace->reader, NULL);
    const char *root = selection->workspace_root_id;
    if (rc == COG_OK) rc = discover(listing, content, root, workspace->agent_directory,
        COG_INSTRUCTION_AGENT, limits, &arena, sources, &used);
    if (rc == COG_OK) rc = discover(listing, content, root, workspace->skill_directory,
        COG_INSTRUCTION_SKILL, limits, &arena, sources, &used);
    if (rc == COG_OK) rc = cog_instruction_catalog_new(&catalog, limits,
        workspace->catalog_generation, sources, used, NULL);
    size_t count = 0;
    const cog_instruction_source_item_t *items = NULL;
    if (rc == COG_OK) rc = read_items(listing, COG_INSTRUCTION_SOURCE_SCOPE, root,
        selection->scope, &items, &count);
    if (rc == COG_OK && count > limits->max_sources - used) rc = COG_ERROR_LIMIT;
    for (size_t i = 0; rc == COG_OK && i < count; ++i) {
        const char *slash = strrchr(items[i].path, '/');
        const char *scope = ci_copy(&arena, items[i].path, slash ? (size_t)(slash - items[i].path) : 0);
        if (!scope) { rc = COG_ERROR_LIMIT; break; }
        sources[used+i] = (cog_instruction_source_t){.kind = COG_INSTRUCTION_AGENTS, .root_id = root,
            .path = items[i].path, .scope = scope, .text = items[i].text, .text_bytes = items[i].text_bytes};
    }
    if (rc == COG_OK)
        rc = cog_instruction_snapshot_new(out, catalog, limits, selection, sources + used, count, NULL);
    cog_instruction_catalog_free(catalog);
    cog_result_t file_close = cog_instruction_source_reader_free(content);
    cog_result_t list_close = cog_instruction_source_reader_free(listing);
    if (rc == COG_OK) rc = file_close == COG_OK ? list_close : file_close;
    if (rc != COG_OK) { cog_instruction_snapshot_free(*out); *out = NULL; }
    free(sources);
    free(arena.data);
    return rc;
}
