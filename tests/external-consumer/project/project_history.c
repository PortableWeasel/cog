/* Storage-level integration through the public SDK, with no provider activity. */
#define _XOPEN_SOURCE 700
#include <cog/project.h>

#include <assert.h>
#include <ftw.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

static cog_result_t admit(void *ctx, cog_project_path_kind_t kind, const char *path)
{
    (void)kind;
    const char *root = ctx;
    size_t n = strlen(root);
    return !strncmp(root, path, n) && (path[n] == '/' || !path[n]) ? COG_OK : COG_ERROR_DENIED;
}

typedef struct fixture {
    char root[COG_PROJECT_PATH_CAP];
    char metadata[COG_PROJECT_PATH_CAP];
    cog_project_t *project;
    cog_project_session_t first, second;
    cog_session_t *conversation;
    cog_store_t *writer;
    cog_store_owner_guard_t *guard;
} fixture_t;

static void path_join(char *out, const char *a, const char *b)
{
    int n = snprintf(out, COG_PROJECT_PATH_CAP, "%s/%s", a, b);
    assert(n >= 0 && (size_t)n < COG_PROJECT_PATH_CAP);
}

static cog_store_t *store(const char *path, bool guarded)
{
    cog_store_t *s = NULL;
    assert(cog_store_new(&s, &(cog_store_config_t){.base_dir = path, .require_owner = guarded,
                        .max_record_bytes = 1024U * 1024U}) == COG_OK);
    return s;
}

static cog_session_t *conversation(const char *id)
{
    cog_session_t *s = NULL;
    assert(cog_session_new(&s, &(cog_session_config_t){.id = id, .max_nodes = 16U,
                             .max_payload_bytes = 65536U}) == COG_OK);
    return s;
}

static void append(cog_session_t *s, const char *text)
{
    cog_message_t message = {.role = COG_MESSAGE_ROLE_USER, .content = text, .content_len = strlen(text)};
    assert(cog_session_append(s, &message, NULL) == COG_OK);
}

static void commit_one(const cog_project_session_t *binding, const char *marker)
{
    cog_store_t *s = store(binding->store, false);
    cog_session_t *tree = conversation(binding->session_id);
    append(tree, marker);
    assert(cog_store_save(s, tree) == COG_OK);
    cog_session_free(tree);
    cog_store_free(s);
}

static void start(fixture_t *f)
{
    char relative[] = "history-test-XXXXXX";
    assert(mkdtemp(relative) && realpath(relative, f->root));
    path_join(f->metadata, f->root, "metadata");
    assert(cog_project_open(&f->project, f->metadata, true, NULL, admit, f->root) == COG_OK);
    cog_project_folder_t main = {.id = "main", .name = "Main"};
    cog_project_folder_t feature = {.id = "feature", .name = "Feature"};
    path_join(main.path, f->root, "main");
    path_join(feature.path, f->root, "feature");
    assert(!mkdir(main.path, 0700) && !mkdir(feature.path, 0700));
    assert(cog_project_folder_add(f->project, &main) == COG_OK);
    assert(cog_project_folder_add(f->project, &feature) == COG_OK);
    assert(cog_project_session_prepare(f->project, "one", "main", false, &f->first) == COG_OK);
    assert(cog_project_session_prepare(f->project, "two", "feature", false, &f->second) == COG_OK);
    f->writer = store(f->first.store, true);
    f->conversation = conversation("one");
    cog_store_owner_t owner = {.epoch = 1U, .instance_id = 17U};
    assert(cog_store_owner_compare_exchange(f->writer, "one", (cog_store_owner_t){0}, owner,
                                            (cog_store_checkpoint_t){0}) == COG_OK);
    assert(cog_store_owner_acquire(f->writer, "one", owner, &f->guard) == COG_OK);
}

static void rows(fixture_t *f, cog_project_history_entry_t out[2])
{
    size_t n;
    assert(cog_project_history_list(f->project, NULL, 0U, &n) == COG_OK && n == 2U);
    assert(cog_project_history_list(f->project, out, 2U, &n) == COG_OK && n == 2U);
    assert(!strcmp(out[0].session.session_id, "one") && !strcmp(out[1].session.session_id, "two"));
}

static cog_result_t visit_child(void *context, const cog_session_t *child, const cog_store_load_report_t *report)
{
    size_t *count = context;
    assert(!strcmp(cog_session_id(child), "linked.child"));
    assert(!strcmp(cog_session_parent_id(child), "one") && report->checkpoint_generation == 1U);
    ++*count;
    return COG_OK;
}

