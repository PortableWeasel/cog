#ifndef COG_PROJECT_INTERNAL_H
#define COG_PROJECT_INTERNAL_H
#include <cog/project.h>
#include <sys/stat.h>

struct cog_project {
    int dir;
    char path[COG_PROJECT_PATH_CAP];
    char id[COG_PROJECT_ID_CAP];
    cog_project_admit_fn admit;
    void *context;
};

/* File operations take a pinned owner-controlled directory and a single,
 * internally generated filename. Locks are on the project directory inode. */
cog_result_t project_lock(cog_project_t *project, bool exclusive);
cog_result_t project_unlock(cog_project_t *project, cog_result_t result);
cog_result_t project_read_file(int dir, const char *name, size_t limit,
                               char **bytes, size_t *length);
cog_result_t project_replace_file(int dir, const char *name, const char *bytes, size_t length);
bool project_valid_id(const char *id, size_t capacity);
cog_result_t project_folder_lookup_locked(cog_project_t *project, const char *id,
                                          cog_project_folder_t *folder, char *cwd,
                                          struct stat *identity);
cog_result_t project_resolve_path(cog_project_t *project, const char *spelling,
                                  char *absolute, struct stat *identity);
cog_result_t project_metadata_dir(const char *path, bool create, bool parents,
                                  cog_project_admit_fn admit, void *context,
                                  char *absolute, int *out);
cog_result_t project_random_id(char id[COG_PROJECT_ID_CAP]);

#endif
