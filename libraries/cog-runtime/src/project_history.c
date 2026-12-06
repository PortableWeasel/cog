#define _POSIX_C_SOURCE 200809L
#include "project_binding.h"
#include "project_catalog.h"
#include <cog/session_pages.h>

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static bool unavailable(cog_result_t rc)
{
    return rc == COG_ERROR_NOT_FOUND || rc == COG_ERROR_AGAIN ||
           rc == COG_ERROR_IO || rc == COG_ERROR_DENIED;
}

static bool same_binding(const cog_project_session_t *a, const cog_project_session_t *b)
{
    return !strcmp(a->workspace_id, b->workspace_id) && !strcmp(a->session_id, b->session_id) &&
           !strcmp(a->folder_id, b->folder_id) && !strcmp(a->folder_name, b->folder_name) &&
           !strcmp(a->cwd, b->cwd) && a->cwd_device == b->cwd_device && a->cwd_inode == b->cwd_inode;
}

/* The stored prefix is ordered. Newly discovered rows are appended after it
 * until the scan completes, so concurrent source order never changes lookup. */
static cog_project_history_entry_t *find_cached(project_catalog_t *catalog, size_t prefix,
                                                 const char *id)
{
    size_t lo = 0U, hi = prefix;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2U;
        int order = strcmp(catalog->rows[mid].session.session_id, id);
        if (!order) return &catalog->rows[mid];
        if (order < 0) lo = mid + 1U;
        else hi = mid;
    }
    return NULL;
}

static cog_result_t open_store(int sessions, const char *id, int *out)
{
    int session = -1;
    cog_result_t rc = project_child_dir(sessions, id, false, &session);
    if (rc != COG_OK) return rc;
    rc = project_child_dir(session, "store", false, out);
    close(session);
    return rc;
}

static cog_result_t session_store(int sessions, const char *id, int *base, cog_store_t **store)
{
    cog_result_t rc = open_store(sessions, id, base);
    if (rc != COG_OK) return rc;
    /* Keep the admitted directory pinned while the store performs its own
     * no-follow opens. The final dot denotes that directory itself. */
    char path[64];
    int n = snprintf(path, sizeof(path), "/proc/self/fd/%d/.", *base);
    if (n < 0 || (size_t)n >= sizeof(path)) return COG_ERROR_OVERFLOW;
    return cog_store_new(store, &(cog_store_config_t){.base_dir = path});
}

static cog_result_t inspect(int sessions, const char *id, cog_session_t **out,
                            cog_store_load_report_t *report)
{
    int base = -1;
    cog_store_t *store = NULL;
    cog_result_t rc = session_store(sessions, id, &base, &store);
    char **ids = NULL;
    size_t count = 0U;
    /* A root and its delegated children can share one durable store. The
     * immutable project binding selects the root from that bounded list. */
    if (rc == COG_OK) rc = cog_store_history_list(store, 4096U, &ids, &count);
    if (rc == COG_OK) {
        bool present = false;
        for (size_t i = 0; i < count; ++i) {
            if (!strcmp(ids[i], id)) { present = true; break; }
        }
        if (!present) rc = COG_ERROR_NOT_FOUND;
    }
    if (rc == COG_OK) rc = cog_store_history_load(store, id, out, report);
    for (size_t i = 0; i < count; ++i) free(ids[i]);
    free(ids);
    cog_store_free(store);
    if (base >= 0) close(base);
    return rc;
}

static cog_result_t observe(cog_project_t *project, int sessions, const char *id,
                            project_catalog_t *catalog, size_t cached_count, bool *seen, bool *changed)
{
    cog_project_history_entry_t row = {0};
    cog_result_t rc = project_binding_read_locked(project, id, &row.session);
    if (rc != COG_OK) return unavailable(rc) ? COG_OK : rc;
    cog_project_history_entry_t *prior = find_cached(catalog, cached_count, id);
    if (prior && !same_binding(&prior->session, &row.session)) return COG_ERROR_PROTOCOL;
    cog_session_t *tree = NULL;
    cog_store_load_report_t report = {0};
    rc = inspect(sessions, id, &tree, &report);
    cog_session_free(tree);
    if (rc != COG_OK) return unavailable(rc) ? COG_OK : rc;
    row.generation = report.checkpoint_generation;
    row.state = COG_PROJECT_HISTORY_CURRENT;
    if (prior) {
        if (row.generation >= prior->generation) {
            seen[(size_t)(prior - catalog->rows)] = true;
            if (prior->state != row.state || prior->generation != row.generation) *changed = true;
            *prior = row;
        }
        return COG_OK;
    }
    rc = project_catalog_reserve(catalog, catalog->count + 1U);
    if (rc == COG_OK) {
        catalog->rows[catalog->count++] = row;
        *changed = true;
    }
    return rc;
}

