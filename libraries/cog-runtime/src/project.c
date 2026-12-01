#define _POSIX_C_SOURCE 200809L
#include "project_internal.h"
#include "runtime_prefix.h"
#include "yyjson.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define MANIFEST_LIMIT (4U * 1024U * 1024U)
#define FOLDER_LIMIT 512U
#define RETIRED_LIMIT 16384U

typedef struct registration {
    cog_project_folder_t row;
    char absolute[COG_PROJECT_PATH_CAP];
} registration_t;

typedef struct manifest {
    cog_project_info_t info;
    registration_t *folders;
    size_t count;
    char (*retired)[COG_PROJECT_ID_CAP];
    size_t retired_count;
} manifest_t;

static void manifest_free(manifest_t *m)
{
    free(m->folders);
    free(m->retired);
}

static bool text_field(yyjson_val *value, char *dest, size_t capacity)
{
    const char *s = yyjson_get_str(value);
    if (!s) return false;
    size_t n = yyjson_get_len(value);
    if (!n || n >= capacity || memchr(s, 0, n)) return false;
    memcpy(dest, s, n + 1U);
    return true;
}

/* Comparison of stored paths must also work when a registered worktree was
 * deleted. Actual execution always uses the no-follow directory traversal. */
static cog_result_t normalize(const char *base, const char *spelling, char *out)
{
    char path[COG_PROJECT_PATH_CAP];
    int n = spelling[0] == '/' ? snprintf(path, sizeof(path), "%s", spelling)
                               : snprintf(path, sizeof(path), "%s/%s", base, spelling);
    if (n < 0 || (size_t)n >= sizeof(path)) return COG_ERROR_OVERFLOW;
    strcpy(out, "/");
    char *rest = NULL;
    for (char *part = strtok_r(path, "/", &rest); part; part = strtok_r(NULL, "/", &rest)) {
        if (!strcmp(part, ".")) continue;
        if (!strcmp(part, "..")) {
            char *last = strrchr(out, '/');
            if (last == out) out[1] = '\0';
            else *last = '\0';
        } else {
            if (out[1]) strcat(out, "/");
            strcat(out, part);
        }
    }
    return COG_OK;
}

static registration_t *find_folder(const manifest_t *m, const char *id)
{
    for (size_t i = 0; i < m->count; ++i)
        if (!strcmp(id, m->folders[i].row.id)) return &m->folders[i];
    return NULL;
}

static bool retired_id(const manifest_t *m, const char *id)
{
    for (size_t i = 0; i < m->retired_count; ++i)
        if (!strcmp(id, m->retired[i])) return true;
    return false;
}

static int by_folder_id(const void *a, const void *b)
{
    const registration_t *left = a, *right = b;
    return strcmp(left->row.id, right->row.id);
}

static int by_retired_id(const void *a, const void *b)
{
    return strcmp(a, b);
}

