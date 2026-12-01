#include "project_catalog.h"
#include "project_binding.h"
#include "runtime_prefix.h"
#include "yyjson.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CATALOG_ROWS 4096U
#define CATALOG_BYTES (32U * 1024U * 1024U)

int project_history_compare(const void *left, const void *right)
{
    const cog_project_history_entry_t *a = left, *b = right;
    return strcmp(a->session.session_id, b->session.session_id);
}

cog_result_t project_catalog_reserve(project_catalog_t *catalog, size_t count)
{
    if (count <= catalog->capacity) return COG_OK;
    if (count > CATALOG_ROWS) return COG_ERROR_LIMIT;
    size_t capacity = catalog->capacity ? catalog->capacity * 2U : 4U;
    if (capacity < count) capacity = count;
    if (capacity > CATALOG_ROWS) capacity = CATALOG_ROWS;
    void *rows = realloc(catalog->rows, capacity * sizeof(*catalog->rows));
    if (!rows) return COG_ERROR_NOMEM;
    catalog->rows = rows;
    catalog->capacity = capacity;
    return COG_OK;
}

static bool read_text(yyjson_val *obj, const char *key, char *dest, size_t capacity)
{
    yyjson_val *value = yyjson_obj_get(obj, key);
    const char *str = yyjson_get_str(value);
    size_t n = yyjson_get_len(value);
    if (!str || !n || n >= capacity || memchr(str, 0, n)) return false;
    memcpy(dest, str, n + 1U);
    return true;
}

static cog_result_t decode_entry(cog_project_t *project, yyjson_val *obj,
                                 cog_project_history_entry_t *row)
{
    cog_project_session_t *s = &row->session;
    yyjson_val *generation = yyjson_obj_get(obj, "generation");
    yyjson_val *available = yyjson_obj_get(obj, "available");
    yyjson_val *device = yyjson_obj_get(obj, "cwd_device");
    yyjson_val *inode = yyjson_obj_get(obj, "cwd_inode");
    if (yyjson_obj_size(obj) != 8U || !yyjson_is_uint(device) || !yyjson_is_uint(inode) ||
        !read_text(obj, "session", s->session_id, COG_PROJECT_SESSION_ID_MAX + 1U) ||
        !project_valid_id(s->session_id, COG_PROJECT_SESSION_ID_MAX + 1U) ||
        !read_text(obj, "folder", s->folder_id, sizeof(s->folder_id)) ||
        !project_valid_id(s->folder_id, sizeof(s->folder_id)) ||
        !read_text(obj, "label", s->folder_name, sizeof(s->folder_name)) ||
        !read_text(obj, "cwd", s->cwd, sizeof(s->cwd)) || s->cwd[0] != '/' ||
        !yyjson_is_uint(generation) || yyjson_get_uint(generation) == 0U ||
        !yyjson_is_bool(available)) return COG_ERROR_PROTOCOL;
    s->cwd_device = yyjson_get_uint(device);
    s->cwd_inode = yyjson_get_uint(inode);
    strcpy(s->workspace_id, project->id);
    int n = snprintf(s->store, sizeof(s->store), "%s/sessions/%s/store", project->path, s->session_id);
    if (n < 0 || (size_t)n >= sizeof(s->store)) return COG_ERROR_OVERFLOW;
    row->generation = yyjson_get_uint(generation);
    row->state = yyjson_get_bool(available) ? COG_PROJECT_HISTORY_CURRENT : COG_PROJECT_HISTORY_UNAVAILABLE;
    return COG_OK;
}