static cog_result_t visit_summary(void *context, const cog_project_history_summary_t *row)
{
    unsigned *seen = context;
    assert(row->generation == 1 && row->updated_ms > 0);
    if (!strcmp(row->id, "one")) {
        assert(!row->parent[0] && row->message_count == 1U);
        *seen |= 1U;
    } else if (!strcmp(row->id, "linked.child")) {
        assert(!strcmp(row->parent, "one") && row->message_count == 1U);
        *seen |= 2U;
    } else {
        assert(!strcmp(row->id, "grandchild") && !strcmp(row->parent, "linked.child"));
        assert(row->message_count == 2U);
        *seen |= 4U;
    }
    return COG_OK;
}

static void save_member(cog_store_t *s, const char *id, const char *parent)
{
    cog_session_t *child = conversation(id);
    assert(cog_session_set_parent(child, parent) == COG_OK);
    append(child, "first");
    append(child, "second");
    assert(cog_store_save(s, child) == COG_OK);
    cog_session_free(child);
}

static void check_children(fixture_t *f)
{
    cog_store_t *s = store(f->first.store, false);
    cog_session_t *child = conversation("linked.child");
    assert(cog_session_set_parent(child, "one") == COG_OK);
    append(child, "work");
    assert(cog_store_save(s, child) == COG_OK);
    cog_session_free(child);
    cog_store_free(s);
    size_t count = 0U;
    assert(cog_project_children_visit(f->project, "one", 3U, visit_child, &count) == COG_OK && count == 1U);
    assert(cog_project_children_visit(f->project, "one", 1U, visit_child, &count) == COG_ERROR_LIMIT && count == 1U);
    cog_store_load_report_t report;
    assert(cog_project_child_load(f->project, "one", "linked.child", &child, &report) == COG_OK);
    assert(!strcmp(cog_session_parent_id(child), "one"));
    cog_session_free(child);
    assert(cog_project_child_load(f->project, "two", "linked.child", &child, &report) == COG_ERROR_NOT_FOUND);
    assert(cog_project_child_load(f->project, "one", "delegated-child", &child, &report) == COG_ERROR_NOT_FOUND);
    assert(cog_project_child_load(f->project, "one", "one", &child, &report) == COG_ERROR_NOT_FOUND);
    assert(cog_project_child_load(f->project, "one", "../two", &child, &report) == COG_ERROR_INVALID_ARG);
    s = store(f->first.store, false);
    save_member(s, "grandchild", "linked.child");
    save_member(s, "orphan", "missing-parent");
    save_member(s, "cycle-a", "cycle-b");
    save_member(s, "cycle-b", "cycle-a");
    uint64_t created, updated;
    assert(cog_store_history_times(s, "grandchild", 1U, &created, &updated) == COG_OK);
    uint64_t last_created = created, last_updated = updated;
    assert(cog_store_history_times(s, "grandchild", 2U, &created, &updated) == COG_ERROR_AGAIN);
    assert(created == last_created && updated == last_updated);
    cog_store_free(s);
    unsigned seen = 0;
    assert(cog_project_history_tree_visit(f->project, "one", 3U, visit_summary, &seen) == COG_ERROR_LIMIT);
    assert(!seen && cog_project_history_tree_visit(f->project, "one", 12U, visit_summary, &seen) == COG_OK);
    assert(seen == 7U);
    assert(cog_project_descendant_load(f->project, "one", "grandchild", &child, &report) == COG_OK);
    assert(!strcmp(cog_session_parent_id(child), "linked.child"));
    cog_session_free(child);
    assert(cog_project_child_load(f->project, "one", "grandchild", &child, &report) == COG_ERROR_NOT_FOUND);
    assert(cog_project_descendant_load(f->project, "one", "orphan", &child, &report) == COG_ERROR_NOT_FOUND);
    assert(cog_project_descendant_load(f->project, "one", "cycle-b", &child, &report) == COG_ERROR_NOT_FOUND);
    assert(cog_project_descendant_load(f->project, "two", "grandchild", &child, &report) == COG_ERROR_NOT_FOUND);

}