static cog_result_t decode_arrays(cog_project_t *p, manifest_t *m,
                                  yyjson_val *folders, yyjson_val *retired)
{
    if (!yyjson_is_arr(folders) || !yyjson_is_arr(retired)) return COG_ERROR_INVALID_ARG;
    size_t nf = yyjson_arr_size(folders), nr = yyjson_arr_size(retired);
    if (nf > FOLDER_LIMIT || nr > RETIRED_LIMIT) return COG_ERROR_LIMIT;
    /* One spare element allows one mutation without moving decoded records. */
    m->folders = calloc(nf + 1U, sizeof(*m->folders));
    m->retired = calloc(nr + 1U, sizeof(*m->retired));
    if (!m->folders || !m->retired) return COG_ERROR_NOMEM;
    size_t i, count;
    yyjson_val *entry;
    yyjson_arr_foreach(folders, i, count, entry) {
        registration_t *f = &m->folders[i];
        if (!yyjson_is_obj(entry) || yyjson_obj_size(entry) != 3U ||
            !text_field(yyjson_obj_get(entry, "id"), f->row.id, sizeof(f->row.id)) ||
            !project_valid_id(f->row.id, sizeof(f->row.id)) ||
            !text_field(yyjson_obj_get(entry, "name"), f->row.name, sizeof(f->row.name)) ||
            !text_field(yyjson_obj_get(entry, "path"), f->row.path, sizeof(f->row.path)))
            return COG_ERROR_INVALID_ARG;
        cog_result_t rc = normalize(p->path, f->row.path, f->absolute);
        if (rc != COG_OK) return rc;
        for (size_t j = 0; j < i; ++j)
            if (!strcmp(m->folders[j].absolute, f->absolute)) return COG_ERROR_INVALID_ARG;
    }
    m->count = nf;
    qsort(m->folders, nf, sizeof(*m->folders), by_folder_id);
    for (i = 1; i < nf; ++i)
        if (!strcmp(m->folders[i - 1U].row.id, m->folders[i].row.id)) return COG_ERROR_INVALID_ARG;
    yyjson_arr_foreach(retired, i, count, entry) {
        if (!text_field(entry, m->retired[i], sizeof(*m->retired)) ||
            !project_valid_id(m->retired[i], sizeof(*m->retired)) || find_folder(m, m->retired[i]))
            return COG_ERROR_INVALID_ARG;
    }
    m->retired_count = nr;
    qsort(m->retired, nr, sizeof(*m->retired), by_retired_id);
    for (i = 1; i < nr; ++i)
        if (!strcmp(m->retired[i - 1U], m->retired[i])) return COG_ERROR_INVALID_ARG;
    return COG_OK;
}

static cog_result_t decode(cog_project_t *p, manifest_t *m, yyjson_val *root)
{
    if (!yyjson_is_obj(root)) return COG_ERROR_INVALID_ARG;
    yyjson_val *version = yyjson_obj_get(root, "version");
    if (!yyjson_is_uint(version)) return COG_ERROR_INVALID_ARG;
    if (yyjson_get_uint(version) != COG_PROJECT_FORMAT_VERSION) return COG_ERROR_UNSUPPORTED;
    m->info.version = COG_PROJECT_FORMAT_VERSION;
    if (!text_field(yyjson_obj_get(root, "id"), m->info.id, sizeof(m->info.id)) ||
        strlen(m->info.id) != 32U || strspn(m->info.id, "0123456789abcdef") != 32U)
        return COG_ERROR_INVALID_ARG;
    if (p->id[0] && strcmp(p->id, m->info.id)) return COG_ERROR_INVALID_STATE;
    strcpy(m->info.path, p->path);
    yyjson_val *df = yyjson_obj_get(root, "default_folder");
    yyjson_val *dp = yyjson_obj_get(root, "default_profile");
    if (yyjson_obj_size(root) != 4U + (size_t)(df != NULL) + (size_t)(dp != NULL) ||
        (df && !text_field(df, m->info.default_folder, sizeof(m->info.default_folder))) ||
        (dp && !text_field(dp, m->info.default_profile, sizeof(m->info.default_profile))))
        return COG_ERROR_INVALID_ARG;
    cog_result_t rc = decode_arrays(p, m, yyjson_obj_get(root, "folders"), yyjson_obj_get(root, "retired_folders"));
    if (rc == COG_OK && df && !find_folder(m, m->info.default_folder)) rc = COG_ERROR_INVALID_ARG;
    return rc;
}

static cog_result_t manifest_read(cog_project_t *p, manifest_t *m)
{
    char *bytes = NULL;
    size_t length = 0U;
    cog_result_t rc = project_read_file(p->dir, "workspace.json", MANIFEST_LIMIT, &bytes, &length);
    if (rc != COG_OK) return rc;
    yyjson_read_err error;
    yyjson_doc *doc = yyjson_read_opts(bytes, length, YYJSON_READ_NOFLAG, NULL, &error);
    if (doc) rc = decode(p, m, yyjson_doc_get_root(doc));
    else rc = error.code == YYJSON_READ_ERROR_MEMORY_ALLOCATION ? COG_ERROR_NOMEM : COG_ERROR_INVALID_ARG;
    yyjson_doc_free(doc);
    free(bytes);
    return rc;
}