static cog_result_t scan(cog_project_t *project, project_catalog_t *catalog, size_t max_sessions,
                         size_t cached_count, bool *seen, bool *changed)
{
    int sessions = -1;
    cog_result_t rc = project_child_dir(project->dir, "sessions", false, &sessions);
    if (rc == COG_ERROR_NOT_FOUND) return COG_OK;
    if (rc != COG_OK) return rc;
    DIR *dir = fdopendir(sessions);
    if (!dir) { close(sessions); return COG_ERROR_IO; }
    size_t inspected = 0U;
    while (rc == COG_OK) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            if (errno) rc = COG_ERROR_IO;
            break;
        }
        const char *id = entry->d_name;
        if (!strcmp(id, ".") || !strcmp(id, "..")) continue;
        /* An interrupted binding publication leaves a private temporary directory. */
        if (!strncmp(id, ".new-", 5U) && strlen(id) == 37U &&
            strspn(id + 5, "0123456789abcdef") == 32U) continue;
        if (!project_valid_id(id, COG_PROJECT_SESSION_ID_MAX + 1U)) { rc = COG_ERROR_PROTOCOL; break; }
        if (inspected == max_sessions) { rc = COG_ERROR_LIMIT; break; }
        ++inspected;
        rc = observe(project, sessions, id, catalog, cached_count, seen, changed);
    }
    if (closedir(dir) && rc == COG_OK) rc = COG_ERROR_IO;
    return rc;
}

cog_result_t cog_project_history_refresh(cog_project_t *project, size_t max_sessions)
{
    if (!project) return COG_ERROR_NULL_PTR;
    if (!max_sessions) return COG_ERROR_INVALID_ARG;
    cog_result_t rc = project_lock(project, true);
    if (rc != COG_OK) return rc;
    project_catalog_t catalog = {0};
    rc = project_catalog_read(project, &catalog);
    size_t cached_count = catalog.count;
    bool changed = !catalog.published;
    bool *seen = NULL;
    if (rc == COG_OK && cached_count && !(seen = calloc(cached_count, sizeof(*seen)))) rc = COG_ERROR_NOMEM;
    if (rc == COG_OK) rc = scan(project, &catalog, max_sessions, cached_count, seen, &changed);
    if (rc == COG_OK) {
        for (size_t i = 0; i < cached_count; ++i) {
            if (!seen[i] && catalog.rows[i].state == COG_PROJECT_HISTORY_CURRENT) {
                catalog.rows[i].state = COG_PROJECT_HISTORY_UNAVAILABLE;
                changed = true;
            }
        }
        if (changed) {
            if (catalog.count > 1U)
                qsort(catalog.rows, catalog.count, sizeof(*catalog.rows), project_history_compare);
            rc = project_catalog_write(project, &catalog);
        }
    }
    free(seen);
    free(catalog.rows);
    return project_unlock(project, rc);
}

cog_result_t cog_project_history_list(cog_project_t *project, cog_project_history_entry_t *rows,
                                      size_t capacity, size_t *count)
{
    if (!count) return COG_ERROR_NULL_PTR;
    *count = 0U;
    if (!project || (!rows && capacity)) return COG_ERROR_NULL_PTR;
    cog_result_t rc = project_lock(project, false);
    if (rc != COG_OK) return rc;
    project_catalog_t catalog = {0};
    rc = project_catalog_read(project, &catalog);
    rc = project_unlock(project, rc);
    if (rc == COG_OK) {
        *count = catalog.count;
        if (rows && capacity < catalog.count) rc = COG_ERROR_OVERFLOW;
        else if (rows && catalog.count) memcpy(rows, catalog.rows, catalog.count * sizeof(*rows));
    }
    free(catalog.rows);
    return rc;
}