static cog_result_t decode(cog_project_t *project, yyjson_val *root, project_catalog_t *catalog)
{
    char id[COG_PROJECT_ID_CAP];
    yyjson_val *version = yyjson_obj_get(root, "version");
    yyjson_val *rows = yyjson_obj_get(root, "entries");
    if (yyjson_obj_size(root) != 3U || !yyjson_is_uint(version) ||
        !read_text(root, "workspace", id, sizeof(id)) || strcmp(id, project->id) ||
        !yyjson_is_arr(rows)) return COG_ERROR_PROTOCOL;
    if (yyjson_get_uint(version) != 1U) return COG_ERROR_UNSUPPORTED;
    size_t count = yyjson_arr_size(rows);
    cog_result_t rc = project_catalog_reserve(catalog, count);
    if (rc != COG_OK) return rc;
    size_t i, n;
    yyjson_val *value;
    yyjson_arr_foreach(rows, i, n, value) {
        cog_project_history_entry_t *row = &catalog->rows[i];
        *row = (cog_project_history_entry_t){0};
        rc = decode_entry(project, value, row);
        if (rc != COG_OK) return rc;
        if (i && project_history_compare(row - 1, row) >= 0) return COG_ERROR_PROTOCOL;
    }
    catalog->count = count;
    catalog->published = true;
    return COG_OK;
}

cog_result_t project_catalog_read(cog_project_t *project, project_catalog_t *catalog)
{
    int dir = -1;
    cog_result_t rc = project_child_dir(project->dir, "history", false, &dir);
    if (rc == COG_ERROR_NOT_FOUND) return COG_OK;
    if (rc != COG_OK) return rc;
    char *bytes = NULL;
    size_t length = 0;
    rc = project_read_file(dir, "index.json", CATALOG_BYTES, &bytes, &length);
    close(dir);
    if (rc == COG_ERROR_NOT_FOUND) return COG_OK;
    if (rc != COG_OK) return rc;
    yyjson_read_err error;
    yyjson_doc *doc = yyjson_read_opts(bytes, length, YYJSON_READ_NOFLAG, NULL, &error);
    if (doc) rc = decode(project, yyjson_doc_get_root(doc), catalog);
    else rc = error.code == YYJSON_READ_ERROR_MEMORY_ALLOCATION ? COG_ERROR_NOMEM : COG_ERROR_PROTOCOL;
    yyjson_doc_free(doc);
    free(bytes);
    return rc;
}

static bool encode(yyjson_mut_doc *doc, cog_project_t *project, const project_catalog_t *catalog)
{
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    if (!root || !yyjson_mut_obj_add_uint(doc, root, "version", 1U) ||
        !yyjson_mut_obj_add_str(doc, root, "workspace", project->id)) return false;
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_val *entries = yyjson_mut_obj_add_arr(doc, root, "entries");
    if (!entries) return false;
    for (size_t i = 0U; i < catalog->count; ++i) {
        const cog_project_history_entry_t *row = &catalog->rows[i];
        const cog_project_session_t *s = &row->session;
        yyjson_mut_val *entry = yyjson_mut_arr_add_obj(doc, entries);
        if (!entry || !yyjson_mut_obj_add_str(doc, entry, "session", s->session_id) ||
            !yyjson_mut_obj_add_str(doc, entry, "folder", s->folder_id) ||
            !yyjson_mut_obj_add_str(doc, entry, "label", s->folder_name) ||
            !yyjson_mut_obj_add_str(doc, entry, "cwd", s->cwd) ||
            !yyjson_mut_obj_add_uint(doc, entry, "cwd_device", s->cwd_device) ||
            !yyjson_mut_obj_add_uint(doc, entry, "cwd_inode", s->cwd_inode) ||
            !yyjson_mut_obj_add_uint(doc, entry, "generation", row->generation) ||
            !yyjson_mut_obj_add_bool(doc, entry, "available", row->state == COG_PROJECT_HISTORY_CURRENT))
            return false;
    }
    return true;
}

cog_result_t project_catalog_write(cog_project_t *project, const project_catalog_t *catalog)
{
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return COG_ERROR_NOMEM;
    size_t n = 0U;
    char *bytes = encode(doc, project, catalog) ? yyjson_mut_write(doc, YYJSON_WRITE_NOFLAG, &n) : NULL;
    yyjson_mut_doc_free(doc);
    if (!bytes) return COG_ERROR_NOMEM;
    int dir = -1;
    cog_result_t rc = n > CATALOG_BYTES ? COG_ERROR_LIMIT
                    : project_child_dir(project->dir, "history", true, &dir);
    if (rc == COG_OK) {
        rc = project_replace_file(dir, "index.json", bytes, n);
        close(dir);
    }
    free(bytes);
    return rc;
}