static bool encode(yyjson_mut_doc *doc, const manifest_t *m)
{
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    if (!root || !yyjson_mut_obj_add_uint(doc, root, "version", COG_PROJECT_FORMAT_VERSION) ||
        !yyjson_mut_obj_add_str(doc, root, "id", m->info.id)) return false;
    yyjson_mut_val *folders = yyjson_mut_obj_add_arr(doc, root, "folders");
    yyjson_mut_val *retired = yyjson_mut_obj_add_arr(doc, root, "retired_folders");
    if (!folders || !retired) return false;
    for (size_t i = 0; i < m->count; ++i) {
        const cog_project_folder_t *f = &m->folders[i].row;
        yyjson_mut_val *entry = yyjson_mut_arr_add_obj(doc, folders);
        if (!entry || !yyjson_mut_obj_add_str(doc, entry, "id", f->id) ||
            !yyjson_mut_obj_add_str(doc, entry, "name", f->name) ||
            !yyjson_mut_obj_add_str(doc, entry, "path", f->path)) return false;
    }
    for (size_t i = 0; i < m->retired_count; ++i)
        if (!yyjson_mut_arr_add_str(doc, retired, m->retired[i])) return false;
    return (!m->info.default_folder[0] || yyjson_mut_obj_add_str(doc, root, "default_folder", m->info.default_folder))
        && (!m->info.default_profile[0] || yyjson_mut_obj_add_str(doc, root, "default_profile", m->info.default_profile));
}

static cog_result_t manifest_write(cog_project_t *p, const manifest_t *m)
{
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return COG_ERROR_NOMEM;
    cog_result_t rc = COG_ERROR_NOMEM;
    if (encode(doc, m)) {
        yyjson_write_err error;
        size_t length = 0U;
        char *bytes = yyjson_mut_write_opts(doc, YYJSON_WRITE_PRETTY_TWO_SPACES,
                                            NULL, &length, &error);
        if (bytes) {
            rc = length <= MANIFEST_LIMIT ? project_replace_file(p->dir, "workspace.json", bytes, length)
                                          : COG_ERROR_LIMIT;
            free(bytes);
        } else if (error.code == YYJSON_WRITE_ERROR_INVALID_STRING) rc = COG_ERROR_INVALID_ARG;
    }
    yyjson_mut_doc_free(doc);
    return rc;
}

static cog_result_t manifest_open(cog_project_t *p, bool create, const char *seed)
{
    manifest_t m = {0};
    cog_result_t rc = manifest_read(p, &m);
    bool initializing = rc == COG_ERROR_NOT_FOUND && create;
    if (initializing) rc = project_random_id(m.info.id);
    if (rc == COG_OK && seed && !m.count && !m.retired_count) {
        registration_t first = {0};
        struct stat st;
        rc = project_resolve_path(p, seed, first.absolute, &st);
        if (rc == COG_OK) {
            strcpy(first.row.name, "Local");
            strcpy(first.row.id, "local");
            strcpy(first.row.path, first.absolute);
            strcpy(m.info.default_folder, "local");
            free(m.folders);
            m.folders = &first;
            m.count = 1U;
            rc = manifest_write(p, &m);
            m.folders = NULL;
        }
    } else if (rc == COG_OK && initializing) rc = manifest_write(p, &m);
    if (rc == COG_OK) strcpy(p->id, m.info.id);
    manifest_free(&m);
    return rc;
}