static void check_projection(fixture_t *f)
{
    size_t n;
    assert(cog_project_history_refresh(f->project, 2U) == COG_OK);
    assert(cog_project_history_list(f->project, NULL, 0U, &n) == COG_OK && !n);
    append(f->conversation, "committed one");
    assert(cog_store_save(f->writer, f->conversation) == COG_OK);
    assert(cog_store_stream_append(f->guard, 1U, 0U, "draft", 5U) == COG_OK);
    commit_one(&f->second, "committed two");
    cog_project_session_t child = f->first;
    strcpy(child.session_id, "delegated-child");
    commit_one(&child, "unrelated session in the same store");
    check_children(f);
    assert(cog_project_history_refresh(f->project, 2U) == COG_OK);
    cog_project_history_entry_t list[2];
    rows(f, list);
    assert(list[0].generation == 1U && list[1].generation == 1U);
    char index_path[COG_PROJECT_PATH_CAP];
    path_join(index_path, f->metadata, "history/index.json");
    struct stat before, after;
    assert(!stat(index_path, &before));
    assert(cog_project_history_refresh(f->project, 2U) == COG_OK);
    assert(!stat(index_path, &after) && after.st_ino == before.st_ino);
    assert(!strcmp(list[1].session.folder_name, "Feature"));
    assert(list[1].session.cwd_inode == f->second.cwd_inode);
    cog_project_history_entry_t untouched = {.generation = 99U};
    assert(cog_project_history_list(f->project, &untouched, 1U, &n) == COG_ERROR_OVERFLOW);
    assert(n == 2U && untouched.generation == 99U);
    cog_session_t *tree = NULL;
    cog_store_load_report_t report;
    assert(cog_project_history_load(f->project, "one", &tree, &report) == COG_OK);
    cog_session_snapshot_t view;
    assert(report.checkpoint_generation == 1U && cog_session_snapshot_view(tree, &view) == COG_OK);
    assert(view.node_count == 1U && !strcmp(view.nodes[0].content, "committed one"));
    append(f->conversation, "later");
    assert(cog_store_save(f->writer, f->conversation) == COG_OK);
    assert(cog_project_history_refresh(f->project, 1U) == COG_ERROR_LIMIT);
    rows(f, list);
    assert(list[0].generation == 1U);
    assert(cog_project_history_refresh(f->project, 2U) == COG_OK);
    rows(f, list);
    assert(list[0].generation == 2U && view.node_count == 1U);
    cog_session_free(tree);
    assert(cog_store_owner_release(f->guard) == COG_OK);
    cog_session_free(f->conversation);
    cog_store_free(f->writer);
}

static void child_status(pid_t pid)
{
    int status;
    assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
}

static void concurrent_refresh(fixture_t *f)
{
    pid_t children[2];
    for (size_t i = 0U; i < 2U; ++i) {
        children[i] = fork();
        assert(children[i] >= 0);
        if (!children[i]) {
            cog_project_t *p = NULL;
            assert(cog_project_open(&p, f->metadata, false, NULL, admit, f->root) == COG_OK);
            for (size_t j = 0; j < 4U; ++j) assert(cog_project_history_refresh(p, 2U) == COG_OK);
            cog_project_close(p);
            _exit(0);
        }
    }
    child_status(children[0]);
    child_status(children[1]);
    cog_project_history_entry_t list[2];
    rows(f, list);
}

