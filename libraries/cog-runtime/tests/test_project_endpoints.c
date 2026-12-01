#define _XOPEN_SOURCE 700
#include <cog/project.h>
#include <assert.h>
#include <ftw.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

typedef struct server {
    pid_t pid;
    int control;
} server_t;

static cog_result_t admit(void *ctx, cog_project_path_kind_t kind, const char *path)
{
    (void)ctx; (void)kind;
    return path[0] == '/' ? COG_OK : COG_ERROR_DENIED;
}

static int remove_entry(const char *path, const struct stat *st, int type, struct FTW *ftw)
{
    (void)st; (void)type; (void)ftw;
    return remove(path);
}

static int listen_at(const char *path)
{
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    strcpy(addr.sun_path, path);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(fd >= 0);
    assert(bind(fd, (const struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(listen(fd, 32) == 0);
    return fd;
}

static server_t start_server(const char *project, const char *cwd, const char *id,
                             const char *address, uint64_t token)
{
    int ready[2], control[2];
    assert(pipe(ready) == 0 && pipe(control) == 0);
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        close(ready[0]);
        close(control[1]);
        assert(chdir(cwd) == 0);
        cog_project_t *p;
        assert(cog_project_open(&p, project, false, NULL, admit, NULL) == COG_OK);
        int fd = listen_at(address);
        assert(cog_project_endpoint_publish(p, id, "local-vllm", address, token) == COG_OK);
        assert(write(ready[1], "y", 1U) == 1);
        char action;
        assert(read(control[0], &action, 1U) == 1);
        if (action == 'r') assert(cog_project_endpoint_retire(p, id, token) == COG_OK);
        if (action == 'o') assert(cog_project_endpoint_retire(p, id, token) == COG_ERROR_DENIED);
        cog_project_close(p);
        close(fd);
        _exit(0);
    }
    close(ready[1]);
    close(control[0]);
    char signal;
    assert(read(ready[0], &signal, 1U) == 1 && signal == 'y');
    close(ready[0]);
    return (server_t){.pid = pid, .control = control[1]};
}

static void stop_server(server_t s, char action)
{
    assert(write(s.control, &action, 1U) == 1);
    close(s.control);
    int status;
    assert(waitpid(s.pid, &status, 0) == s.pid && WIFEXITED(status) && !WEXITSTATUS(status));
}

static void mismatch_start_tick(const char *project)
{
    /* Keep the live socket/PID intact and replace its recorded start tick to
     * reproduce the kernel evidence difference after numeric PID reuse. */
    char name[512], source[2048];
    int n = snprintf(name, sizeof(name), "%s/sockets/registrations/b", project);
    assert(n > 0 && (size_t)n < sizeof(name));
    FILE *file = fopen(name, "r+");
    assert(file);
    size_t size = fread(source, 1U, sizeof(source) - 1U, file);
    assert(size && !ferror(file));
    source[size] = '\0';
    char *start = strstr(source, "\"start\":");
    assert(start);
    start += strlen("\"start\":");
    assert(*start >= '0' && *start <= '9');
    *start = *start == '9' ? '8' : '9';
    rewind(file);
    assert(fwrite(source, 1U, size, file) == size && fclose(file) == 0);
}

int main(void)
{
    char root[] = "/tmp/cog-endpoints-XXXXXX";
    assert(mkdtemp(root));
    char project[256], first[256], second[256], replacement[256];
    assert(snprintf(project, sizeof(project), "%s/ws", root) > 0);
    assert(snprintf(first, sizeof(first), "%s/first.sock", root) > 0);
    assert(snprintf(second, sizeof(second), "%s/second.sock", root) > 0);
    assert(snprintf(replacement, sizeof(replacement), "%s/restart.sock", root) > 0);
    cog_project_t *p;
    assert(cog_project_open(&p, project, true, NULL, admit, NULL) == COG_OK);
    cog_project_folder_t folder = {.id = "main", .name = "Primary"};
    strcpy(folder.path, root);
    assert(cog_project_folder_add(p, &folder) == COG_OK);
    cog_project_session_t binding;
    assert(cog_project_session_prepare(p, "a", "main", false, &binding) == COG_OK);
    assert(cog_project_session_prepare(p, "b", "main", false, &binding) == COG_OK);
    size_t count = 99;
    assert(cog_project_endpoint_list(p, NULL, 0U, &count) == COG_OK && !count);

    server_t a = start_server(project, root, "a", first, 11);
    server_t b = start_server(project, root, "b", second, 22);
    assert(cog_project_endpoint_list(p, NULL, 0U, &count) == COG_OK && count == 2U);
    cog_project_endpoint_t rows[2] = {0};
    rows[0].pid = -1;
    assert(cog_project_endpoint_list(p, rows, 1U, &count) == COG_ERROR_OVERFLOW &&
           count == 2U && rows[0].pid == -1);
    assert(cog_project_endpoint_list(p, rows, 2U, &count) == COG_OK && count == 2U);
    assert(rows[0].state == COG_PROJECT_ENDPOINT_LIVE && rows[0].pid == a.pid &&
           !strcmp(rows[0].session.session_id, "a") && !strcmp(rows[0].address, first));
    assert(rows[1].state == COG_PROJECT_ENDPOINT_LIVE && rows[1].pid == b.pid &&
           rows[1].incarnation == 22 && !strcmp(rows[1].transport, "unix") &&
           !strcmp(rows[1].profile, "local-vllm") && !strcmp(rows[1].session.cwd, root));
    /* Being able to discover an incarnation does not confer ownership. */
    assert(cog_project_endpoint_retire(p, "a", rows[0].incarnation) == COG_ERROR_DENIED);
    assert(chdir(root) == 0);
    assert(cog_project_endpoint_publish(p, "a", "local-vllm", first, 33) == COG_ERROR_DENIED);
    char too_long[256];
    memset(too_long, 'a', sizeof(too_long));
    too_long[0] = '/';
    too_long[sizeof(too_long) - 1U] = '\0';
    assert(cog_project_endpoint_publish(p, "a", "local-vllm", too_long, 33) == COG_ERROR_OVERFLOW);
    mismatch_start_tick(project);
    assert(cog_project_endpoint_list(p, rows, 2U, &count) == COG_OK &&
           rows[1].state == COG_PROJECT_ENDPOINT_STALE);
    stop_server(b, 'x');

    assert(unlink(first) == 0);
    assert(cog_project_endpoint_list(p, rows, 2U, &count) == COG_OK &&
           rows[0].state == COG_PROJECT_ENDPOINT_STALE);
    server_t again = start_server(project, root, "a", replacement, 33);
    stop_server(a, 'o');
    assert(cog_project_endpoint_list(p, rows, 2U, &count) == COG_OK &&
           rows[0].state == COG_PROJECT_ENDPOINT_LIVE && rows[0].pid == again.pid &&
           rows[0].incarnation == 33 && !strcmp(rows[0].address, replacement));
    stop_server(again, 'r');
    assert(cog_project_endpoint_list(p, rows, 2U, &count) == COG_OK && count == 1U &&
           !strcmp(rows[0].session.session_id, "b") && rows[0].state == COG_PROJECT_ENDPOINT_STALE);
    cog_project_close(p);
    assert(chdir("/") == 0);
    assert(nftw(root, remove_entry, 16, FTW_DEPTH | FTW_PHYS) == 0);
    return 0;
}
