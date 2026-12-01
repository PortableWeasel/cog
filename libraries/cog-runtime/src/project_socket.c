#define _POSIX_C_SOURCE 200809L
#include "project_binding.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/un.h>
#include <unistd.h>

/* This path is local service-manager configuration and must identify an
 * existing owner-only directory. It never grants a code or metadata scope. */
static cog_result_t admit_runtime(void *context, cog_project_path_kind_t kind, const char *path)
{
    (void)context;
    (void)kind;
    (void)path;
    return COG_OK;
}

static bool fits_socket(const char *parent, const char *leaf)
{
    return strlen(parent) + 1U + strlen(leaf) < sizeof(((struct sockaddr_un *)0)->sun_path);
}

/* Resolve the fallback directory independently of the possibly long project
 * path. Require ownership for the XDG parent and for the per-user directory. */
static cog_result_t runtime_location(const char *leaf, char *path, size_t capacity)
{
    char parent_path[COG_PROJECT_PATH_CAP], child_name[48] = "cog-workspaces";
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    int parent = -1;
    if (xdg && *xdg == '/' && strlen(xdg) + strlen(child_name) + strlen(leaf) + 2U <
        sizeof(((struct sockaddr_un *)0)->sun_path)) {
        (void)project_metadata_dir(xdg, false, false, admit_runtime, NULL, parent_path, &parent);
    }
    if (parent < 0) {
        parent = open("/tmp", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (parent < 0) return COG_ERROR_IO;
        struct stat st;
        if (fstat(parent, &st) < 0 || st.st_uid != 0 || !(st.st_mode & 01000U)) {
            close(parent);
            return COG_ERROR_DENIED;
        }
        strcpy(parent_path, "/tmp");
        (void)snprintf(child_name, sizeof(child_name), "cog-workspaces-%" PRIuMAX, (uintmax_t)geteuid());
    }
    char candidate[sizeof(((struct sockaddr_un *)0)->sun_path)];
    int n = snprintf(candidate, sizeof(candidate), "%s/%s/%s", parent_path, child_name, leaf);
    cog_result_t rc = COG_OK;
    if (n < 0 || (size_t)n >= sizeof(candidate) || (size_t)n >= capacity) rc = COG_ERROR_OVERFLOW;
    int runtime = -1;
    if (rc == COG_OK) rc = project_child_dir(parent, child_name, true, &runtime);
    if (rc == COG_OK) strcpy(path, candidate);
    if (runtime >= 0) close(runtime);
    close(parent);
    return rc;
}

cog_result_t cog_project_socket_path(cog_project_t *p, const char *session_id,
                                     bool worker, char *path, size_t capacity)
{
    if (!p || !session_id || !path) return COG_ERROR_NULL_PTR;
    cog_result_t rc = project_lock(p, true);
    if (rc != COG_OK) return rc;
    cog_project_session_t bound;
    rc = project_binding_read_locked(p, session_id, &bound);
    char token[COG_PROJECT_ID_CAP], leaf[44];
    if (rc == COG_OK) rc = project_random_id(token);
    if (rc == COG_OK) {
        /* Each invocation names a fresh listener so an old server's cleanup
         * cannot unlink the next incarnation's socket. */
        (void)snprintf(leaf, sizeof(leaf), "%c-%.32s.sock", worker ? 'w' : 'u', token);
        char parent[COG_PROJECT_PATH_CAP];
        int n = snprintf(parent, sizeof(parent), "%s/sockets", p->path);
        if (n >= 0 && (size_t)n < sizeof(parent) && fits_socket(parent, leaf)) {
            size_t size = strlen(parent) + 1U + strlen(leaf) + 1U;
            if (capacity < size) rc = COG_ERROR_OVERFLOW;
            else {
                int sockets = -1;
                rc = project_child_dir(p->dir, "sockets", true, &sockets);
                if (rc == COG_OK) {
                    strcpy(path, parent);
                    strcat(path, "/");
                    strcat(path, leaf);
                    close(sockets);
                }
            }
        } else rc = runtime_location(leaf, path, capacity);
    }
    return project_unlock(p, rc);
}