cog_result_t cog_project_history_load(cog_project_t *project, const char *id,
                                      cog_session_t **out, cog_store_load_report_t *report)
{
    if (!out) return COG_ERROR_NULL_PTR;
    *out = NULL;
    if (!project || !id || !report) return COG_ERROR_NULL_PTR;
    if (!project_valid_id(id, COG_PROJECT_SESSION_ID_MAX + 1U)) return COG_ERROR_INVALID_ARG;
    cog_result_t rc = project_lock(project, false);
    if (rc != COG_OK) return rc;
    project_catalog_t catalog = {0};
    rc = project_catalog_read(project, &catalog);
    cog_project_session_t binding;
    if (rc == COG_OK) rc = project_binding_read_locked(project, id, &binding);
    cog_project_history_entry_t *prior = find_cached(&catalog, catalog.count, id);
    if (rc == COG_OK && prior && !same_binding(&prior->session, &binding)) rc = COG_ERROR_PROTOCOL;
    int sessions = -1;
    if (rc == COG_OK) rc = project_child_dir(project->dir, "sessions", false, &sessions);
    cog_session_t *tree = NULL;
    cog_store_load_report_t observed;
    if (rc == COG_OK) rc = inspect(sessions, id, &tree, &observed);
    if (sessions >= 0) close(sessions);
    if (rc == COG_OK && prior && observed.checkpoint_generation < prior->generation)
        rc = COG_ERROR_INVALID_STATE;
    free(catalog.rows);
    rc = project_unlock(project, rc);
    if (rc == COG_OK) { *out = tree; *report = observed; }
    else cog_session_free(tree);
    return rc;
}

/* Pin the store while the binding is locked. Inspection and callbacks may
 * take time and need only the immutable binding and its pinned directory. */
static cog_result_t bound_store(cog_project_t *project, const char *parent, int *base, cog_store_t **store)
{
    if (!project_valid_id(parent, COG_PROJECT_SESSION_ID_MAX + 1U)) return COG_ERROR_INVALID_ARG;
    cog_result_t rc = project_lock(project, false);
    if (rc != COG_OK) return rc;
    cog_project_session_t binding;
    int sessions = -1;
    rc = project_binding_read_locked(project, parent, &binding);
    if (rc == COG_OK) rc = project_child_dir(project->dir, "sessions", false, &sessions);
    if (rc == COG_OK) rc = session_store(sessions, binding.session_id, base, store);
    if (sessions >= 0) close(sessions);
    return project_unlock(project, rc);
}

static cog_result_t direct_child(cog_store_t *store, const char *parent, const char *id,
                                 cog_session_t **out, cog_store_load_report_t *report)
{
    if (!strcmp(parent, id)) return COG_ERROR_NOT_FOUND;
    cog_session_t *child = NULL;
    cog_store_load_report_t observed;
    cog_result_t rc = cog_store_history_load(store, id, &child, &observed);
    if (rc != COG_OK) return rc;
    const char *recorded = cog_session_parent_id(child);
    if (!recorded || strcmp(recorded, parent)) {
        cog_session_free(child);
        return COG_ERROR_NOT_FOUND;
    }
    *out = child;
    *report = observed;
    return COG_OK;
}

cog_result_t cog_project_children_visit(cog_project_t *project, const char *parent,
                                        size_t max_sessions, cog_project_child_visitor_t visitor,
                                        void *context)
{
    if (!project || !parent || !visitor) return COG_ERROR_NULL_PTR;
    if (!max_sessions) return COG_ERROR_INVALID_ARG;
    cog_store_t *store = NULL;
    int base = -1;
    cog_result_t rc = bound_store(project, parent, &base, &store);
    char **ids = NULL;
    size_t count = 0U;
    if (rc == COG_OK) rc = cog_store_history_list(store, max_sessions, &ids, &count);
    for (size_t i = 0U; rc == COG_OK && i < count; ++i) {
        cog_session_t *child = NULL;
        cog_store_load_report_t report;
        rc = direct_child(store, parent, ids[i], &child, &report);
        if (rc == COG_ERROR_NOT_FOUND) rc = COG_OK;
        else if (rc == COG_OK) rc = visitor(context, child, &report);
        cog_session_free(child);
    }
    for (size_t i = 0U; i < count; ++i) free(ids[i]);
    free(ids);
    cog_store_free(store);
    if (base >= 0) close(base);
    return rc;
}

