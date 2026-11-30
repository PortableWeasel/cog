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

static bool fail_next_begin;
cog_result_t __real_cog_config_begin(cog_config_tree_t *tree, cog_config_txn_t **out);
cog_result_t __wrap_cog_config_begin(cog_config_tree_t *tree, cog_config_txn_t **out);
cog_result_t __wrap_cog_config_begin(cog_config_tree_t *tree, cog_config_txn_t **out)
{
    if (fail_next_begin) {
        fail_next_begin = false;
        *out = NULL;
        return COG_ERROR_LIMIT;
    }
    return __real_cog_config_begin(tree, out);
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

static void expect_draft(cog_settings_t *editor, const char *path, const char *expected)
{
    const char *value = NULL;
    if (!expected) {
        CHECK(cog_settings_get(editor, path, &value) == COG_ERROR_NOT_FOUND);
        return;
    }
    CHECK(cog_settings_get(editor, path, &value) == COG_OK);
    CHECK(strcmp(value, expected) == 0);
}

static void test_batch_stage(const char *directory)
{
    static const char other[] = "prompts.secondary.file";
    static const cog_settings_assignment_t invalid[] = {
        {key, "rejected.md"}, {"prompts.secondary.unknown", "bad"}
    };
    static const cog_settings_assignment_t empty[] = {
        {key, "rejected.md"}, {other, ""}
    };
    static const cog_settings_assignment_t missing[] = {
        {key, "rejected.md"}, {other, NULL}
    };
    static const cog_settings_assignment_t valid[] = {
        {key, "first.md"}, {other, "secondary.md"}, {key, "batch.md"}
    };

    cog_settings_t *editor = NULL;
    CHECK(cog_settings_open(&editor, directory, "operator") == COG_OK);
    CHECK(cog_settings_set_many(editor, NULL, 0) == COG_OK);
    CHECK(cog_settings_commit(editor) == COG_OK);
    expect_committed(directory, "after-rename.md");
    CHECK(cog_settings_set(editor, key, "prior.md") == COG_OK);

    const char *prior = NULL;
    CHECK(cog_settings_get(editor, key, &prior) == COG_OK);
    CHECK(cog_settings_set_many(editor, invalid, 2) == COG_ERROR_INVALID_ARG);
    CHECK(strcmp(cog_settings_invalid_field(editor), invalid[1].path) == 0);
    CHECK(strcmp(prior, "prior.md") == 0);
    CHECK(cog_settings_set_many(editor, empty, 2) == COG_ERROR_INVALID_ARG);
    CHECK(strcmp(cog_settings_invalid_field(editor), other) == 0);
    CHECK(cog_settings_set_many(editor, missing, 2) == COG_ERROR_NULL_PTR);
    CHECK(strcmp(cog_settings_invalid_field(editor), other) == 0);
    expect_draft(editor, other, NULL);

    fail_next_begin = true;
    CHECK(cog_settings_set_many(editor, valid, 3) == COG_ERROR_LIMIT);
    CHECK(!fail_next_begin);
    CHECK(!*cog_settings_invalid_field(editor));
    expect_draft(editor, key, "prior.md");
    expect_draft(editor, other, NULL);

    fail_next_sync = REGULAR;
    CHECK(cog_settings_set_many(editor, valid, 3) == COG_ERROR_IO);
    CHECK(fail_next_sync == NONE);
    expect_draft(editor, key, "prior.md");
    expect_draft(editor, other, NULL);
    cog_settings_close(editor);

    CHECK(cog_settings_open(&editor, directory, "operator") == COG_OK);
    expect_draft(editor, key, "prior.md");
    expect_draft(editor, other, NULL);
    CHECK(cog_settings_set_many(editor, valid, 3) == COG_OK);
    expect_draft(editor, key, "batch.md");
    expect_draft(editor, other, "secondary.md");
    expect_committed(directory, "after-rename.md");
    cog_settings_close(editor);

    CHECK(cog_settings_open(&editor, directory, "operator") == COG_OK);
    expect_draft(editor, key, "batch.md");
    expect_draft(editor, other, "secondary.md");
    CHECK(cog_settings_commit(editor) == COG_OK);
    expect_committed(directory, "batch.md");
    cog_settings_close(editor);

    CHECK(cog_settings_open(&editor, directory, "observer") == COG_OK);
    expect_draft(editor, key, "batch.md");
    expect_draft(editor, other, "secondary.md");
    cog_settings_close(editor);

    CHECK(cog_settings_open(&editor, directory, "operator") == COG_OK);
    const cog_settings_assignment_t after_sync[] = {
        {key, "uncertain.md"}, {other, "uncertain-secondary.md"}
    };
    fail_next_sync = DIRECTORY;
    CHECK(cog_settings_set_many(editor, after_sync, 2) == COG_ERROR_INDETERMINATE);
    CHECK(fail_next_sync == NONE);
    CHECK(cog_settings_set_many(editor, valid, 3) == COG_ERROR_INVALID_STATE);
    cog_settings_close(editor);

    CHECK(cog_settings_open(&editor, directory, "operator") == COG_OK);
    expect_draft(editor, key, "uncertain.md");
    expect_draft(editor, other, "uncertain-secondary.md");
    expect_committed(directory, "batch.md");
    CHECK(cog_settings_revert(editor) == COG_OK);
    expect_draft(editor, key, "batch.md");
    expect_draft(editor, other, "secondary.md");
    cog_settings_close(editor);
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

    test_batch_stage(directory);

    int fd = open(directory, O_DIRECTORY | O_CLOEXEC);
    CHECK(fd >= 0);
    CHECK(unlinkat(fd, "settings.conf", 0) == 0);
    CHECK(unlinkat(fd, ".settings.lock", 0) == 0);
    CHECK(close(fd) == 0);
    CHECK(rmdir(directory) == 0);
    return EXIT_SUCCESS;
}