cog_result_t cog_project_open(cog_project_t **out, const char *path, bool create,
                              const char *global_seed, cog_project_admit_fn admit, void *context)
{
    if (!out) return COG_ERROR_NULL_PTR;
    *out = NULL;
    if (!admit) return COG_ERROR_NULL_PTR;
    if (global_seed && (path || !create || global_seed[0] != '/')) return COG_ERROR_INVALID_ARG;
    bool global = !path;
    char fallback[COG_PROJECT_PATH_CAP];
    if (global) {
        const char *state = getenv("XDG_STATE_HOME"), *suffix = "/cog/workspaces/global.cog";
        if (!state || state[0] != '/') {
            state = getenv("HOME");
            suffix = "/.local/state/cog/workspaces/global.cog";
        }
        if (!state || state[0] != '/') return COG_ERROR_INVALID_ARG;
        size_t prefix = strlen(state);
        while (prefix && state[prefix - 1U] == '/') --prefix;
        if (prefix + strlen(suffix) >= sizeof(fallback)) return COG_ERROR_OVERFLOW;
        memcpy(fallback, state, prefix);
        strcpy(fallback + prefix, suffix);
        path = fallback;
    }
    cog_project_t *p = calloc(1U, sizeof(*p));
    if (!p) return COG_ERROR_NOMEM;
    p->dir = -1;
    p->admit = admit;
    p->context = context;
    cog_result_t rc = project_metadata_dir(path, create, global, admit, context, p->path, &p->dir);
    if (rc == COG_OK) rc = project_lock(p, create);
    if (rc == COG_OK) rc = project_unlock(p, manifest_open(p, create, global_seed));
    if (rc == COG_OK) *out = p;
    else cog_project_close(p);
    return rc;
}

void cog_project_close(cog_project_t *p)
{
    if (!p) return;
    if (p->dir >= 0) close(p->dir);
    free(p);
}

cog_result_t cog_project_info(cog_project_t *p, cog_project_info_t *out)
{
    if (!out) return COG_ERROR_NULL_PTR;
    cog_result_t rc = project_lock(p, false);
    if (rc != COG_OK) return rc;
    manifest_t m = {0};
    rc = manifest_read(p, &m);
    if (rc == COG_OK) *out = m.info;
    manifest_free(&m);
    return project_unlock(p, rc);
}

cog_result_t cog_project_folder_list(cog_project_t *p, cog_project_folder_t *rows,
                                     size_t capacity, size_t *count)
{
    if (!count) return COG_ERROR_NULL_PTR;
    *count = 0U;
    if (!rows && capacity) return COG_ERROR_NULL_PTR;
    cog_result_t rc = project_lock(p, false);
    if (rc != COG_OK) return rc;
    manifest_t m = {0};
    rc = manifest_read(p, &m);
    if (rc == COG_OK) {
        *count = m.count;
        if (rows && capacity < m.count) rc = COG_ERROR_OVERFLOW;
        else if (rows)
            for (size_t i = 0; i < m.count; ++i) rows[i] = m.folders[i].row;
    }
    manifest_free(&m);
    return project_unlock(p, rc);
}

cog_result_t cog_project_folder_add(cog_project_t *p, const cog_project_folder_t *folder)
{
    if (!p || !folder) return COG_ERROR_NULL_PTR;
    if (!project_valid_id(folder->id, sizeof(folder->id)) ||
        !folder->path[0] || !memchr(folder->path, 0, sizeof(folder->path)) ||
        !folder->name[0] || !memchr(folder->name, 0, sizeof(folder->name)))
        return COG_ERROR_INVALID_ARG;
    cog_result_t rc = project_lock(p, true);
    if (rc != COG_OK) return rc;
    manifest_t m = {0};
    rc = manifest_read(p, &m);
    if (rc == COG_OK && m.count == FOLDER_LIMIT) rc = COG_ERROR_LIMIT;
    if (rc == COG_OK && (find_folder(&m, folder->id) || retired_id(&m, folder->id))) rc = COG_ERROR_INVALID_STATE;
    if (rc == COG_OK) {
        registration_t *next = &m.folders[m.count];
        struct stat st;
        rc = project_resolve_path(p, folder->path, next->absolute, &st);
        for (size_t i = 0; rc == COG_OK && i < m.count; ++i)
            if (!strcmp(m.folders[i].absolute, next->absolute)) rc = COG_ERROR_INVALID_STATE;
        if (rc == COG_OK) {
            next->row = *folder;
            ++m.count;
            rc = manifest_write(p, &m);
        }
    }
    manifest_free(&m);
    return project_unlock(p, rc);
}