cog_result_t cog_project_child_load(cog_project_t *project, const char *parent, const char *id,
                                    cog_session_t **out, cog_store_load_report_t *report)
{
    if (!out) return COG_ERROR_NULL_PTR;
    *out = NULL;
    if (!project || !parent || !id || !report) return COG_ERROR_NULL_PTR;
    cog_store_t *store = NULL;
    int base = -1;
    cog_result_t rc = bound_store(project, parent, &base, &store);
    if (rc == COG_OK) rc = direct_child(store, parent, id, out, report);
    cog_store_free(store);
    if (base >= 0) close(base);
    return rc;
}

static int compare_node_ids(const void *a, const void *b)
{
    uint64_t left = *(const uint64_t *)a, right = *(const uint64_t *)b;
    return (left > right) - (left < right);
}

/* Page compaction and restoring archived forks can expose the same logical
 * node more than once. Count each issued node found in the transcript once. */
static cog_result_t count_messages(cog_store_t *store, const cog_session_t *head,
                                   uint64_t generation, uint64_t *total)
{
    cog_store_checkpoint_t cursor = {.generation = generation};
    cog_session_snapshot_t view;
    cog_result_t rc = cog_session_snapshot_view(head, &view);
    if (rc != COG_OK) return rc;
    cog_session_t *archived = NULL;
    rc = cog_store_previous_page(store, cog_session_id(head), cursor, &archived, &cursor);
    if (rc == COG_ERROR_NOT_FOUND) { *total = view.node_count; return COG_OK; }
    if (rc != COG_OK) return rc;

    uint64_t *ids = NULL;
    size_t count = 0;
    const cog_session_t *session = head;
    while (rc == COG_OK) {
        rc = cog_session_snapshot_view(session, &view);
        if (rc != COG_OK) break;
        if (view.node_count > SIZE_MAX / sizeof(*ids) - count) { rc = COG_ERROR_OVERFLOW; break; }
        if (view.node_count) {
            uint64_t *grown = realloc(ids, (count + view.node_count) * sizeof(*ids));
            if (!grown) { rc = COG_ERROR_NOMEM; break; }
            ids = grown;
            for (size_t n = 0; n < view.node_count; ++n) ids[count++] = view.nodes[n].node_id;
        }
        if (session != head) {
            cog_session_free(archived);
            archived = NULL;
            rc = cog_store_previous_page(store, cog_session_id(head), cursor, &archived, &cursor);
        }
        session = archived;
    }
    cog_session_free(archived);
    if (rc == COG_ERROR_NOT_FOUND) {
        uint64_t distinct = count ? 1U : 0U;
        if (count > 1) qsort(ids, count, sizeof(*ids), compare_node_ids);
        for (size_t i = 1; i < count; ++i) if (ids[i] != ids[i - 1]) ++distinct;
        *total = distinct;
        rc = COG_OK;
    }
    free(ids);
    return rc;
}

struct history_member {
    cog_project_history_summary_t summary;
    size_t parent_index;
    enum { UNKNOWN, VISITING, MEMBER, UNRELATED } state;
};

static int compare_members(const void *left, const void *right)
{
    const struct history_member *a = left, *b = right;
    return strcmp(a->summary.id, b->summary.id);
}

/* Memoize reachability. Each parent edge is traversed at most twice;
 * revisiting a gray node identifies a cycle outside the bound root. */
