#define _POSIX_C_SOURCE 200809L
#include "project_binding.h"
#include "runtime_prefix.h"
#include "yyjson.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define BINDING_LIMIT (64U * 1024U)
#define DIR_FLAGS (O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW)

cog_result_t project_child_dir(int parent, const char *name, bool create, int *out)
{
    *out = -1;
    if (!name[0] || strchr(name, '/') || !strcmp(name, ".") || !strcmp(name, ".."))
        return COG_ERROR_INVALID_ARG;
    if (create) {
        if (mkdirat(parent, name, 0700) < 0 && errno != EEXIST) return COG_ERROR_IO;
        /* A previous mkdir may have been interrupted before fsync. */
        if (fsync(parent) < 0) return COG_ERROR_INDETERMINATE;
    }
    int fd = openat(parent, name, DIR_FLAGS);
    if (fd < 0) {
        if (errno == ENOENT) return COG_ERROR_NOT_FOUND;
        if (errno == EACCES || errno == ELOOP || errno == ENOTDIR) return COG_ERROR_DENIED;
        return COG_ERROR_IO;
    }
    struct stat st;
    cog_result_t rc = COG_OK;
    if (fstat(fd, &st) < 0) rc = COG_ERROR_IO;
    else if (st.st_uid != geteuid() || (st.st_mode & 077U)) rc = COG_ERROR_DENIED;
    if (rc == COG_OK) *out = fd;
    else close(fd);
    return rc;
}

static bool get_string(yyjson_val *root, const char *key, char *out, size_t capacity)
{
    yyjson_val *v = yyjson_obj_get(root, key);
    const char *text = yyjson_get_str(v);
    size_t n = yyjson_get_len(v);
    if (!text || n == 0U || n >= capacity || memchr(text, 0, n)) return false;
    memcpy(out, text, n + 1U);
    return true;
}

static cog_result_t store_path(cog_project_t *p, cog_project_session_t *s)
{
    int n = snprintf(s->store, sizeof(s->store), "%s/sessions/%s/store", p->path, s->session_id);
    return n < 0 || (size_t)n >= sizeof(s->store) ? COG_ERROR_OVERFLOW : COG_OK;
}

static cog_result_t decode_binding(cog_project_t *p, const char *id, yyjson_val *root, cog_project_session_t *s)
{
    yyjson_val *version = yyjson_obj_get(root, "version");
    if (!yyjson_is_obj(root) || !yyjson_is_uint(version)) return COG_ERROR_INVALID_ARG;
    if (yyjson_get_uint(version) != 1U) return COG_ERROR_UNSUPPORTED;
    yyjson_val *device = yyjson_obj_get(root, "device"), *inode = yyjson_obj_get(root, "inode");
    if (yyjson_obj_size(root) != 8U || !yyjson_is_uint(device) || !yyjson_is_uint(inode) ||
        !get_string(root, "workspace_id", s->workspace_id, sizeof(s->workspace_id)) ||
        !get_string(root, "session_id", s->session_id, sizeof(s->session_id)) ||
        !get_string(root, "folder_id", s->folder_id, sizeof(s->folder_id)) ||
        !get_string(root, "folder_name", s->folder_name, sizeof(s->folder_name)) ||
        !get_string(root, "cwd", s->cwd, sizeof(s->cwd)) ||
        !project_valid_id(s->folder_id, sizeof(s->folder_id)) || s->cwd[0] != '/' ||
        strcmp(s->workspace_id, p->id) || strcmp(s->session_id, id)) return COG_ERROR_INVALID_ARG;
    s->cwd_device = yyjson_get_uint(device);
    s->cwd_inode = yyjson_get_uint(inode);
    return store_path(p, s);
}

static cog_result_t read_binding(cog_project_t *p, int dir, const char *id, cog_project_session_t *b)
{
    char *bytes = NULL;
    size_t len = 0U;
    cog_result_t rc = project_read_file(dir, "binding.json", BINDING_LIMIT, &bytes, &len);
    if (rc != COG_OK) return rc;
    yyjson_read_err err;
    yyjson_doc *doc = yyjson_read_opts(bytes, len, 0, NULL, &err);
    if (doc) rc = decode_binding(p, id, yyjson_doc_get_root(doc), b);
    else rc = err.code == YYJSON_READ_ERROR_MEMORY_ALLOCATION ? COG_ERROR_NOMEM : COG_ERROR_INVALID_ARG;
    yyjson_doc_free(doc);
    free(bytes);
    return rc;
}

cog_result_t project_binding_read_locked(cog_project_t *p, const char *id, cog_project_session_t *out)
{
    if (!project_valid_id(id, COG_PROJECT_SESSION_ID_MAX + 1U)) return COG_ERROR_INVALID_ARG;
    int sessions = -1, dir = -1;
    cog_result_t rc = project_child_dir(p->dir, "sessions", false, &sessions);
    if (rc != COG_OK) return rc;
    rc = project_child_dir(sessions, id, false, &dir);
    if (rc == COG_OK) {
        cog_project_session_t b = {0};
        rc = read_binding(p, dir, id, &b);
        if (rc == COG_OK) *out = b;
        close(dir);
    }
    close(sessions);
    return rc;
}

