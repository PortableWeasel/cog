#define _POSIX_C_SOURCE 200809L
#include "project_internal.h"
#include <cog/workspace.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/random.h>
#include <unistd.h>

#define DIRECTORY_FLAGS (O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)

static cog_result_t path_error(int code)
{
    switch (code) {
    case ENOENT: return COG_ERROR_NOT_FOUND;
    case EACCES: case EPERM: case ELOOP: return COG_ERROR_DENIED;
    case ENOTDIR: return COG_ERROR_INVALID_ARG;
    case ENAMETOOLONG: return COG_ERROR_OVERFLOW;
    default: return COG_ERROR_IO;
    }
}

bool project_valid_id(const char *id, size_t capacity)
{
    if (!id || !id[0] || strnlen(id, capacity) == capacity) return false;
    for (const char *s = id; *s; ++s) {
        if (!((*s >= 'A' && *s <= 'Z') || (*s >= 'a' && *s <= 'z') ||
              (*s >= '0' && *s <= '9') || *s == '-' || *s == '_')) return false;
    }
    return true;
}

cog_result_t project_random_id(char id[COG_PROJECT_ID_CAP])
{
    unsigned char bytes[16];
    size_t offset = 0U;
    while (offset < sizeof(bytes)) {
        ssize_t n = getrandom(bytes + offset, sizeof(bytes) - offset, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return COG_ERROR_IO;
        offset += (size_t)n;
    }
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0U; i < sizeof(bytes); ++i) {
        id[i * 2U] = hex[bytes[i] >> 4U];
        id[i * 2U + 1U] = hex[bytes[i] & 15U];
    }
    id[32] = '\0';
    return COG_OK;
}

/* Walk original components, including those before "..", so a symlink cannot
 * disappear through lexical simplification. On success the caller owns *out. */
static cog_result_t walk_directory(const char *path, bool create, bool parents,
                                   char *absolute, int *out)
{
    char components[COG_PROJECT_PATH_CAP];
    size_t n = strnlen(path, sizeof(components));
    if (n == sizeof(components)) return COG_ERROR_OVERFLOW;
    if (*path != '/') return COG_ERROR_INVALID_ARG;
    memcpy(components, path, n + 1U);
    int fd = open("/", DIRECTORY_FLAGS);
    if (fd < 0) return COG_ERROR_IO;
    strcpy(absolute, "/");
    char *rest = NULL;
    char *part = strtok_r(components, "/", &rest);
    cog_result_t rc = COG_OK;
    while (part) {
        char *next = strtok_r(NULL, "/", &rest);
        if (strcmp(part, ".") != 0) {
            int child = openat(fd, part, DIRECTORY_FLAGS);
            if (child < 0 && errno == ENOENT && create && (parents || !next)) {
                if (mkdirat(fd, part, 0700) == 0) {
                    if (fsync(fd) < 0) { rc = COG_ERROR_INDETERMINATE; break; }
                } else if (errno != EEXIST) { rc = path_error(errno); break; }
                child = openat(fd, part, DIRECTORY_FLAGS);
            }
            if (child < 0) { rc = path_error(errno); break; }
            close(fd);
            fd = child;
            if (!strcmp(part, "..")) {
                char *last = strrchr(absolute, '/');
                if (last == absolute) absolute[1] = '\0';
                else *last = '\0';
            } else {
                if (absolute[1]) strcat(absolute, "/");
                strcat(absolute, part); /* normalized spelling never exceeds original */
            }
        }
        part = next;
    }
    if (rc == COG_OK) *out = fd;
    else close(fd);
    return rc;
}

