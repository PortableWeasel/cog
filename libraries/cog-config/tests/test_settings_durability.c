#define _POSIX_C_SOURCE 200809L
#include <cog/settings.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
        exit(EXIT_FAILURE); \
    } \
} while (0)

static enum { NONE, REGULAR, DIRECTORY } fail_next_sync;
int __real_fsync(int fd);
int __wrap_fsync(int fd);
int __wrap_fsync(int fd)
{
    if (fail_next_sync != NONE) {
        struct stat status;
        CHECK(fstat(fd, &status) == 0);
        if ((fail_next_sync == REGULAR && S_ISREG(status.st_mode)) ||
            (fail_next_sync == DIRECTORY && S_ISDIR(status.st_mode))) {
            fail_next_sync = NONE;
            errno = EIO;
            return -1;
        }
    }
    return __real_fsync(fd);
}

static const char key[] = "prompts.operator.file";

static void expect_committed(const char *directory, const char *expected)
{
    cog_config_tree_t *tree = NULL;
    cog_config_txn_t *read = NULL;
    const char *actual = NULL;
    CHECK(cog_settings_load_committed(directory, &tree) == COG_OK);
    CHECK(cog_config_begin(tree, &read) == COG_OK);
    CHECK(cog_config_get(read, key, &actual) == COG_OK);
    CHECK(strcmp(actual, expected) == 0);
    cog_config_tree_free(tree);
}

int main(void)
{
    char directory[] = "settings-durability-XXXXXX";
    CHECK(mkdtemp(directory) != NULL);
    cog_settings_t *editor = NULL;
    CHECK(cog_settings_open(&editor, directory, "operator") == COG_OK);
    CHECK(cog_settings_set(editor, key, "original.md") == COG_OK);
    CHECK(cog_settings_commit(editor) == COG_OK);
    CHECK(cog_settings_set(editor, key, "replacement.md") == COG_OK);

    fail_next_sync = REGULAR;
    CHECK(cog_settings_commit(editor) == COG_ERROR_IO);
    CHECK(fail_next_sync == NONE);
    expect_committed(directory, "original.md");
    cog_settings_close(editor);

    const char *candidate = NULL;
    CHECK(cog_settings_open(&editor, directory, "operator") == COG_OK);
    CHECK(cog_settings_get(editor, key, &candidate) == COG_OK);
    CHECK(strcmp(candidate, "replacement.md") == 0);
    CHECK(cog_settings_commit(editor) == COG_OK);
    expect_committed(directory, "replacement.md");
    CHECK(cog_settings_set(editor, key, "after-rename.md") == COG_OK);

    fail_next_sync = DIRECTORY;
    CHECK(cog_settings_commit(editor) == COG_ERROR_INDETERMINATE);
    CHECK(fail_next_sync == NONE);
    CHECK(cog_settings_commit(editor) == COG_ERROR_INVALID_STATE);
    expect_committed(directory, "after-rename.md");
    cog_settings_close(editor);

    CHECK(cog_settings_open(&editor, directory, "operator") == COG_OK);
    CHECK(cog_settings_commit(editor) == COG_ERROR_AGAIN);
    CHECK(cog_settings_revert(editor) == COG_OK);
    CHECK(cog_settings_get(editor, key, &candidate) == COG_OK);
    CHECK(strcmp(candidate, "after-rename.md") == 0);
    cog_settings_close(editor);

    int fd = open(directory, O_DIRECTORY | O_CLOEXEC);
    CHECK(fd >= 0);
    CHECK(unlinkat(fd, "settings.conf", 0) == 0);
    CHECK(unlinkat(fd, ".settings.lock", 0) == 0);
    CHECK(close(fd) == 0);
    CHECK(rmdir(directory) == 0);
    return EXIT_SUCCESS;
}
