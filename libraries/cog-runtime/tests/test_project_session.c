#define _XOPEN_SOURCE 700
#include <cog/project.h>
#include "project_binding.h"
#include <assert.h>
#include <ftw.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

static cog_result_t admit(void *ctx, cog_project_path_kind_t kind, const char *path)
{
    (void)ctx;
    (void)kind;
    return path[0] == '/' ? COG_OK : COG_ERROR_DENIED;
}

static int remove_entry(const char *path, const struct stat *st, int type, struct FTW *ftw)
{
    (void)st;
    (void)type;
    (void)ftw;
    return remove(path);
}

static void child_path(char *out, size_t size, const char *dir, const char *file)
{
    int length = snprintf(out, size, "%s/%s", dir, file);
    assert(length > 0 && (size_t)length < size);
}

static void add_folder(cog_project_t *p, const char *root, const char *name)
{
    cog_project_folder_t f = {0};
    strcpy(f.id, name);
    strcpy(f.name, name);
    child_path(f.path, sizeof(f.path), root, name);
    assert(mkdir(f.path, 0700) == 0);
    assert(cog_project_folder_add(p, &f) == COG_OK);
}

static void socket_check(cog_project_t *p, const char *id, bool worker, char *path)
{
    assert(cog_project_socket_path(p, id, worker, path, COG_PROJECT_PATH_CAP) == COG_OK);
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    assert(strlen(path) < sizeof(addr.sun_path));
    strcpy(addr.sun_path, path);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(fd >= 0);
    assert(bind(fd, (const struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(listen(fd, 1) == 0);
    assert(close(fd) == 0);
    assert(unlink(path) == 0);
}

int main(void)
{
    char root[] = "/tmp/cog-proj-XXXXXX";
    assert(mkdtemp(root));
    char project_path[COG_PROJECT_PATH_CAP], old[COG_PROJECT_PATH_CAP];
    /* Exercise fallback socket derivation by using a long metadata path and
     * a private host runtime root. */
    child_path(project_path, sizeof(project_path), root,
               "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.cog");
    assert(setenv("XDG_RUNTIME_DIR", root, 1) == 0);
    cog_project_t *p = NULL;
    assert(cog_project_open(&p, project_path, true, NULL, admit, NULL) == COG_OK);
    add_folder(p, root, "main");
    add_folder(p, root, "feature");
    assert(cog_project_set_defaults(p, "main", NULL) == COG_OK);
    cog_project_session_t first, second;
    assert(cog_project_session_prepare(p, "one", NULL, false, &first) == COG_OK);
    assert(!strcmp(first.folder_id, "main") && !strcmp(first.folder_name, "main"));
    struct stat st;
    assert(stat(first.cwd, &st) == 0 && first.cwd_device == (uint64_t)st.st_dev &&
           first.cwd_inode == (uint64_t)st.st_ino);
    assert(stat(first.store, &st) == 0 && S_ISDIR(st.st_mode) && !(st.st_mode & 077U));
    assert(cog_project_session_prepare(p, "one", NULL, false, &second) == COG_OK);
    assert(!strcmp(first.store, second.store));
    assert(cog_project_set_defaults(p, "feature", NULL) == COG_OK);
    assert(cog_project_session_prepare(p, "one", NULL, true, &second) == COG_OK);
    assert(!strcmp(first.cwd, second.cwd));
    assert(cog_project_session_prepare(p, "one", "feature", true, &second) == COG_ERROR_DENIED);
    assert(cog_project_session_prepare(p, "one", NULL, false, &second) == COG_ERROR_DENIED);
    assert(cog_project_session_prepare(p, NULL, NULL, false, &second) == COG_OK);
    assert(!strcmp(second.folder_id, "feature") && strcmp(first.store, second.store));
    assert(cog_project_session_prepare(p, "../", NULL, false, &second) == COG_ERROR_INVALID_ARG);
    assert(cog_project_session_prepare(p, "absent", NULL, true, &second) == COG_ERROR_NOT_FOUND);
    char ui[COG_PROJECT_PATH_CAP], worker[COG_PROJECT_PATH_CAP];
    socket_check(p, "one", false, ui);
    socket_check(p, "one", true, worker);
    assert(strncmp(ui, project_path, strlen(project_path)) && strcmp(ui, worker));
    assert(cog_project_socket_path(p, "one", false, ui, 2U) == COG_ERROR_OVERFLOW);

    child_path(old, sizeof(old), root, "old");
    assert(rename(first.cwd, old) == 0);
    assert(mkdir(first.cwd, 0700) == 0);
    assert(cog_project_session_prepare(p, "one", NULL, true, &second) == COG_ERROR_DENIED);
    assert(rmdir(first.cwd) == 0);
    assert(cog_project_session_prepare(p, "one", NULL, true, &second) == COG_ERROR_NOT_FOUND);
    assert(project_lock(p, false) == COG_OK);
    assert(project_binding_read_locked(p, "one", &second) == COG_OK);
    assert(project_unlock(p, COG_OK) == COG_OK);
    assert(!strcmp(first.cwd, second.cwd));
    assert(rename(old, first.cwd) == 0);
    assert(rmdir(first.store) == 0);
    assert(cog_project_session_prepare(p, "one", NULL, true, &second) == COG_ERROR_NOT_FOUND);
    assert(cog_project_session_prepare(p, "one", "main", false, &second) == COG_ERROR_NOT_FOUND);
    cog_project_close(p);
    assert(nftw(root, remove_entry, 16, FTW_DEPTH | FTW_PHYS) == 0);
    return 0;
}