cog_result_t project_resolve_path(cog_project_t *project, const char *spelling,
                                  char *absolute, struct stat *identity)
{
    char path[COG_PROJECT_PATH_CAP];
    int n = *spelling == '/' ? snprintf(path, sizeof(path), "%s", spelling)
                             : snprintf(path, sizeof(path), "%s/%s", project->path, spelling);
    if (n < 0 || (size_t)n >= sizeof(path)) return COG_ERROR_OVERFLOW;
    int fd = -1;
    cog_result_t rc = walk_directory(path, false, false, absolute, &fd);
    if (rc != COG_OK) return rc;
    rc = project->admit(project->context, COG_PROJECT_FOLDER_PATH, absolute);
    if (rc == COG_OK && fstat(fd, identity) < 0) rc = COG_ERROR_IO;
    if (rc == COG_OK) {
        char checked[COG_PROJECT_PATH_CAP];
        struct stat current;
        rc = cog_workspace_resolve_directory(absolute, ".", checked, sizeof(checked));
        if (rc == COG_OK && (strcmp(checked, absolute) || lstat(checked, &current) < 0 ||
                             current.st_dev != identity->st_dev || current.st_ino != identity->st_ino))
            rc = COG_ERROR_INVALID_STATE;
    }
    close(fd);
    return rc;
}

cog_result_t project_metadata_dir(const char *path, bool create, bool parents,
                                  cog_project_admit_fn admit, void *context,
                                  char *absolute, int *out)
{
    if (!path || path[0] != '/') return COG_ERROR_INVALID_ARG;
    int fd = -1;
    cog_result_t rc = walk_directory(path, false, false, absolute, &fd);
    if (rc == COG_ERROR_NOT_FOUND && create) {
        /* Establish the complete prospective spelling before creating anything.
         * For a new explicit project its immediate parent must already exist. */
        char copy[COG_PROJECT_PATH_CAP];
        size_t length = strlen(path);
        memcpy(copy, path, length + 1U); /* walk_directory checked the bound */
        while (length > 1U && copy[length - 1U] == '/') copy[--length] = '\0';
        char *tail = strrchr(copy, '/') + 1;
        if (!tail[0] || !strcmp(tail, ".") || !strcmp(tail, "..")) return COG_ERROR_INVALID_ARG;
        char new_path[COG_PROJECT_PATH_CAP];
        if (parents) {
            /* Global location comes from an absolute state root. Prospective
             * parents cannot contain traversal when multiple are missing. */
            if (strstr(copy, "/../") || strstr(copy, "/./") || strstr(copy, "//")) return COG_ERROR_INVALID_ARG;
            strcpy(new_path, copy);
        } else {
            const size_t tail_length = strlen(tail);
            char leaf[COG_PROJECT_PATH_CAP];
            memcpy(leaf, tail, tail_length + 1U);
            if (tail == copy + 1) copy[1] = '\0';
            else tail[-1] = '\0';
            int parent = -1;
            rc = walk_directory(copy, false, false, absolute, &parent);
            if (rc != COG_OK) return rc;
            int n = snprintf(new_path, sizeof(new_path), "%s%s%s", absolute,
                             absolute[1] ? "/" : "", leaf);
            rc = n >= 0 && (size_t)n < sizeof(new_path)
                 ? admit(context, COG_PROJECT_METADATA_PATH, new_path) : COG_ERROR_OVERFLOW;
            if (rc == COG_OK) {
                if (mkdirat(parent, leaf, 0700) == 0) {
                    if (fsync(parent) < 0) rc = COG_ERROR_INDETERMINATE;
                } else if (errno != EEXIST) rc = path_error(errno);
            }
            if (rc == COG_OK) {
                fd = openat(parent, leaf, DIRECTORY_FLAGS);
                if (fd < 0) rc = path_error(errno);
            }
            close(parent);
            if (rc != COG_OK) return rc;
            strcpy(absolute, new_path);
        }
        if (parents) {
            rc = admit(context, COG_PROJECT_METADATA_PATH, new_path);
            if (rc != COG_OK) return rc;
            rc = walk_directory(new_path, true, true, absolute, &fd);
        }
    } else if (rc == COG_OK) rc = admit(context, COG_PROJECT_METADATA_PATH, absolute);
    struct stat st;
    if (rc == COG_OK && fstat(fd, &st) < 0) rc = COG_ERROR_IO;
    if (rc == COG_OK && (st.st_uid != geteuid() || (st.st_mode & 077U))) rc = COG_ERROR_DENIED;
    if (rc == COG_OK) *out = fd;
    else if (fd >= 0) close(fd);
    return rc;
}

