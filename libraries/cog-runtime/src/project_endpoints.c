#define _GNU_SOURCE
#include "project_binding.h"
#include "runtime_prefix.h"
#include "yyjson.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define RECORD_LIMIT (16U * 1024U)
#define ENDPOINT_LIMIT 1024U
typedef char session_id_t[COG_PROJECT_ID_CAP];
typedef struct observation {
    pid_t pid;
    uid_t uid;
    uint64_t incarnation, start, dev, ino;
    char boot[37], address[sizeof(((struct sockaddr_un *)0)->sun_path)];
    char profile[COG_PROJECT_NAME_CAP];
} observation_t;

static bool proc_text(const char *path, char *out, size_t size)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    size_t used = 0;
    bool ok = false;
    while (used < size - 1U) {
        ssize_t n = read(fd, out + used, size - used - 1U);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { ok = n == 0 && used > 0U; break; }
        used += (size_t)n;
    }
    out[used] = '\0';
    close(fd);
    return ok;
}

static bool process_start(pid_t pid, uint64_t *start)
{
    char path[64], text[4096];
    (void)snprintf(path, sizeof(path), "/proc/%ld/stat", (long)pid);
    if (!proc_text(path, text, sizeof(text))) return false;
    /* comm is enclosed in parentheses and can itself contain parentheses
     * and spaces. Field 3 starts immediately after the final close. */
    char *cursor = strrchr(text, ')');
    if (!cursor || cursor[1] != ' ') return false;
    cursor += 2;
    for (unsigned field = 3U; field < 22U; ++field) {
        cursor = strchr(cursor, ' ');
        if (!cursor) return false;
        ++cursor;
    }
    char *end = NULL;
    errno = 0;
    unsigned long long value = strtoull(cursor, &end, 10);
    if (errno || end == cursor || *end != ' ') return false;
    *start = (uint64_t)value;
    return true;
}

static bool boot_id(char boot[37])
{
    char text[64];
    if (!proc_text("/proc/sys/kernel/random/boot_id", text, sizeof(text)) ||
        strlen(text) != 37U || text[36] != '\n') return false;
    memcpy(boot, text, 36U);
    boot[36] = '\0';
    return true;
}

static bool same_socket(const observation_t *o)
{
    struct stat st;
    return lstat(o->address, &st) == 0 && S_ISSOCK(st.st_mode) && st.st_uid == o->uid &&
           (uint64_t)st.st_dev == o->dev && (uint64_t)st.st_ino == o->ino;
}

static bool same_process(const observation_t *o)
{
    uint64_t start;
    char boot[37];
    return o->uid == geteuid() && boot_id(boot) && !strcmp(boot, o->boot) &&
           process_start(o->pid, &start) && start == o->start;
}

typedef enum peer_status { PEER_STALE, PEER_LIVE, PEER_UNCONFIRMED } peer_status_t;

static peer_status_t probe_peer(const observation_t *o)
{
    if (!same_socket(o) || !same_process(o)) return PEER_STALE;
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    strcpy(addr.sun_path, o->address);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return PEER_UNCONFIRMED;
    struct ucred peer;
    socklen_t size = sizeof(peer);
    peer_status_t state = PEER_UNCONFIRMED;
    if (connect(fd, (const struct sockaddr *)&addr, sizeof(addr)) < 0) {
        if (errno == ENOENT || errno == ECONNREFUSED) state = PEER_STALE;
    } else if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) == 0 && size == sizeof(peer)) {
        state = peer.pid == o->pid && peer.uid == o->uid && same_socket(o) && same_process(o)
                ? PEER_LIVE : PEER_STALE;
    }
    close(fd);
    return state;
}

static cog_result_t registration_dir(cog_project_t *p, bool create, int *out)
{
    int sockets;
    cog_result_t rc = project_child_dir(p->dir, "sockets", create, &sockets);
    if (rc == COG_OK) {
        rc = project_child_dir(sockets, "registrations", create, out);
        close(sockets);
    }
    return rc;
}

