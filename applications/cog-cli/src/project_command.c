#define _POSIX_C_SOURCE 200809L
#include "project_command.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

/* The local operator supplies the project. A supervising frontend can pin its
 * own admitted execution directory while the child re-reads the manifest. */
static cog_result_t admit(void *context, cog_project_path_kind_t kind, const char *path)
{
    const char *expected = context;
    if (kind == COG_PROJECT_FOLDER_PATH && expected && strcmp(path, expected))
        return COG_ERROR_DENIED;
    return COG_OK;
}

static const char usage[] =
    "Usage: cog project init (--project ABSOLUTE_PATH | --global-project)\n"
    "       cog project add (--project ABSOLUTE_PATH | --global-project)"
    " --folder ID --name LABEL --path DIRECTORY\n";

int cog_cli_project_command(int argc, char **argv)
{
    if (argc == 1 && (!strcmp(argv[0], "--help") || !strcmp(argv[0], "-h")))
        return fputs(usage, stdout) == EOF ? 1 : 0;
    bool init = argc > 0 && !strcmp(argv[0], "init");
    bool add = argc > 0 && !strcmp(argv[0], "add");
    bool global = false;
    const char *path = NULL, *folder_id = NULL, *label = NULL, *directory = NULL;
    if (!init && !add) goto invalid;
    for (int i = 1; i < argc; ++i) {
        const char *arg = argv[i];
        if (!strcmp(arg, "--global-project")) {
            if (global) goto invalid;
            global = true;
            continue;
        }
        const char **dest = NULL;
        if (!strcmp(arg, "--project")) dest = &path;
        else if (add && !strcmp(arg, "--folder")) dest = &folder_id;
        else if (add && !strcmp(arg, "--name")) dest = &label;
        else if (add && !strcmp(arg, "--path")) dest = &directory;
        if (!dest || *dest || i + 1 >= argc || !argv[i + 1][0]) goto invalid;
        *dest = argv[++i];
    }
    if (global == (path != NULL) || (path && path[0] != '/') ||
        (add && (!folder_id || !label || !directory))) goto invalid;
    cog_project_t *project = NULL;
    cog_result_t rc = cog_project_open(&project, path, init, NULL, admit, NULL);
    if (rc == COG_OK && add) {
        cog_project_folder_t folder = {0};
        if (strlen(folder_id) >= sizeof(folder.id) || strlen(label) >= sizeof(folder.name) ||
            strlen(directory) >= sizeof(folder.path)) rc = COG_ERROR_OVERFLOW;
        else {
            strcpy(folder.id, folder_id);
            strcpy(folder.name, label);
            strcpy(folder.path, directory);
            rc = cog_project_folder_add(project, &folder);
        }
    }
    if (rc == COG_OK && init) {
        cog_project_info_t info;
        rc = cog_project_info(project, &info);
        if (rc == COG_OK && printf("%s\t%s\n", info.id, info.path) < 0) rc = COG_ERROR_IO;
    }
    cog_project_close(project);
    if (rc == COG_OK) return 0;
    fprintf(stderr, "cog project: %s\n", cog_cli_result_name(rc));
    return 1;
invalid:
    fputs(usage, stderr);
    return 2;
}

static cog_result_t check_socket(const char *path)
{
    if (!path) return COG_OK;
    if (path[0] != '/') return COG_ERROR_INVALID_ARG;
    return strlen(path) < sizeof(((struct sockaddr_un *)0)->sun_path) ? COG_OK : COG_ERROR_OVERFLOW;
}

cog_result_t cog_cli_project_select(cog_cli_project_launch_t *launch, cog_cli_host_options_t *host)
{
    if (!host->project_path && !host->folder_id && !host->global_project) return COG_OK;
    cog_result_t rc = check_socket(host->runtime.ui_socket);
    if (rc == COG_OK) rc = check_socket(host->runtime.worker_socket);
    if (rc != COG_OK) return rc;
    bool fresh = host->application.session_action == COG_CLI_SESSION_NEW;
    bool global = host->project_path == NULL;
    char cwd[COG_PROJECT_PATH_CAP];
    const char *seed = NULL;
    if (global && fresh && !host->folder_id) {
        if (!getcwd(cwd, sizeof(cwd))) return errno == ERANGE ? COG_ERROR_OVERFLOW : COG_ERROR_IO;
        seed = cwd;
    }
    rc = cog_project_open(&launch->project, host->project_path, global && fresh,
                          seed, admit, getenv("COG_PROJECT_EXPECT_CWD"));
    if (rc == COG_OK) rc = cog_project_info(launch->project, &launch->info);
    if (rc != COG_OK) {
        fputs("cog-cli: could not open the selected project workspace\n", stderr);
        return rc;
    }
    if (!host->profile && launch->info.default_profile[0]) host->profile = launch->info.default_profile;
    /* The binding supplies these fields; global settings and environment
     * cannot change a project-aware launch to another store or tool scope. */
    host->application.explicit_options |=
        COG_CLI_OPT_WORKSPACE | COG_CLI_OPT_STORE_DIR | COG_CLI_OPT_STORE_MODE;
    return COG_OK;
}

cog_result_t cog_cli_project_enter(cog_cli_project_launch_t *launch, cog_cli_host_options_t *host,
                                   cog_cli_options_t *options)
{
    if (!launch->project) return COG_OK;
    bool resume = options->session_action == COG_CLI_SESSION_RESUME;
    const char *id = resume ? options->source_session_id : options->session_id;
    cog_project_session_t *s = &launch->binding;
    cog_result_t rc = cog_project_session_prepare(launch->project, id, host->folder_id, resume, s);
    if (rc != COG_OK) {
        fputs(rc == COG_ERROR_NOT_FOUND ? "cog-cli: project folder or saved session is missing\n" :
              "cog-cli: project session does not match its admitted folder or binding\n", stderr);
        return rc;
    }
    if (!host->runtime.ui_socket) {
        rc = cog_project_socket_path(launch->project, s->session_id, false,
                                     host->default_ui, sizeof(host->default_ui));
        if (rc != COG_OK) return rc;
        host->runtime.ui_socket = host->default_ui;
    }
    if (host->runtime.workers && !host->runtime.worker_socket) {
        rc = cog_project_socket_path(launch->project, s->session_id, true,
                                     host->default_worker, sizeof(host->default_worker));
        if (rc != COG_OK) return rc;
        host->runtime.worker_socket = host->default_worker;
    }
    int fd = open(s->cwd, O_DIRECTORY | O_NOFOLLOW | O_RDONLY | O_CLOEXEC);
    if (fd < 0) return COG_ERROR_NOT_FOUND;
    struct stat st;
    if (fstat(fd, &st) != 0) rc = COG_ERROR_IO;
    else if ((uint64_t)st.st_dev != s->cwd_device || (uint64_t)st.st_ino != s->cwd_inode)
        rc = COG_ERROR_DENIED;
    else if (fchdir(fd) != 0) rc = COG_ERROR_IO;
    if (close(fd) != 0 && rc == COG_OK) rc = COG_ERROR_IO;
    if (rc != COG_OK) return rc;
    options->store_dir = s->store;
    options->workspace_root = s->cwd;
    options->store_mode = COG_CLI_STORE_DURABLE;
    if (!resume) {
        options->working_directory = s->cwd;
        options->session_id = s->session_id;
    }
    return COG_OK;
}