cog_result_t project_lock(cog_project_t *project, bool exclusive)
{
    if (!project) return COG_ERROR_NULL_PTR;
    int status;
    do { status = flock(project->dir, exclusive ? LOCK_EX : LOCK_SH); } while (status < 0 && errno == EINTR);
    if (status < 0) return COG_ERROR_IO;
    int current = -1;
    char path[COG_PROJECT_PATH_CAP];
    cog_result_t rc = walk_directory(project->path, false, false, path, &current);
    if (rc == COG_OK) {
        struct stat original, found;
        if (fstat(project->dir, &original) < 0 || fstat(current, &found) < 0) rc = COG_ERROR_IO;
        else if (found.st_dev != original.st_dev || found.st_ino != original.st_ino ||
                 found.st_uid != geteuid() || (found.st_mode & 077U)) rc = COG_ERROR_DENIED;
        close(current);
    }
    return rc == COG_OK ? rc : project_unlock(project, rc);
}

cog_result_t project_unlock(cog_project_t *project, cog_result_t result)
{
    return flock(project->dir, LOCK_UN) < 0 && result == COG_OK ? COG_ERROR_IO : result;
}

static bool trusted_file(const struct stat *st)
{
    return S_ISREG(st->st_mode) && st->st_uid == geteuid() &&
           !(st->st_mode & 022U) && st->st_nlink == 1;
}

cog_result_t project_read_file(int dir, const char *name, size_t limit,
                               char **bytes, size_t *length)
{
    *bytes = NULL;
    *length = 0U;
    int fd = openat(dir, name, O_NOFOLLOW | O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return path_error(errno);
    struct stat st;
    cog_result_t rc = COG_OK;
    if (fstat(fd, &st) < 0) rc = COG_ERROR_IO;
    else if (!trusted_file(&st)) rc = COG_ERROR_DENIED;
    else if (st.st_size < 0 || (uintmax_t)st.st_size > limit) rc = COG_ERROR_LIMIT;
    size_t size = rc == COG_OK ? (size_t)st.st_size : 0U;
    char *data = NULL;
    if (rc == COG_OK && !(data = malloc(size + 1U))) rc = COG_ERROR_NOMEM;
    size_t offset = 0U;
    while (rc == COG_OK && offset < size) {
        ssize_t n = read(fd, data + offset, size - offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) rc = COG_ERROR_IO;
        else offset += (size_t)n;
    }
    close(fd);
    if (rc == COG_OK) {
        data[size] = '\0';
        *bytes = data;
        *length = size;
    } else free(data);
    return rc;
}

cog_result_t project_replace_file(int dir, const char *name, const char *bytes, size_t length)
{
    char token[COG_PROJECT_ID_CAP];
    cog_result_t rc = project_random_id(token);
    if (rc != COG_OK) return rc;
    char temporary[48];
    (void)snprintf(temporary, sizeof(temporary), ".tmp-%.32s", token);
    int fd = openat(dir, temporary, O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC | O_WRONLY, 0600);
    if (fd < 0) return path_error(errno);
    size_t offset = 0U;
    while (offset < length) {
        ssize_t n = write(fd, bytes + offset, length - offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { rc = COG_ERROR_IO; break; }
        offset += (size_t)n;
    }
    if (rc == COG_OK && fsync(fd) < 0) rc = COG_ERROR_IO;
    if (close(fd) < 0 && rc == COG_OK) rc = COG_ERROR_IO;
    if (rc == COG_OK && renameat(dir, temporary, dir, name) < 0) rc = COG_ERROR_IO;
    if (rc != COG_OK) (void)unlinkat(dir, temporary, 0);
    else if (fsync(dir) < 0) rc = COG_ERROR_INDETERMINATE;
    return rc;
}