static cog_result_t write_record(int dir, const char *name, const char *project_id,
                                 const char *session_id, const observation_t *o)
{
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return COG_ERROR_NOMEM;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    cog_result_t rc = COG_ERROR_NOMEM;
    if (root && yyjson_mut_obj_add_uint(doc, root, "version", 1U) &&
        yyjson_mut_obj_add_str(doc, root, "workspace_id", project_id) &&
        yyjson_mut_obj_add_str(doc, root, "session_id", session_id) &&
        yyjson_mut_obj_add_str(doc, root, "address", o->address) &&
        yyjson_mut_obj_add_str(doc, root, "profile", o->profile) &&
        yyjson_mut_obj_add_str(doc, root, "boot", o->boot) &&
        yyjson_mut_obj_add_uint(doc, root, "pid", (uint64_t)o->pid) &&
        yyjson_mut_obj_add_uint(doc, root, "uid", (uint64_t)o->uid) &&
        yyjson_mut_obj_add_uint(doc, root, "incarnation", o->incarnation) &&
        yyjson_mut_obj_add_uint(doc, root, "start", o->start) &&
        yyjson_mut_obj_add_uint(doc, root, "device", o->dev) &&
        yyjson_mut_obj_add_uint(doc, root, "inode", o->ino)) {
        size_t len = 0U;
        yyjson_write_err err;
        char *data = yyjson_mut_write_opts(doc, YYJSON_WRITE_NOFLAG, NULL, &len, &err);
        if (data) {
            rc = project_replace_file(dir, name, data, len);
            free(data);
        } else if (err.code == YYJSON_WRITE_ERROR_INVALID_STRING) rc = COG_ERROR_INVALID_ARG;
    }
    yyjson_mut_doc_free(doc);
    return rc;
}

static bool get_text(yyjson_val *root, const char *key, char *text, size_t size)
{
    yyjson_val *v = yyjson_obj_get(root, key);
    const char *s = yyjson_get_str(v);
    size_t n = yyjson_get_len(v);
    if (!s || n >= size || memchr(s, 0, n)) return false;
    memcpy(text, s, n + 1U);
    return true;
}

static bool get_number(yyjson_val *root, const char *key, uint64_t *out)
{
    yyjson_val *v = yyjson_obj_get(root, key);
    if (!yyjson_is_uint(v)) return false;
    *out = yyjson_get_uint(v);
    return true;
}

static cog_result_t read_record(int dir, const char *name, const char *project_id,
                                const char *session_id, observation_t *o)
{
    char *data;
    size_t len;
    cog_result_t rc = project_read_file(dir, name, RECORD_LIMIT, &data, &len);
    if (rc != COG_OK) return rc;
    yyjson_read_err err;
    yyjson_doc *doc = yyjson_read_opts(data, len, 0, NULL, &err);
    free(data);
    if (!doc) return err.code == YYJSON_READ_ERROR_MEMORY_ALLOCATION ? COG_ERROR_NOMEM : COG_ERROR_INVALID_ARG;
    yyjson_val *root = yyjson_doc_get_root(doc);
    uint64_t version, pid, uid;
    char workspace[COG_PROJECT_ID_CAP], id[COG_PROJECT_ID_CAP];
    if (!get_number(root, "version", &version)) rc = COG_ERROR_INVALID_ARG;
    else if (version != 1U) rc = COG_ERROR_UNSUPPORTED;
    else if (yyjson_obj_size(root) != 12U ||
             !get_text(root, "workspace_id", workspace, sizeof(workspace)) || strcmp(workspace, project_id) ||
             !get_text(root, "session_id", id, sizeof(id)) || strcmp(id, session_id) ||
             !get_text(root, "address", o->address, sizeof(o->address)) || o->address[0] != '/' ||
             !get_text(root, "profile", o->profile, sizeof(o->profile)) ||
             !get_text(root, "boot", o->boot, sizeof(o->boot)) || strlen(o->boot) != 36U ||
             !get_number(root, "pid", &pid) || !pid || pid > INT_MAX ||
             !get_number(root, "uid", &uid) || uid > UINT_MAX ||
             !get_number(root, "incarnation", &o->incarnation) || !o->incarnation ||
             !get_number(root, "start", &o->start) || !get_number(root, "device", &o->dev) ||
             !get_number(root, "inode", &o->ino)) rc = COG_ERROR_INVALID_ARG;
    else {
        o->pid = (pid_t)pid;
        o->uid = (uid_t)uid;
    }
    yyjson_doc_free(doc);
    return rc;
}