static void unavailable_sources(fixture_t *f)
{
    char saved[COG_PROJECT_PATH_CAP], low[COG_PROJECT_PATH_CAP];
    path_join(saved, f->root, "saved-store");
    path_join(low, f->root, "low-generation-store");
    assert(!rename(f->first.store, saved));
    assert(cog_project_history_refresh(f->project, 2U) == COG_OK);
    assert(access(f->first.store, F_OK) < 0);
    cog_project_history_entry_t list[2];
    rows(f, list);
    assert(list[0].generation == 2U && list[0].state == COG_PROJECT_HISTORY_UNAVAILABLE);
    cog_session_t *tree = NULL;
    cog_store_load_report_t report = {.checkpoint_generation = 77U};
    assert(cog_project_history_load(f->project, "one", &tree, &report) == COG_ERROR_NOT_FOUND);
    assert(!tree && report.checkpoint_generation == 77U);
    commit_one(&f->first, "lower generation");
    assert(cog_project_history_refresh(f->project, 2U) == COG_OK);
    rows(f, list);
    assert(list[0].generation == 2U && list[0].state == COG_PROJECT_HISTORY_UNAVAILABLE);
    assert(cog_project_history_load(f->project, "one", &tree, &report) == COG_ERROR_INVALID_STATE);
    assert(!tree && report.checkpoint_generation == 77U);
    assert(!rename(f->first.store, low) && !rename(saved, f->first.store));
    assert(cog_project_folder_remove(f->project, "feature") == COG_OK && !rmdir(f->second.cwd));
    char binding[COG_PROJECT_PATH_CAP];
    path_join(binding, f->metadata, "sessions/two/binding.json");
    assert(!rename(binding, saved));
    assert(cog_project_history_refresh(f->project, 2U) == COG_OK);
    rows(f, list);
    assert(list[0].state == COG_PROJECT_HISTORY_CURRENT && list[1].state == COG_PROJECT_HISTORY_UNAVAILABLE);
    FILE *invalid = fopen(binding, "w");
    assert(invalid && fputs("{}", invalid) >= 0 && !fclose(invalid));
    assert(!chmod(binding, 0600));
    assert(cog_project_history_refresh(f->project, 2U) == COG_ERROR_INVALID_ARG);
    rows(f, list);
    assert(list[1].state == COG_PROJECT_HISTORY_UNAVAILABLE);
    assert(!rename(saved, binding));
    assert(cog_project_history_load(f->project, "two", &tree, &report) == COG_OK);
    cog_session_free(tree);
    assert(cog_project_history_refresh(f->project, 2U) == COG_OK);
    rows(f, list);
    assert(list[1].state == COG_PROJECT_HISTORY_CURRENT);
}

static void publication(fixture_t *f)
{
    char path[COG_PROJECT_PATH_CAP];
    path_join(path, f->metadata, "sessions/.new-1234567890abcdef1234567890abcdef");
    assert(!mkdir(path, 0700));
    cog_store_t *s = store(f->second.store, false);
    cog_session_t *tree = NULL;
    cog_store_load_report_t report;
    assert(cog_project_history_load(f->project, "two", &tree, &report) == COG_OK);
    append(tree, "later two");
    assert(cog_store_save(s, tree) == COG_OK);
    cog_store_free(s);
    cog_session_free(tree);

    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        cog_project_t *p = NULL;
        assert(cog_project_open(&p, f->metadata, false, NULL, admit, f->root) == COG_OK);
        assert(signal(SIGXFSZ, SIG_IGN) != SIG_ERR);
        assert(!setrlimit(RLIMIT_FSIZE, &(struct rlimit){0U, 0U}));
        assert(cog_project_history_refresh(p, 2U) == COG_ERROR_IO);
        cog_project_close(p);
        _exit(0);
    }
    child_status(pid);
    cog_project_history_entry_t list[2];
    rows(f, list);
    assert(list[1].generation == 1U);
    path_join(path, f->metadata, "history/index.json");
    assert(!unlink(path));
    assert(cog_project_history_refresh(f->project, 2U) == COG_OK);
    rows(f, list);
    assert(list[1].generation == 2U);
    char moved[COG_PROJECT_PATH_CAP];
    path_join(moved, f->root, "moved");
    cog_project_close(f->project);
    assert(!rename(f->metadata, moved));
    assert(cog_project_open(&f->project, moved, false, NULL, admit, f->root) == COG_OK);
    rows(f, list);
    path_join(path, moved, "sessions/two/store");
    assert(!strcmp(list[1].session.store, path));
    assert(cog_project_history_load(f->project, "two", &tree, &report) == COG_OK);
    assert(report.checkpoint_generation == 2U);
    cog_session_free(tree);

    path_join(path, moved, "history/index.json");
    FILE *invalid = fopen(path, "w");
    assert(invalid && fputs("{}", invalid) >= 0 && !fclose(invalid));
    assert(cog_project_history_refresh(f->project, 2U) == COG_ERROR_PROTOCOL);
    size_t count = 3U;
    assert(cog_project_history_list(f->project, list, 2U, &count) == COG_ERROR_PROTOCOL && !count);
    assert(!unlink(path) && cog_project_history_refresh(f->project, 2U) == COG_OK);
    rows(f, list);
}

static int remove_entry(const char *path, const struct stat *st, int type, struct FTW *walk)
{
    (void)st; (void)type; (void)walk;
    return remove(path);
}

int main(void)
{
    fixture_t f = {0};
    start(&f);
    check_projection(&f);
    concurrent_refresh(&f);
    unavailable_sources(&f);
    publication(&f);
    cog_project_close(f.project);
    assert(!nftw(f.root, remove_entry, 32, FTW_PHYS | FTW_DEPTH));
    return 0;
}