static void resolve_members(struct history_member *rows, size_t count, const char *root)
{
    qsort(rows, count, sizeof(*rows), compare_members);
    for (size_t i = 0; i < count; ++i) {
        if (!strcmp(rows[i].summary.id, root)) { rows[i].state = MEMBER; continue; }
        struct history_member key = {0};
        strcpy(key.summary.id, rows[i].summary.parent);
        struct history_member *parent = bsearch(&key, rows, count, sizeof(*rows), compare_members);
        if (parent) rows[i].parent_index = (size_t)(parent - rows);
        else rows[i].state = UNRELATED;
    }
    for (size_t i = 0; i < count; ++i) {
        size_t j = i;
        while (rows[j].state == UNKNOWN) {
            rows[j].state = VISITING;
            j = rows[j].parent_index;
        }
        bool reachable = rows[j].state == MEMBER;
        for (j = i; rows[j].state == VISITING; j = rows[j].parent_index)
            rows[j].state = reachable ? MEMBER : UNRELATED;
    }
}

cog_result_t cog_project_history_tree_visit(cog_project_t *project, const char *root,
    size_t max_sessions, cog_project_summary_visitor_t visitor, void *context)
{
    if (!project || !root || !visitor) return COG_ERROR_NULL_PTR;
    if (!max_sessions) return COG_ERROR_INVALID_ARG;
    cog_store_t *store = NULL;
    int base = -1;
    cog_result_t rc = bound_store(project, root, &base, &store);
    char **ids = NULL;
    size_t count = 0, used = 0;
    if (rc == COG_OK) rc = cog_store_history_list(store, max_sessions, &ids, &count);
    struct history_member *rows = NULL;
    if (rc == COG_OK && count && !(rows = calloc(count, sizeof(*rows)))) rc = COG_ERROR_NOMEM;
    bool found = false;
    for (size_t i = 0; rc == COG_OK && i < count; ++i) {
        cog_session_t *session = NULL;
        cog_store_load_report_t report;
        rc = cog_store_history_load(store, ids[i], &session, &report);
        if (rc == COG_ERROR_NOT_FOUND) { rc = COG_OK; continue; }
        if (rc != COG_OK) break;
        cog_project_history_summary_t *row = &rows[used++].summary;
        strcpy(row->id, ids[i]);
        const char *parent = cog_session_parent_id(session);
        if (!strcmp(ids[i], root)) found = true;
        else if (parent) {
            if (strlen(parent) >= sizeof(row->parent)) rows[used - 1].state = UNRELATED;
            else strcpy(row->parent, parent);
        }
        row->generation = report.checkpoint_generation;
        rc = count_messages(store, session, row->generation, &row->message_count);
        if (rc == COG_OK) rc = cog_store_history_times(store, ids[i], row->generation,
                                                       &row->created_ms, &row->updated_ms);
        cog_session_free(session);
    }
    if (rc == COG_OK && !found) rc = COG_ERROR_NOT_FOUND;
    if (rc == COG_OK) resolve_members(rows, used, root);
    for (size_t i = 0; rc == COG_OK && i < used; ++i)
        if (rows[i].state == MEMBER) rc = visitor(context, &rows[i].summary);
    for (size_t i = 0; i < count; ++i) free(ids[i]);
    free(ids);
    free(rows);
    cog_store_free(store);
    if (base >= 0) close(base);
    return rc;
}

static cog_result_t descendant(cog_store_t *store, const char *root, const char *id,
                               cog_session_t **out, cog_store_load_report_t *report)
{
    if (!strcmp(root, id)) return COG_ERROR_NOT_FOUND;
    cog_session_t *child = NULL, *ancestor = NULL;
    cog_store_load_report_t observed, ignored;
    cog_result_t rc = cog_store_history_load(store, id, &child, &observed);
    const cog_session_t *node = child;
    char anchor[COG_PROJECT_ID_CAP];
    if (rc == COG_OK) strcpy(anchor, id);
    size_t interval = 1, distance = 0;
    for (size_t depth = 1; rc == COG_OK; ++depth) {
        const char *parent = cog_session_parent_id(node);
        if (!parent || !*parent || !strcmp(parent, anchor)) { rc = COG_ERROR_NOT_FOUND; break; }
        if (!strcmp(parent, root)) {
            cog_session_t *bound = NULL;
            rc = cog_store_history_load(store, root, &bound, &ignored);
            cog_session_free(bound);
            break;
        }
        if (strlen(parent) >= sizeof(anchor)) { rc = COG_ERROR_NOT_FOUND; break; }
        if (depth >= 4096) { rc = COG_ERROR_LIMIT; break; }
        if (++distance == interval) {
            strcpy(anchor, parent);
            interval *= 2;
            distance = 0;
        }
        cog_session_t *next = NULL;
        rc = cog_store_history_load(store, parent, &next, &ignored);
        cog_session_free(ancestor);
        node = ancestor = next;
    }
    cog_session_free(ancestor);
    if (rc == COG_OK) { *out = child; *report = observed; }
    else cog_session_free(child);
    return rc;
}

