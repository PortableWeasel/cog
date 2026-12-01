/* Public C11 consumer for the provider-independent resolver fixture. */
#include <cog/project.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static cog_result_t admit(void *context, cog_project_path_kind_t kind, const char *path)
{
    const char *denied = getenv(kind == COG_PROJECT_METADATA_PATH ?
                                "PROJECT_TEST_DENY_METADATA" : "PROJECT_TEST_DENY_FOLDER");
    (void)context;
    if (!path || path[0] != '/') return COG_ERROR_INVALID_ARG;
    return denied && strcmp(denied, path) == 0 ? COG_ERROR_DENIED : COG_OK;
}

static const char *optional(const char *value)
{
    return strcmp(value, "-") == 0 ? NULL : value;
}

static cog_result_t list(cog_project_t *project)
{
    size_t count = 0;
    cog_result_t rc = cog_project_folder_list(project, NULL, 0, &count);
    if (rc != COG_OK || count == 0) return rc;
    cog_project_folder_t *rows = calloc(count, sizeof(*rows));
    if (!rows) return COG_ERROR_NOMEM;

    /* A short read reports the required count without changing any row. */
    size_t needed = 0;
    memset(rows, 0x55, count * sizeof(*rows));
    rc = cog_project_folder_list(project, rows, count - 1, &needed);
    if (rc != COG_ERROR_OVERFLOW || needed != count) {
        free(rows);
        return COG_ERROR_PROTOCOL;
    }
    const unsigned char *bytes = (const unsigned char *)rows;
    for (size_t i = 0; i < count * sizeof(*rows); ++i) {
        if (bytes[i] != 0x55U) {
            free(rows);
            return COG_ERROR_PROTOCOL;
        }
    }
    rc = cog_project_folder_list(project, rows, count, &needed);
    if (rc == COG_OK) {
        for (size_t i = 0; i < needed; ++i)
            printf("%s\t%s\t%s\n", rows[i].id, rows[i].name, rows[i].path);
    }
    free(rows);
    return rc;
}

static cog_result_t run(cog_project_t *project, int argc, char **argv)
{
    const char *command = argv[0];
    if (argc == 1 && !strcmp(command, "info")) {
        cog_project_info_t info = {0};
        cog_result_t rc = cog_project_info(project, &info);
        if (rc == COG_OK)
            printf("%u\t%s\t%s\t%s\t%s\n", info.version, info.id, info.path,
                   info.default_folder, info.default_profile);
        return rc;
    }
    if (argc == 1 && !strcmp(command, "list")) return list(project);
    if (argc == 4 && !strcmp(command, "add")) {
        cog_project_folder_t folder = {0};
        if (strlen(argv[1]) >= sizeof(folder.id) || strlen(argv[2]) >= sizeof(folder.name) ||
            strlen(argv[3]) >= sizeof(folder.path)) return COG_ERROR_OVERFLOW;
        strcpy(folder.id, argv[1]);
        strcpy(folder.name, argv[2]);
        strcpy(folder.path, argv[3]);
        return cog_project_folder_add(project, &folder);
    }
    if (argc == 3 && !strcmp(command, "defaults"))
        return cog_project_set_defaults(project, optional(argv[1]), optional(argv[2]));
    if (argc == 2 && !strcmp(command, "remove"))
        return cog_project_folder_remove(project, argv[1]);
    if (argc == 2 && !strcmp(command, "resolve")) {
        char cwd[COG_PROJECT_PATH_CAP];
        cog_result_t rc = cog_project_folder_resolve(project, optional(argv[1]), cwd, sizeof(cwd));
        if (rc == COG_OK) puts(cwd);
        return rc;
    }
    return COG_ERROR_INVALID_ARG;
}

int main(int argc, char **argv)
{
    if (argc < 4) return 2;
    cog_project_t *project = NULL;
    cog_result_t rc = cog_project_open(&project, optional(argv[2]), !strcmp(argv[1], "create"),
                                       getenv("PROJECT_TEST_SEED"), admit, NULL);
    /* Hold this handle while the driver relocates state or readies other writers. */
    if (rc == COG_OK && getenv("PROJECT_TEST_WAIT")) {
        puts("opened");
        fflush(stdout);
        if (getchar() == EOF) rc = COG_ERROR_IO;
    }
    if (rc == COG_OK) rc = run(project, argc - 3, argv + 3);
    cog_project_close(project);
    if (rc != COG_OK) fprintf(stderr, "Cog result %d\n", (int)rc);
    return rc == COG_OK ? 0 : 1;
}