cog_result_t cog_project_folder_remove(cog_project_t *p, const char *id)
{
    if (!p || !id) return COG_ERROR_NULL_PTR;
    if (!project_valid_id(id, COG_PROJECT_ID_CAP)) return COG_ERROR_INVALID_ARG;
    cog_result_t rc = project_lock(p, true);
    if (rc != COG_OK) return rc;
    manifest_t m = {0};
    rc = manifest_read(p, &m);
    if (rc == COG_OK) {
        registration_t *f = find_folder(&m, id);
        if (!f) rc = COG_ERROR_NOT_FOUND;
        else if (m.retired_count == RETIRED_LIMIT) rc = COG_ERROR_LIMIT;
        else {
            strcpy(m.retired[m.retired_count++], id);
            if (!strcmp(m.info.default_folder, id)) m.info.default_folder[0] = '\0';
            *f = m.folders[--m.count];
            rc = manifest_write(p, &m);
        }
    }
    manifest_free(&m);
    return project_unlock(p, rc);
}

cog_result_t cog_project_set_defaults(cog_project_t *p, const char *folder_id, const char *profile)
{
    if (!p) return COG_ERROR_NULL_PTR;
    if ((folder_id && !project_valid_id(folder_id, COG_PROJECT_ID_CAP)) ||
        (profile && (!profile[0] || strnlen(profile, COG_PROJECT_NAME_CAP) == COG_PROJECT_NAME_CAP)))
        return COG_ERROR_INVALID_ARG;
    cog_result_t rc = project_lock(p, true);
    if (rc != COG_OK) return rc;
    manifest_t m = {0};
    rc = manifest_read(p, &m);
    if (rc == COG_OK && folder_id && !find_folder(&m, folder_id)) rc = COG_ERROR_NOT_FOUND;
    if (rc == COG_OK) {
        strcpy(m.info.default_folder, folder_id ? folder_id : "");
        strcpy(m.info.default_profile, profile ? profile : "");
        rc = manifest_write(p, &m);
    }
    manifest_free(&m);
    return project_unlock(p, rc);
}

cog_result_t project_folder_lookup_locked(cog_project_t *p, const char *id,
                                          cog_project_folder_t *folder, char *cwd,
                                          struct stat *identity)
{
    if (id && !project_valid_id(id, COG_PROJECT_ID_CAP)) return COG_ERROR_INVALID_ARG;
    manifest_t m = {0};
    cog_result_t rc = manifest_read(p, &m);
    if (rc == COG_OK) {
        const registration_t *f = find_folder(&m, id ? id : m.info.default_folder);
        if (!f) rc = COG_ERROR_NOT_FOUND;
        else {
            rc = project_resolve_path(p, f->row.path, cwd, identity);
            if (rc == COG_OK && folder) *folder = f->row;
        }
    }
    manifest_free(&m);
    return rc;
}

cog_result_t cog_project_folder_resolve(cog_project_t *p, const char *id,
                                        char *cwd, size_t capacity)
{
    if (!p || !cwd) return COG_ERROR_NULL_PTR;
    cog_result_t rc = project_lock(p, false);
    if (rc != COG_OK) return rc;
    char absolute[COG_PROJECT_PATH_CAP];
    struct stat st;
    rc = project_folder_lookup_locked(p, id, NULL, absolute, &st);
    if (rc == COG_OK) {
        if (strlen(absolute) >= capacity) rc = COG_ERROR_OVERFLOW;
        else strcpy(cwd, absolute);
    }
    return project_unlock(p, rc);
}