cog_result_t cog_project_descendant_load(cog_project_t *project, const char *root, const char *id,
                                        cog_session_t **out, cog_store_load_report_t *report)
{
    if (!out) return COG_ERROR_NULL_PTR;
    *out = NULL;
    if (!project || !root || !id || !report) return COG_ERROR_NULL_PTR;
    cog_store_t *store = NULL;
    int base = -1;
    cog_result_t rc = bound_store(project, root, &base, &store);
    if (rc == COG_OK) rc = descendant(store, root, id, out, report);
    cog_store_free(store);
    if (base >= 0) close(base);
    return rc;
}

static cog_result_t artifact_store(cog_project_t *project, const char *parent, const char *child,
    int *base, cog_store_t **store)
{
    cog_result_t rc = bound_store(project, parent, base, store);
    if (rc == COG_OK && child) {
        cog_session_t *view = NULL;
        cog_store_load_report_t report;
        rc = descendant(*store, parent, child, &view, &report);
        cog_session_free(view);
    }
    return rc;
}

cog_result_t cog_project_tool_output_read(cog_project_t *project, const char *parent,
    const char *child, uint64_t node, size_t index, size_t offset, void *buffer,
    size_t capacity, size_t *written, size_t *total)
{
    if (!project || !parent || !written || !total || (!buffer && capacity)) return COG_ERROR_NULL_PTR;
    cog_store_t *store = NULL;
    int base = -1;
    cog_result_t rc = artifact_store(project, parent, child, &base, &store);
    if (rc == COG_OK) rc = cog_store_tool_output_read(store, child ? child : parent, node,
        index, offset, buffer, capacity, written, total);
    cog_store_free(store);
    if (base >= 0) close(base);
    return rc;
}

cog_result_t cog_project_media_read(cog_project_t *project, const char *parent,
    const char *child, const char *asset, size_t offset, void *buffer,
    size_t capacity, size_t *written, size_t *total, const char **mime_type)
{
    if (!project || !parent || !asset || !written || !total || !mime_type || (!buffer && capacity))
        return COG_ERROR_NULL_PTR;
    cog_store_t *store = NULL;
    int base = -1;
    cog_result_t rc = artifact_store(project, parent, child, &base, &store);
    size_t size = 0;
    const char *mime = NULL, *session = child ? child : parent;
    if (rc == COG_OK) rc = cog_store_media_info(store, session, asset, &mime, &size);
    if (rc == COG_OK && offset > size) rc = COG_ERROR_INVALID_ARG;
    if (rc == COG_OK && capacity)
        rc = cog_store_media_read(store, session, asset, offset, buffer, capacity, written, total);
    if (rc == COG_OK) {
        if (!capacity) { *total = size; *written = 0; }
        *mime_type = mime;
    }
    cog_store_free(store);
    if (base >= 0) close(base);
    return rc;
}

cog_result_t cog_project_history_previous_page(cog_project_t *project, const char *root,
    const char *child, cog_store_checkpoint_t before, cog_session_t **out, cog_store_checkpoint_t *page)
{
    if (!out || !project || !root || !page) return COG_ERROR_NULL_PTR;
    *out = NULL;
    if (child && !project_valid_id(child, COG_PROJECT_SESSION_ID_MAX + 1U)) return COG_ERROR_INVALID_ARG;
    int base = -1;
    cog_store_t *store = NULL;
    cog_result_t rc = bound_store(project, root, &base, &store);
    if (rc == COG_OK && child) {
        cog_session_t *direct = NULL;
        cog_store_load_report_t report;
        rc = descendant(store, root, child, &direct, &report);
        cog_session_free(direct);
    }
    if (rc == COG_OK) rc = cog_store_previous_page(store, child ? child : root, before, out, page);
    if (base >= 0) close(base);
    cog_store_free(store);
    return rc;
}