static cog_result_t write_binding(int dir, const cog_project_session_t *s)
{
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return COG_ERROR_NOMEM;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    cog_result_t rc = COG_ERROR_NOMEM;
    if (root && yyjson_mut_obj_add_uint(doc, root, "version", 1U) &&
        yyjson_mut_obj_add_str(doc, root, "workspace_id", s->workspace_id) &&
        yyjson_mut_obj_add_str(doc, root, "session_id", s->session_id) &&
        yyjson_mut_obj_add_str(doc, root, "folder_id", s->folder_id) &&
        yyjson_mut_obj_add_str(doc, root, "folder_name", s->folder_name) &&
        yyjson_mut_obj_add_str(doc, root, "cwd", s->cwd) &&
        yyjson_mut_obj_add_uint(doc, root, "device", s->cwd_device) &&
        yyjson_mut_obj_add_uint(doc, root, "inode", s->cwd_inode)) {
        size_t len = 0U;
        char *data = yyjson_mut_write(doc, YYJSON_WRITE_NOFLAG, &len);
        if (data) {
            rc = project_replace_file(dir, "binding.json", data, len);
            free(data);
        }
    }
    yyjson_mut_doc_free(doc);
    return rc;
}

/* Publish the binding and empty store in one rename. An interrupted staging
 * directory has a non-session name and can never be mistaken for history. */
static cog_result_t publish(int sessions, const cog_project_session_t *b)
{
    char token[COG_PROJECT_ID_CAP], name[48];
    cog_result_t rc = project_random_id(token);
    if (rc != COG_OK) return rc;
    (void)snprintf(name, sizeof(name), ".new-%.32s", token);
    if (mkdirat(sessions, name, 0700) < 0) return COG_ERROR_IO;
    int tmp = -1, store = -1;
    rc = project_child_dir(sessions, name, false, &tmp);
    if (rc == COG_OK) rc = project_child_dir(tmp, "store", true, &store);
    if (store >= 0) close(store);
    if (rc == COG_OK) rc = write_binding(tmp, b);
    if (rc == COG_OK && renameat(sessions, name, sessions, b->session_id) < 0)
        rc = COG_ERROR_IO;
    if (rc != COG_OK) {
        if (tmp >= 0) {
            (void)unlinkat(tmp, "binding.json", 0);
            (void)unlinkat(tmp, "store", AT_REMOVEDIR);
        }
        (void)unlinkat(sessions, name, AT_REMOVEDIR);
    } else if (fsync(sessions) < 0) rc = COG_ERROR_INDETERMINATE;
    if (tmp >= 0) close(tmp);
    return rc;
}

static cog_result_t resolve_binding(cog_project_t *p, const char *id, const char *folder_id,
                                    cog_project_session_t *b)
{
    struct stat st;
    cog_project_folder_t folder;
    cog_result_t rc = project_folder_lookup_locked(p, folder_id, &folder, b->cwd, &st);
    if (rc != COG_OK) return rc;
    strcpy(b->workspace_id, p->id);
    strcpy(b->session_id, id);
    strcpy(b->folder_id, folder.id);
    strcpy(b->folder_name, folder.name);
    b->cwd_device = (uint64_t)st.st_dev;
    b->cwd_inode = (uint64_t)st.st_ino;
    return store_path(p, b);
}

static cog_result_t prepare_locked(cog_project_t *p, const char *id, const char *folder_id,
                                   bool resume, cog_project_session_t *out)
{
    int sessions = -1, dir = -1, store = -1;
    cog_project_session_t saved = {0}, selected = {0};
    cog_result_t rc = project_child_dir(p->dir, "sessions", false, &sessions);
    if (rc == COG_OK) rc = project_child_dir(sessions, id, false, &dir);
    if (rc == COG_ERROR_NOT_FOUND && !resume) {
        rc = resolve_binding(p, id, folder_id, &selected);
        if (rc == COG_OK && sessions < 0) rc = project_child_dir(p->dir, "sessions", true, &sessions);
        if (rc == COG_OK) rc = publish(sessions, &selected);
        if (rc == COG_OK) *out = selected;
    } else if (rc == COG_OK) {
        rc = read_binding(p, dir, id, &saved);
        if (rc == COG_OK && resume && folder_id && strcmp(saved.folder_id, folder_id))
            rc = COG_ERROR_DENIED;
        if (rc == COG_OK) rc = resolve_binding(p, id, resume ? saved.folder_id : folder_id, &selected);
        if (rc == COG_OK && (strcmp(selected.folder_id, saved.folder_id) ||
                             strcmp(selected.cwd, saved.cwd) ||
                             selected.cwd_device != saved.cwd_device || selected.cwd_inode != saved.cwd_inode))
            rc = COG_ERROR_DENIED;
        if (rc == COG_OK) rc = project_child_dir(dir, "store", false, &store);
        if (rc == COG_OK) *out = saved;
    }
    if (store >= 0) close(store);
    if (dir >= 0) close(dir);
    if (sessions >= 0) close(sessions);
    return rc;
}

cog_result_t cog_project_session_prepare(cog_project_t *p, const char *id, const char *folder_id,
                                         bool resume, cog_project_session_t *out)
{
    if (!p || !out || (resume && !id)) return COG_ERROR_NULL_PTR;
    char generated[COG_PROJECT_ID_CAP];
    if (!id) {
        cog_result_t rc = project_random_id(generated);
        if (rc != COG_OK) return rc;
        id = generated;
    }
    if (!project_valid_id(id, COG_PROJECT_SESSION_ID_MAX + 1U) ||
        (folder_id && !project_valid_id(folder_id, COG_PROJECT_ID_CAP))) return COG_ERROR_INVALID_ARG;
    cog_result_t rc = project_lock(p, !resume);
    if (rc != COG_OK) return rc;
    return project_unlock(p, prepare_locked(p, id, folder_id, resume, out));
}