/* Registration filenames are portable session IDs. The atomic writer's
 * unpublished temporary files are the only allowed dot entries. */
static int compare_ids(const void *a, const void *b) { return strcmp(a, b); }

static cog_result_t read_ids(int dir, session_id_t **out, size_t *count)
{
    int fd = openat(dir, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return COG_ERROR_IO;
    DIR *listing = fdopendir(fd);
    if (!listing) { close(fd); return COG_ERROR_IO; }
    session_id_t *ids = NULL;
    size_t n = 0U, capacity = 0U, visited = 0U;
    cog_result_t rc = COG_OK;
    for (;;) {
        errno = 0;
        struct dirent *e = readdir(listing);
        if (!e) { if (errno) rc = COG_ERROR_IO; break; }
        if (++visited > 2U * ENDPOINT_LIMIT + 2U) { rc = COG_ERROR_LIMIT; break; }
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") || !strncmp(e->d_name, ".tmp-", 5U))
            continue;
        if (!project_valid_id(e->d_name, COG_PROJECT_SESSION_ID_MAX + 1U)) {
            rc = COG_ERROR_INVALID_ARG; break;
        }
        if (n == ENDPOINT_LIMIT) { rc = COG_ERROR_LIMIT; break; }
        if (n == capacity) {
            capacity = capacity ? capacity * 2U : 8U;
            session_id_t *next = realloc(ids, capacity * sizeof(*ids));
            if (!next) { rc = COG_ERROR_NOMEM; break; }
            ids = next;
        }
        strcpy(ids[n++], e->d_name);
    }
    if (closedir(listing) < 0 && rc == COG_OK) rc = COG_ERROR_IO;
    if (rc == COG_OK) {
        if (n) qsort(ids, n, sizeof(*ids), compare_ids);
        *out = ids;
        *count = n;
    } else free(ids);
    return rc;
}

static cog_result_t publish_locked(cog_project_t *p, const char *id, const char *profile,
                                   const char *address, uint64_t incarnation)
{
    cog_project_session_t session;
    cog_result_t rc = project_binding_read_locked(p, id, &session);
    if (rc != COG_OK) return rc;
    struct stat cwd, socket_info;
    char path[COG_PROJECT_PATH_CAP];
    if (!getcwd(path, sizeof(path)) || strcmp(path, session.cwd) || stat(".", &cwd) < 0 ||
        (uint64_t)cwd.st_dev != session.cwd_device || (uint64_t)cwd.st_ino != session.cwd_inode)
        return COG_ERROR_DENIED;
    observation_t current = {.pid = getpid(), .uid = geteuid(), .incarnation = incarnation};
    if (!boot_id(current.boot) || !process_start(current.pid, &current.start)) return COG_ERROR_UNAVAILABLE;
    if (lstat(address, &socket_info) < 0 || !S_ISSOCK(socket_info.st_mode)) return COG_ERROR_NOT_FOUND;
    current.dev = (uint64_t)socket_info.st_dev;
    current.ino = (uint64_t)socket_info.st_ino;
    strcpy(current.address, address);
    strcpy(current.profile, profile);
    if (probe_peer(&current) != PEER_LIVE) return COG_ERROR_DENIED;
    int dir = -1;
    rc = registration_dir(p, true, &dir);
    if (rc != COG_OK) return rc;
    observation_t old;
    rc = read_record(dir, id, p->id, id, &old);
    if (rc == COG_ERROR_NOT_FOUND) {
        session_id_t *ids = NULL;
        size_t count = 0;
        rc = read_ids(dir, &ids, &count);
        free(ids);
        if (rc == COG_OK && count >= ENDPOINT_LIMIT) rc = COG_ERROR_LIMIT;
    } else if (rc == COG_OK) {
        if (old.incarnation == incarnation) {
            if (old.pid != current.pid || !same_process(&old) || old.dev != current.dev ||
                old.ino != current.ino || strcmp(old.address, address) || strcmp(old.profile, profile))
                rc = COG_ERROR_INVALID_STATE;
        } else if (probe_peer(&old) != PEER_STALE) {
            /* A full backlog or a resource failure grants no replacement. */
            rc = COG_ERROR_INVALID_STATE;
        }
    }
    if (rc == COG_OK) rc = write_record(dir, id, p->id, id, &current);
    close(dir);
    return rc;
}

cog_result_t cog_project_endpoint_publish(cog_project_t *p, const char *id,
                                          const char *profile, const char *address,
                                          uint64_t incarnation)
{
    if (!p || !id || !profile || !address) return COG_ERROR_NULL_PTR;
    if (!project_valid_id(id, COG_PROJECT_SESSION_ID_MAX + 1U) || !incarnation ||
        address[0] != '/' || strnlen(profile, COG_PROJECT_NAME_CAP) == COG_PROJECT_NAME_CAP)
        return COG_ERROR_INVALID_ARG;
    if (strnlen(address, sizeof(((struct sockaddr_un *)0)->sun_path)) ==
        sizeof(((struct sockaddr_un *)0)->sun_path)) return COG_ERROR_OVERFLOW;
    cog_result_t rc = project_lock(p, true);
    if (rc != COG_OK) return rc;
    return project_unlock(p, publish_locked(p, id, profile, address, incarnation));
}

cog_result_t cog_project_endpoint_retire(cog_project_t *p, const char *id, uint64_t incarnation)
{
    if (!p || !id) return COG_ERROR_NULL_PTR;
    if (!project_valid_id(id, COG_PROJECT_SESSION_ID_MAX + 1U) || !incarnation) return COG_ERROR_INVALID_ARG;
    cog_result_t rc = project_lock(p, true);
    if (rc != COG_OK) return rc;
    int dir = -1;
    observation_t old;
    rc = registration_dir(p, false, &dir);
    if (rc == COG_OK) rc = read_record(dir, id, p->id, id, &old);
    if (rc == COG_ERROR_NOT_FOUND) rc = COG_OK;
    else if (rc == COG_OK) {
        if (old.pid != getpid() || old.incarnation != incarnation || !same_process(&old)) rc = COG_ERROR_DENIED;
        else if (unlinkat(dir, id, 0) < 0) rc = COG_ERROR_IO;
        else if (fsync(dir) < 0) rc = COG_ERROR_INDETERMINATE;
    }
    if (dir >= 0) close(dir);
    return project_unlock(p, rc);
}

cog_result_t cog_project_endpoint_list(cog_project_t *p, cog_project_endpoint_t *rows,
                                       size_t capacity, size_t *count)
{
    if (!count) return COG_ERROR_NULL_PTR;
    *count = 0U;
    if (!p || (!rows && capacity)) return COG_ERROR_NULL_PTR;
    cog_result_t rc = project_lock(p, false);
    if (rc != COG_OK) return rc;
    int dir = -1;
    session_id_t *ids = NULL;
    size_t n = 0U;
    rc = registration_dir(p, false, &dir);
    if (rc == COG_ERROR_NOT_FOUND) rc = COG_OK;
    else if (rc == COG_OK) rc = read_ids(dir, &ids, &n);
    if (rc == COG_OK && rows && capacity < n) rc = COG_ERROR_OVERFLOW;
    if (rc == COG_OK && rows) {
        for (size_t i = 0U; i < n; ++i) {
            observation_t record;
            rc = read_record(dir, ids[i], p->id, ids[i], &record);
            if (rc != COG_OK) break;
            rc = project_binding_read_locked(p, ids[i], &rows[i].session);
            if (rc != COG_OK) break;
            rows[i].pid = record.pid;
            rows[i].incarnation = record.incarnation;
            strcpy(rows[i].profile, record.profile);
            strcpy(rows[i].address, record.address);
            strcpy(rows[i].transport, "unix");
            rows[i].state = probe_peer(&record) == PEER_LIVE ? COG_PROJECT_ENDPOINT_LIVE : COG_PROJECT_ENDPOINT_STALE;
        }
    }
    if (dir >= 0) close(dir);
    free(ids);
    rc = project_unlock(p, rc);
    if (rc == COG_OK || rc == COG_ERROR_OVERFLOW) *count = n;
    return rc;
}
