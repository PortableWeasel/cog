#define _POSIX_C_SOURCE 200809L
#include "settings_v1.h"
#include <errno.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

struct cog_settings {
    int dir, lock;
    char draft[96], invalid_field[KEY_CAP];
    cog_config_tree_t *tree;
    cog_config_txn_t *running, *base, *candidate;
    uint64_t revision, base_revision;
    bool staged, failed, json;
};

/* A '*' denotes a named instance. Required siblings and reference targets
 * share the same table used by the editor and schema enumeration. */
struct field { const char *pattern; bool required; const char *reference; };
#define LIMIT_FIELDS(name, member, bytes, zero, ceiling) \
    {"providers.*.limits." name, false, NULL}, \
    {"providers.*.models.*.limits." name, false, NULL}, \
    {"profiles.*.limits." name, false, NULL},
static const struct field fields[] = {
    {"apis.*.contract", true, NULL}, {"apis.*.revision", true, NULL},
    {"providers.*.base-url", true, NULL}, {"providers.*.api", true, "apis"},
    {"providers.*.credential-ref", false, NULL}, {"providers.*.ca-bundle", false, NULL},
    {"prompts.*.file", true, NULL}, {"profiles.*.provider", true, "providers"},
    {"profiles.*.model", true, NULL}, {"profiles.*.system-prompt", false, "prompts"},
    {"profiles.selected", false, "profiles"},
    {"providers.*.models.*.id", true, NULL},
    {"providers.*.models.*.defaults", false, "models.defaults"},
    {"models.defaults.*.parallel-tool-calls", false, NULL},
    {"providers.*.models.*.overrides.parallel-tool-calls", false, NULL},
    EXECUTION_LIMITS(LIMIT_FIELDS)
    {"agents.*.instructions", true, NULL}, {"agents.*.preferred-profiles", true, NULL}
};
#define FIELD_COUNT (sizeof(fields) / sizeof(fields[0]))

static bool name_ok(const char *s, size_t n)
{
    if (!n || n >= COG_SETTINGS_NAME_CAPACITY) return false;
    for (size_t i = 0; i < n; ++i) {
        char c = s[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '-' || c == '_')) return false;
    }
    return true;
}

/* Return the remaining schema suffix after matching complete path segments. */
static const char *suffix(const char *pattern, const char *path)
{
    while (*path) {
        size_t n = strcspn(path, "."), m = strcspn(pattern, ".");
        if (*pattern == '*') {
            if (!name_ok(path, n)) return NULL;
        } else if (!n || n != m || strncmp(pattern, path, n)) return NULL;
        path += n;
        pattern += m;
        if (*path && (!*pattern || !path[1])) return NULL;
        if (*path) ++path;
        if (*pattern) ++pattern;
    }
    return pattern;
}
static const struct field *lookup(const char *path)
{
    if (!strncmp(path, "providers.selected.", sizeof("providers.selected.") - 1U) || !strncmp(path, "profiles.selected.", sizeof("profiles.selected.") - 1U)) return NULL;
    for (size_t i = 0; i < FIELD_COUNT; ++i) {
        const char *rest = suffix(fields[i].pattern, path);
        if (rest && !*rest) return &fields[i];
    }
    return NULL;
}
static bool scalar_ok(const char *value)
{
    size_t n = strlen(value);
    if (!n || n >= VALUE_CAP || value[0] == ' ' || value[n-1] == ' ') return false;
    for (size_t i = 0; i < n; ++i)
        if ((unsigned char)value[i] < 32U || (unsigned char)value[i] == 127U) return false;
    return true;
}
static cog_result_t join(char *buf, const char *parent, const char *key)
{
    int n = snprintf(buf, KEY_CAP, "%s%s%s", parent, *parent ? "." : "", key);
    return n < 0 || n >= KEY_CAP ? COG_ERROR_LIMIT : COG_OK;
}

static cog_result_t walk(cog_config_txn_t *txn, const char *path, cog_settings_visit_fn visit, void *user)
{
    const char *keys[CHILD_CAP];
    size_t count = 0;
    cog_result_t rc = cog_config_list(txn, path, keys, CHILD_CAP, &count);
    if (rc != COG_OK) return rc;
    if (*path) {
        const char *value;
        rc = cog_config_get(txn, path, &value);
        if (rc == COG_OK) {
            const struct settings_field *field = cog_settings_v1_field(path);
            if (!count || (field && !strcmp(field->pattern, "providers.*.models.*"))) {
                rc = visit(user, path, value);
                if (rc != COG_OK) return rc;
            }
        } else if (rc != COG_ERROR_NOT_FOUND) {
            return rc;
        }
        rc = COG_OK;
    }
    for (size_t i = 0; rc == COG_OK && i < count; ++i) {
        char next[KEY_CAP];
        rc = join(next, path, keys[i]);
        if (rc == COG_OK) rc = walk(txn, next, visit, user);
    }
    return rc;
}
static cog_result_t copy_leaf(void *target, const char *p, const char *v)
{
    return cog_config_set(target, p, v);
}
static cog_result_t write_leaf(void *file, const char *p, const char *v)
{
    return fprintf(file, "%s = %s\n", p, v) < 0 ? COG_ERROR_IO : COG_OK;
}

static cog_result_t write_typed_leaf(void *file, const char *p, const char *v)
{
    return cog_settings_v1_quote(file, p, v);
}

/* Read a bounded record without accepting embedded NUL or partial lines. */
static cog_result_t read_line(FILE *file, char *line, size_t cap, bool *end)
{
    size_t n = 0;
    int c;
    while ((c = fgetc(file)) != EOF && c != '\n') {
        if (c == 0 || n + 1U >= cap) return COG_ERROR_INVALID_ARG;
        line[n++] = (char)c;
    }
    if (ferror(file)) return COG_ERROR_IO;
    *end = c == EOF && n == 0;
    line[n] = '\0';
    return COG_OK;
}
static cog_result_t read_file(cog_settings_t *s, const char *name, bool draft)
{
    int fd = openat(s->dir, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return errno == ENOENT ? COG_ERROR_NOT_FOUND : COG_ERROR_IO;
    FILE *file = fdopen(fd, "r");
    if (!file) { close(fd); return COG_ERROR_IO; }
    char line[KEY_CAP + 6U * VALUE_CAP + 8U];
    bool end = false, divider = false;
    uint64_t rev = 0;
    cog_result_t rc = read_line(file, line, sizeof(line), &end);
    const char *prefix = "# revision ";
    if (rc == COG_OK) {
        char *number = line + strlen(prefix);
        if (strncmp(line, prefix, strlen(prefix)) || !*number ||
            strspn(number, "0123456789") != strlen(number)) rc = COG_ERROR_INVALID_ARG;
        else {
            errno = 0;
            rev = strtoull(number, NULL, 10);
            if (errno == ERANGE) rc = COG_ERROR_LIMIT;
        }
    }
    cog_config_txn_t *txn = draft ? s->base : s->running;
    while (rc == COG_OK) {
        rc = read_line(file, line, sizeof(line), &end);
        if (rc != COG_OK || end) break;
        if (draft && !divider && !strcmp(line, "# candidate")) {
            divider = true;
            txn = s->candidate;
            continue;
        }
        char *sep = strchr(line, ' ');
        if (!sep) { rc = COG_ERROR_INVALID_ARG; break; }
        bool typed = draft && !strncmp(sep, " := ", 4);
        if (!typed && strncmp(sep, " = ", 3)) { rc = COG_ERROR_INVALID_ARG; break; }
        *sep = '\0';
        const char *old, *value = sep + 3;
        char decoded[VALUE_CAP];
        if (typed) {
            rc = cog_settings_v1_unquote(sep + 4, decoded);
            if (rc != COG_OK) break;
            value = decoded;
        }
        bool known = typed ? cog_settings_v1_field(line) || lookup(line) : lookup(line) != NULL;
        if (!known || (!typed && !scalar_ok(value)) || cog_config_get(txn, line, &old) == COG_OK)
            rc = COG_ERROR_INVALID_ARG;
        else rc = cog_config_set(txn, line, value);
    }
    if (fclose(file) && rc == COG_OK) rc = COG_ERROR_IO;
    if (draft && !divider && rc == COG_OK) rc = COG_ERROR_INVALID_ARG;
    if (rc == COG_OK) {
        if (draft) { s->base_revision = rev; s->staged = true; }
        else s->revision = rev;
    }
    return rc;
}

static cog_result_t persist(cog_settings_t *s, bool draft,
    cog_config_txn_t *candidate)
{
    /* Stable writer lock serializes replacement and orphan-temp cleanup. */
    const char *tmp = ".settings.tmp";
    if (unlinkat(s->dir, tmp, 0) && errno != ENOENT) return COG_ERROR_IO;
    int fd = openat(s->dir, tmp, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    if (fd < 0) return COG_ERROR_IO;
    FILE *file = fdopen(fd, "w");
    if (!file) { close(fd); return COG_ERROR_IO; }
    bool json = s->json || cog_settings_v1_tree(candidate);
    cog_result_t rc;
    if (!draft && json) {
        rc = cog_settings_v1_write(file, candidate);
    } else {
        uint64_t revision = draft ? s->base_revision : s->revision + 1U;
        cog_settings_visit_fn writer = json ? write_typed_leaf : write_leaf;
        rc = fprintf(file, "# revision %" PRIu64 "\n", revision) < 0 ? COG_ERROR_IO : COG_OK;
        if (draft && rc == COG_OK) rc = walk(s->base, "", writer, file);
        if (draft && rc == COG_OK && fputs("# candidate\n", file) == EOF) rc = COG_ERROR_IO;
        if (rc == COG_OK) rc = walk(candidate, "", writer, file);
    }
    if (rc == COG_OK && (fflush(file) || fsync(fd))) rc = COG_ERROR_IO;
    if (fclose(file) && rc == COG_OK) rc = COG_ERROR_IO;
    if (rc == COG_OK && renameat(s->dir, tmp, s->dir, draft ? s->draft : json ? "settings.json" : "settings.conf"))
        rc = COG_ERROR_IO;
    if (rc == COG_OK && fsync(s->dir)) rc = COG_ERROR_INDETERMINATE;
    if (rc != COG_OK) (void)unlinkat(s->dir, tmp, 0);
    return rc;
}
static cog_result_t read_committed(cog_settings_t *s)
{
    cog_result_t rc = cog_settings_v1_load(s->dir, s->running, s->invalid_field);
    if (rc == COG_ERROR_NOT_FOUND) return read_file(s, "settings.conf", false);
    if (rc == COG_OK) s->json = true;
    return rc;
}
void cog_settings_close(cog_settings_t *s)
{
    if (!s) return;
    cog_config_tree_free(s->tree);
    if (s->lock >= 0) close(s->lock);
    if (s->dir >= 0) close(s->dir);
    free(s);
}
static cog_result_t open_editor(cog_settings_t **out, const char *directory, const char *editor, bool try_lock)
{
    if (!out) return COG_ERROR_NULL_PTR;
    *out = NULL;
    if (!directory || !editor || !name_ok(editor, strlen(editor))) return COG_ERROR_INVALID_ARG;
    cog_settings_t *s = calloc(1, sizeof(*s));
    if (!s) return COG_ERROR_NOMEM;
    s->lock = -1;
    s->dir = open(directory, O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    snprintf(s->draft, sizeof(s->draft), "draft-%s.conf", editor);
    if (s->dir >= 0)
        s->lock = openat(s->dir, ".settings.lock", O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0600);
    cog_result_t rc = COG_ERROR_IO;
    if (s->lock >= 0) {
        if (flock(s->lock, LOCK_EX | (try_lock ? LOCK_NB : 0)) == 0) rc = cog_config_tree_new(&s->tree);
        else if (try_lock && errno == EWOULDBLOCK) rc = COG_ERROR_AGAIN;
    }
    if (rc == COG_OK) rc = cog_config_begin(s->tree, &s->running);
    if (rc == COG_OK) rc = cog_config_begin(s->tree, &s->base);
    if (rc == COG_OK) rc = cog_config_begin(s->tree, &s->candidate);
    if (rc == COG_OK) {
        rc = read_committed(s);
        if (rc == COG_ERROR_NOT_FOUND) rc = COG_OK;
    }
    if (rc == COG_OK) {
        rc = read_file(s, s->draft, true);
        if (rc == COG_ERROR_NOT_FOUND) {
            s->base_revision = s->revision;
            rc = walk(s->running, "", copy_leaf, s->base);
            if (rc == COG_OK) rc = walk(s->running, "", copy_leaf, s->candidate);
        }
    }
    if (rc != COG_OK) cog_settings_close(s);
    else *out = s;
    return rc;
}
cog_result_t cog_settings_open(cog_settings_t **out, const char *directory, const char *editor)
{
    return open_editor(out, directory, editor, false);
}
cog_result_t cog_settings_try_open(cog_settings_t **out, const char *directory, const char *editor)
{
    return open_editor(out, directory, editor, true);
}
static cog_result_t stage(cog_settings_t *s, cog_result_t rc)
{
    if (rc != COG_OK) return rc;
    rc = persist(s, true, s->candidate);
    if (rc != COG_OK) s->failed = true;
    else s->staged = true;
    return rc;
}
cog_result_t cog_settings_set(cog_settings_t *s, const char *path, const char *value)
{
    const cog_settings_assignment_t assignment = {path, value};
    return cog_settings_set_many(s, &assignment, 1);
}
static void remember_field(cog_settings_t *s, const char *path)
{
    size_t n = path ? strnlen(path, sizeof(s->invalid_field) - 1U) : 0U;
    if (n) memmove(s->invalid_field, path, n);
    s->invalid_field[n] = 0;
}
cog_result_t cog_settings_set_many(cog_settings_t *s,
    const cog_settings_assignment_t *assignments, size_t count)
{
    if (!s) return COG_ERROR_NULL_PTR;
    if (s->failed) return COG_ERROR_INVALID_STATE;
    if (!count || !assignments) {
        remember_field(s, NULL);
        return count ? COG_ERROR_NULL_PTR : COG_OK;
    }
    bool typed = s->json || cog_settings_v1_tree(s->candidate);
    for (size_t i = 0; i < count; ++i)
        if (assignments[i].path && !strcmp(assignments[i].path, "schema-version")) typed = true;
    for (size_t i = 0; i < count; ++i) {
        const char *path = assignments[i].path;
        const char *value = assignments[i].value;
        if (!path || !value) {
            remember_field(s, path);
            return COG_ERROR_NULL_PTR;
        }
        if (typed ? !cog_settings_v1_field(path) : !lookup(path) || !scalar_ok(value)) {
            remember_field(s, path);
            return COG_ERROR_INVALID_ARG;
        }
    }

    /* Keep the live candidate and its borrows intact until publication. */
    cog_config_txn_t *staged = NULL;
    const char *offending = NULL;
    cog_result_t rc = cog_config_begin(s->tree, &staged);
    if (rc == COG_OK) rc = walk(s->candidate, "", copy_leaf, staged);
    for (size_t i = 0; i < count && rc == COG_OK; ++i) {
        if (typed)
            rc = cog_settings_v1_stage_value(staged, assignments[i].path, assignments[i].value);
        else
            rc = cog_config_set(staged, assignments[i].path, assignments[i].value);
        if (rc != COG_OK) offending = assignments[i].path;
    }
    if (rc == COG_OK) rc = persist(s, true, staged);
    remember_field(s, offending);
    if (rc == COG_OK) {
        cog_config_rollback(s->candidate);
        s->candidate = staged;
        s->staged = true;
    } else {
        cog_config_rollback(staged);
        if (rc == COG_ERROR_INDETERMINATE) s->failed = true;
    }
    return rc;
}
cog_result_t cog_settings_delete(cog_settings_t *s, const char *path)
{
    if (!s || !path) return COG_ERROR_NULL_PTR;
    if (s->failed) return COG_ERROR_INVALID_STATE;
    if (!strcmp(path, "schema-version") && (s->json || cog_settings_v1_tree(s->candidate))) {
        remember_field(s, path);
        return COG_ERROR_INVALID_ARG;
    }
    return stage(s, cog_config_delete(s->candidate, path));
}
cog_result_t cog_settings_get(cog_settings_t *s, const char *path, const char **value)
{
    if (!s || !path || !value) return COG_ERROR_NULL_PTR;
    if (s->failed) return COG_ERROR_INVALID_STATE;
    return cog_config_get(s->candidate, path, value);
}
cog_result_t cog_settings_show(cog_settings_t *s, const char *path, cog_settings_visit_fn visit, void *user)
{
    if (!s || !path || !visit) return COG_ERROR_NULL_PTR;
    if (s->failed) return COG_ERROR_INVALID_STATE;
    return walk(s->candidate, path, visit, user);
}
struct diff { cog_config_txn_t *other; bool deletions; cog_settings_visit_fn visit; void *user; };
static cog_result_t compare(void *opaque, const char *path, const char *value)
{
    struct diff *d = opaque;
    const char *old;
    cog_result_t rc = cog_config_get(d->other, path, &old);
    if (rc == COG_OK && (d->deletions || !strcmp(old, value))) return COG_OK;
    if (rc != COG_OK && rc != COG_ERROR_NOT_FOUND) return rc;
    return d->visit(d->user, path, d->deletions ? NULL : value);
}
cog_result_t cog_settings_changes(cog_settings_t *s, cog_settings_visit_fn visit, void *user)
{
    if (!s || !visit) return COG_ERROR_NULL_PTR;
    if (s->failed) return COG_ERROR_INVALID_STATE;
    struct diff diff = {s->candidate, true, visit, user};
    cog_result_t rc = walk(s->base, "", compare, &diff);
    diff.other = s->base;
    diff.deletions = false;
    return rc == COG_OK ? walk(s->candidate, "", compare, &diff) : rc;
}
static cog_result_t sibling_value(cog_settings_t *s, const char *path,
                                  const char *field, const char **value)
{
    char parent[KEY_CAP], key[KEY_CAP];
    size_t n = (size_t)(strrchr(path, '.') - path);
    if (n >= sizeof(parent)) return COG_ERROR_LIMIT;
    memcpy(parent, path, n);
    parent[n] = 0;
    cog_result_t rc = join(key, parent, field);
    return rc == COG_OK ? cog_config_get(s->candidate, key, value) : rc;
}
/* Profiles with a provider catalog pick a local alias. Connections without
 * a catalog keep the existing exact-service-ID profile format. */
static cog_result_t model_collection(cog_settings_t *s, const char *path, char *collection)
{
    char key[KEY_CAP];
    const char *provider;
    cog_result_t rc = sibling_value(s, path, "provider", &provider);
    if (rc != COG_OK) return rc;
    if (!name_ok(provider, strlen(provider))) return COG_ERROR_INVALID_ARG;
    rc = join(key, "providers", provider);
    return rc == COG_OK ? join(collection, key, "models") : rc;
}
cog_result_t cog_settings_list(cog_settings_t *s, const char *path, cog_settings_visit_fn visit, void *user)
{
    if (!s || !path || !visit) return COG_ERROR_NULL_PTR;
    if (s->failed) return COG_ERROR_INVALID_STATE;
    if (s->json || cog_settings_v1_tree(s->candidate))
        return cog_settings_v1_list(s->candidate, path, visit, user);
    const struct field *field = lookup(path);
    const char *target = field ? field->reference : NULL;
    char collection[KEY_CAP];
    if (field && !strcmp(field->pattern, "profiles.*.model")) {
        cog_result_t rc = model_collection(s, path, collection);
        if (rc == COG_ERROR_NOT_FOUND) return COG_OK;
        if (rc != COG_OK) return rc;
        target = collection;
    }
    if (field && !strcmp(field->pattern, "agents.*.preferred-profiles")) target = "profiles";
    if (target) {
        const char *names[CHILD_CAP];
        size_t count = 0;
        cog_result_t rc = cog_config_list(s->candidate, target, names, CHILD_CAP, &count);
        if (rc == COG_ERROR_NOT_FOUND) return COG_OK;
        for (size_t i = 0; rc == COG_OK && i < count; ++i) {
            if (!strcmp(target, "profiles") && !strcmp(names[i], "selected")) continue;
            rc = visit(user, names[i], NULL);
        }
        return rc;
    }
    const char *seen[FIELD_COUNT];
    size_t lengths[FIELD_COUNT], count = 0;
    bool names = false, matched = false;
    for (size_t i = 0; i < FIELD_COUNT; ++i) {
        const char *next = suffix(fields[i].pattern, path);
        if (!next || !*next) continue;
        matched = true;
        if (*next == '*') { names = true; continue; }
        size_t n = strcspn(next, ".");
        size_t j = 0;
        while (j < count && (lengths[j] != n || strncmp(seen[j], next, n))) ++j;
        if (j < count) continue;
        seen[count] = next;
        lengths[count++] = n;
        char key[KEY_CAP];
        memcpy(key, next, n);
        key[n] = '\0';
        cog_result_t rc = visit(user, key, NULL);
        if (rc != COG_OK) return rc;
    }
    if (!matched) return COG_ERROR_NOT_FOUND;
    if (!names) return COG_OK;
    const char *keys[CHILD_CAP];
    size_t n = 0;
    cog_result_t rc = cog_config_list(s->candidate, path, keys, CHILD_CAP, &n);
    if (rc == COG_ERROR_NOT_FOUND) return COG_OK;
    for (size_t i = 0; rc == COG_OK && i < n; ++i) {
        if (!strcmp(path, "profiles") && !strcmp(keys[i], "selected")) continue;
        rc = visit(user, keys[i], NULL);
    }
    return rc;
}
static cog_result_t reference_exists(cog_settings_t *s, const char *collection, const char *name)
{
    if (!name_ok(name, strlen(name))) return COG_ERROR_INVALID_ARG;
    char path[KEY_CAP];
    size_t children = 0;
    cog_result_t rc = join(path, collection, name);
    if (rc == COG_OK) rc = cog_config_list(s->candidate, path, NULL, 0, &children);
    return rc == COG_OK && children ? COG_OK : COG_ERROR_INVALID_ARG;
}
/* Check required fields on each ancestor record, including records created
 * solely by setting a nested model alias. */
static cog_result_t check_required(cog_settings_t *s, const char *path)
{
    char parent[KEY_CAP], key[KEY_CAP];
    size_t length = strlen(path);
    if (length >= sizeof(parent)) return COG_ERROR_LIMIT;
    memcpy(parent, path, length + 1U);
    char *dot;
    while ((dot = strrchr(parent, '.')) != NULL) {
        *dot = '\0';
        for (size_t i = 0; i < FIELD_COUNT; ++i) {
            if (!fields[i].required) continue;
            const char *next = suffix(fields[i].pattern, parent);
            if (!next || !*next || strchr(next, '.')) continue;
            const char *v;
            cog_result_t rc = join(key, parent, next);
            if (rc != COG_OK) return rc;
            if (cog_config_get(s->candidate, key, &v) != COG_OK) {
                memcpy(s->invalid_field, key, strlen(key) + 1U);
                return COG_ERROR_INVALID_ARG;
            }
        }
    }
    return COG_OK;
}
static bool hostname_valid(const char *host, const char *end)
{
    const char *p = host;
    if (p == end)
        return false;
    while (p < end) {
        const char *label = p;
        while (p < end && *p != '.') {
            if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
                  (*p >= '0' && *p <= '9') || *p == '-'))
                return false;
            ++p;
        }
        if (p == label || *label == '-' || p[-1] == '-')
            return false;
        if (p < end)
            ++p; /* A trailing dot is a valid absolute hostname. */
    }
    return true;
}
static bool port_valid(const char *port, const char *end)
{
    uint32_t n = 0U;
    if (port == end)
        return false;
    while (port < end) {
        uint32_t digit;
        if (*port < '0' || *port > '9')
            return false;
        digit = (uint32_t)(*port - '0');
        if (n > (65535U - digit) / 10U)
            return false;
        n = n * 10U + digit;
        ++port;
    }
    return n != 0U;
}
static bool base_url_valid(const char *s, bool allow_http)
{
    const char *host, *end, *port = NULL;
    if (!s) return false;
    if (strncmp(s, "https://", 8U) == 0)
        host = s + 8;
    else if (allow_http && strncmp(s, "http://", 7U) == 0)
        host = s + 7;
    else
        return false;
    for (const unsigned char *p = (const unsigned char *)s; *p; ++p)
        if (*p <= 32U || *p == 127U) return false;
    end = strchr(host, '/');
    if (end == NULL)
        end = host + strlen(host);
    if (host == end || strchr(host, '?') != NULL || strchr(host, '#') != NULL ||
        strchr(host, '\\') != NULL)
        return false;
    if (*host == '[') {
        const char *close = memchr(host, ']', (size_t)(end - host));
        char literal[INET6_ADDRSTRLEN];
        unsigned char address[16];
        size_t length;
        if (close == NULL)
            return false;
        length = (size_t)(close - host) - 1U;
        if (length == 0U || length >= sizeof(literal))
            return false;
        memcpy(literal, host + 1, length);
        literal[length] = '\0';
        if (inet_pton(AF_INET6, literal, address) != 1)
            return false;
        if (close + 1 != end) {
            if (close[1] != ':')
                return false;
            port = close + 2;
        }
    } else {
        const char *colon = memchr(host, ':', (size_t)(end - host));
        if (!hostname_valid(host, colon != NULL ? colon : end))
            return false;
        if (colon != NULL)
            port = colon + 1;
    }
    return port == NULL || port_valid(port, end);
}
bool cog_settings_base_url_valid(const char *s)
{
    return base_url_valid(s, false);
}
static const struct api_scheme_policy {
    const char *contract;
    bool allow_http;
} api_policies[] = {
    {"openrouter.chat-completions", false},
    {"openai.chat-completions", true}
};
static const struct api_scheme_policy *policy_for(const char *contract)
{
    for (size_t i = 0; i < sizeof(api_policies) / sizeof(api_policies[0]); ++i)
        if (!strcmp(api_policies[i].contract, contract)) return &api_policies[i];
    return NULL;
}
bool cog_settings_contract_url_valid(const char *contract, const char *url)
{
    const struct api_scheme_policy *policy = contract ? policy_for(contract) : NULL;
    return policy && base_url_valid(url, policy->allow_http);
}
cog_result_t cog_settings_load_committed(const char *directory, cog_config_tree_t **out)
{
    if (!out) return COG_ERROR_NULL_PTR;
    *out = NULL;
    if (!directory) return COG_ERROR_NULL_PTR;
    cog_settings_t snapshot = {.dir = open(directory, O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC)};
    if (snapshot.dir < 0) return errno == ENOENT ? COG_ERROR_NOT_FOUND : COG_ERROR_IO;
    cog_result_t rc = cog_config_tree_new(&snapshot.tree);
    if (rc == COG_OK) rc = cog_config_begin(snapshot.tree, &snapshot.running);
    if (rc == COG_OK) rc = read_committed(&snapshot);
    if (rc == COG_OK) rc = cog_config_commit(snapshot.running);
    close(snapshot.dir);
    if (rc == COG_OK) *out = snapshot.tree;
    else cog_config_tree_free(snapshot.tree);
    return rc;
}

static cog_result_t record_value(cog_config_txn_t *txn, const char *collection,
    const char *name, const char *field, const char **out)
{
    char record[KEY_CAP], key[KEY_CAP];
    if (!name_ok(name, strlen(name))) return COG_ERROR_INVALID_ARG;
    cog_result_t rc = join(record, collection, name);
    if (rc == COG_OK) rc = join(key, record, field);
    return rc == COG_OK ? cog_config_get(txn, key, out) : rc;
}

static cog_result_t copy_optional(cog_config_txn_t *txn, const char *collection,
    const char *name, const char *field, char out[VALUE_CAP])
{
    const char *value;
    cog_result_t rc = record_value(txn, collection, name, field, &value);
    if (rc == COG_OK) memcpy(out, value, strlen(value) + 1U);
    return rc == COG_ERROR_NOT_FOUND ? COG_OK : rc;
}

struct limit_field {
    const char *key;
    size_t offset;
    bool bytes;
    bool zero;
    uintmax_t ceiling;
};
static const struct limit_field limits[] = {
#define LIMIT_DESCRIPTOR(name, member, bytes, zero, ceiling) \
    {"limits." name, offsetof(cog_settings_limits_t, member), bytes, zero, ceiling},
    EXECUTION_LIMITS(LIMIT_DESCRIPTOR)
#undef LIMIT_DESCRIPTOR
};

static cog_result_t parse_limit(const struct limit_field *field, const char *value,
    cog_settings_limits_t *out)
{
    uintmax_t number;
    cog_result_t rc = cog_settings_v1_number(value, field->zero ? 0U : 1U, field->ceiling, &number);
    if (rc != COG_OK) return rc;
    if (out) {
        unsigned char *dest = (unsigned char *)out + field->offset;
        if (field->bytes) {
            size_t bytes = (size_t)number;
            memcpy(dest, &bytes, sizeof(bytes));
        } else {
            uint32_t count = (uint32_t)number;
            memcpy(dest, &count, sizeof(count));
        }
        if (field->zero) out->retries_set = true;
    }
    return COG_OK;
}

static cog_result_t resolve_limits(cog_config_txn_t *txn, const char *collection,
    const char *name, cog_settings_limits_t *out, cog_settings_limits_t *layer)
{
    for (size_t i = 0; i < sizeof(limits) / sizeof(limits[0]); ++i) {
        const char *value;
        cog_result_t rc = record_value(txn, collection, name, limits[i].key, &value);
        if (rc == COG_ERROR_NOT_FOUND) continue;
        if (rc == COG_OK) rc = parse_limit(&limits[i], value, out);
        if (rc == COG_OK && layer) rc = parse_limit(&limits[i], value, layer);
        if (rc != COG_OK) return rc;
    }
    return COG_OK;
}

static cog_result_t resolve_profile_model(cog_config_txn_t *txn, const char *provider,
    const char *selection, cog_settings_profile_t *profile, cog_settings_limit_layers_t *layers)
{
    if (strlen(selection) >= VALUE_CAP) return COG_ERROR_LIMIT;
    if (!scalar_ok(selection)) return COG_ERROR_INVALID_ARG;
    if (layers) memcpy(layers->model, selection, strlen(selection) + 1U);
    const char *id, *preference, *defaults;
    char collection[KEY_CAP];
    int length = snprintf(collection, sizeof(collection), "providers.%s.models", provider);
    if (length < 0 || (size_t)length >= sizeof(collection)) return COG_ERROR_LIMIT;
    cog_result_t rc = name_ok(selection, strlen(selection))
        ? record_value(txn, collection, selection, "id", &id) : COG_ERROR_NOT_FOUND;
    if (rc == COG_ERROR_NOT_FOUND) {
        memcpy(profile->model, selection, strlen(selection) + 1U);
        return COG_OK;
    }
    if (rc != COG_OK) return rc;
    rc = resolve_limits(txn, collection, selection, &profile->limits, layers ? &layers->offering : NULL);
    if (rc != COG_OK) return rc;
    memcpy(profile->model, id, strlen(id) + 1U);
    rc = record_value(txn, collection, selection, "overrides.parallel-tool-calls", &preference);
    if (rc == COG_ERROR_NOT_FOUND) {
        rc = record_value(txn, collection, selection, "defaults", &defaults);
        if (rc == COG_OK)
            rc = record_value(txn, "models.defaults", defaults, "parallel-tool-calls", &preference);
    }
    if (rc == COG_ERROR_NOT_FOUND) return COG_OK;
    if (rc != COG_OK) return rc;
    if (strcmp(preference, "true") && strcmp(preference, "false")) return COG_ERROR_INVALID_ARG;
    if (strcmp(profile->contract, "openai.chat-completions")) return COG_ERROR_UNSUPPORTED;
    profile->parallel_tool_calls_set = true;
    profile->parallel_tool_calls = !strcmp(preference, "true");
    return COG_OK;
}

static cog_result_t resolve_connection(cog_config_txn_t *txn, const char *provider,
    cog_settings_profile_t *profile)
{
    const char *api = NULL, *contract, *revision, *url;
    cog_result_t rc;
    if (cog_settings_v1_tree(txn)) {
        rc = record_value(txn, "providers", provider, "protocol", &contract);
        profile->schema_version = 1;
    } else {
        rc = record_value(txn, "providers", provider, "api", &api);
        if (rc == COG_OK) rc = record_value(txn, "apis", api, "contract", &contract);
        if (rc == COG_OK) rc = record_value(txn, "apis", api, "revision", &revision);
        if (rc == COG_OK && strcmp(revision, "1")) rc = COG_ERROR_UNSUPPORTED;
    }
    if (rc != COG_OK) return rc;
    if (!policy_for(contract)) return COG_ERROR_UNSUPPORTED;
    rc = record_value(txn, "providers", provider, "base-url", &url);
    if (rc != COG_OK) return rc;
    if (!cog_settings_contract_url_valid(contract, url)) return COG_ERROR_INVALID_ARG;
    memcpy(profile->provider_name, provider, strlen(provider) + 1U);
    if (api) memcpy(profile->api_name, api, strlen(api) + 1U);
    memcpy(profile->contract, contract, strlen(contract) + 1U);
    memcpy(profile->base_url, url, strlen(url) + 1U);
    rc = copy_optional(txn, "providers", provider, "credential-ref", profile->credential_ref);
    if (rc == COG_OK) rc = copy_optional(txn, "providers", provider, "ca-bundle", profile->ca_bundle);
    return rc;
}

static void optional_path(const cog_config_txn_t *txn, const char *key, void *destination)
{
    const char *value;
    if (cog_config_get(txn, key, &value) == COG_OK)
        memcpy(destination, value, strlen(value) + 1U);
}

static cog_result_t resolve_defaults(cog_config_txn_t *txn, cog_settings_profile_t *profile)
{
    if (!cog_settings_v1_tree(txn)) return COG_ERROR_NOT_FOUND;
    profile->schema_version = 1;
    optional_path(txn, "defaults.profile", profile->profile_name);
    optional_path(txn, "defaults.workspace", profile->workspace);
    optional_path(txn, "defaults.store.directory", profile->store_directory);
    optional_path(txn, "defaults.store.mode", profile->store_mode);
    optional_path(txn, "defaults.tool-policy", profile->tool_policy);
    const char *value;
    uintmax_t number;
    if (cog_config_get(txn, "defaults.jobs.timeout-ms", &value) == COG_OK) {
        cog_result_t rc = cog_settings_v1_number(value, 0, UINT32_MAX, &number);
        if (rc != COG_OK) return rc;
        profile->job_timeout_ms = (uint32_t)number;
        profile->job_timeout_set = true;
    }
    if (cog_config_get(txn, "defaults.jobs.max-retained", &value) == COG_OK) {
        cog_result_t rc = cog_settings_v1_number(value, 1, 64, &number);
        if (rc != COG_OK) return rc;
        profile->job_max_retained = (uint32_t)number;
    }
    if (cog_config_get(txn, "defaults.jobs.output-bytes", &value) == COG_OK) {
        cog_result_t rc = cog_settings_v1_number(value, 1, SIZE_MAX - 512U, &number);
        if (rc != COG_OK) return rc;
        profile->job_output_bytes = (size_t)number;
    }
    for (size_t i = 0; i < sizeof(limits) / sizeof(limits[0]); ++i) {
        char key[KEY_CAP];
        cog_result_t rc = join(key, "defaults", limits[i].key);
        if (rc == COG_OK) rc = cog_config_get(txn, key, &value);
        if (rc == COG_ERROR_NOT_FOUND) continue;
        if (rc == COG_OK) rc = parse_limit(&limits[i], value, &profile->limits);
        if (rc != COG_OK) return rc;
    }
    return COG_OK;
}

struct model_choice {
    cog_config_txn_t *txn;
    const char *provider;
    char model[COG_SETTINGS_NAME_CAPACITY];
};
static cog_result_t choose_offered(void *opaque, const char *path, const char *model)
{
    (void)path;
    struct model_choice *choice = opaque;
    if (choice->model[0]) return COG_OK;
    char key[KEY_CAP];
    int n = snprintf(key, sizeof(key), "providers.%s.models.%s", choice->provider, model);
    size_t children;
    if (n < 0 || n >= KEY_CAP) return COG_ERROR_LIMIT;
    cog_result_t rc = cog_config_list(choice->txn, key, NULL, 0, &children);
    if (rc == COG_OK) memcpy(choice->model, model, strlen(model) + 1U);
    return rc == COG_ERROR_NOT_FOUND ? COG_OK : rc;
}
static cog_result_t consider_agent(struct model_choice *choice, const char *agent)
{
    if (choice->model[0]) return COG_OK;
    const char *models;
    cog_result_t rc = record_value(choice->txn, "agents", agent, "preferred-models", &models);
    if (rc == COG_OK) rc = cog_settings_visit_array(models, choose_offered, choice);
    return rc == COG_ERROR_NOT_FOUND ? COG_OK : rc;
}

struct profile_agents {
    struct model_choice *choice;
    cog_settings_profile_t *profile;
    bool prefer;
};
static cog_result_t resolve_profile_agent(void *opaque, const char *path, const char *name)
{
    (void)path;
    struct profile_agents *agents = opaque;
    cog_settings_profile_t *profile = agents->profile;
    if (profile->agent_count == COG_SETTINGS_PROFILE_AGENTS_MAX) return COG_ERROR_LIMIT;
    if (!cog_settings_v1_id(name, strlen(name))) return COG_ERROR_INVALID_ARG;
    for (size_t i = 0; i < profile->agent_count; ++i)
        if (!strcmp(profile->agents[i].name, name)) return COG_ERROR_INVALID_ARG;
    cog_settings_profile_agent_t *entry = &profile->agents[profile->agent_count++];
    memcpy(entry->name, name, strlen(name) + 1U);
    cog_config_txn_t *txn = agents->choice->txn;
    const char *file;
    cog_result_t rc = record_value(txn, "agents", name, "instructions", &file);
    if (rc == COG_OK) {
        memcpy(entry->instructions_file, file, strlen(file) + 1U);
        rc = copy_optional(txn, "agents", name, "tools", entry->tools);
    }
    if (rc == COG_OK && agents->prefer) rc = consider_agent(agents->choice, name);
    return rc;
}

static cog_result_t resolve_v1_profile(cog_config_txn_t *txn, const char *name,
    const char *model_override, const char *agent, cog_settings_profile_t *profile, cog_settings_limit_layers_t *layers,
    const cog_settings_overrides_t *overrides, cog_settings_selection_keys_t *keys)
{
    cog_result_t rc = resolve_defaults(txn, profile);
    if (rc != COG_OK) return rc;
    if (layers) layers->defaults = profile->limits;
    bool use_preferences = !name && !model_override;
    const char *provider, *model, *value;
    if (!name) name = profile->profile_name;
    if (!*name) return COG_ERROR_NOT_FOUND;
    rc = record_value(txn, "profiles", name, "provider", &provider);
    if (overrides && overrides->provider) provider = overrides->provider;
    if (rc == COG_OK) rc = resolve_connection(txn, provider, profile);
    if (rc == COG_OK) rc = record_value(txn, "profiles", name, "model", &model);
    if (rc != COG_OK) return rc;
    if (name != profile->profile_name)
        memcpy(profile->profile_name, name, strlen(name) + 1U);

    struct model_choice choice = { .txn = txn, .provider = provider };
    struct profile_agents agents = {
        .choice = &choice, .profile = profile, .prefer = use_preferences && !agent,
    };
    if (agent && use_preferences) rc = consider_agent(&choice, agent);
    if (rc == COG_OK) {
        if (overrides && overrides->agents) value = overrides->agents;
        else rc = record_value(txn, "profiles", name, "agents", &value);
        if (rc == COG_OK) rc = cog_settings_visit_array(value, resolve_profile_agent, &agents);
        else if (rc == COG_ERROR_NOT_FOUND) rc = COG_OK;
    }
    const char *selected = model_override ? model_override : choice.model[0] ? choice.model : model;
    if (rc == COG_OK) rc = cog_settings_v1_model(txn, provider, selected, profile, layers);
    if (rc == COG_OK && keys) memcpy(keys->model, selected, strlen(selected) + 1U);
    if (rc == COG_OK && layers) memcpy(layers->model, selected, strlen(selected) + 1U);
    if (rc == COG_OK) rc = resolve_limits(txn, "profiles", name, &profile->limits,
                                           layers ? &layers->profile : NULL);
    if (rc != COG_OK) return rc;
    if (overrides && overrides->prompt) {
        value = overrides->prompt;
        if (!*value) return COG_OK;
    } else rc = record_value(txn, "profiles", name, "system-prompt", &value);
    if (rc == COG_ERROR_NOT_FOUND) return COG_OK;
    if (rc == COG_OK) {
        const char *file;
        rc = record_value(txn, "prompts", value, "file", &file);
        if (rc == COG_OK) {
            memcpy(profile->system_prompt_file, file, strlen(file) + 1U);
            if (keys) memcpy(keys->prompt, value, strlen(value) + 1U);
        }
    }
    return rc;
}

static cog_result_t resolve_profile(cog_config_txn_t *txn, const char *name,
    const char *model_override, cog_settings_profile_t *profile, cog_settings_limit_layers_t *layers)
{
    const char *provider, *model, *prompt, *file;
    cog_result_t rc = name ? COG_OK : cog_config_get(txn, "profiles.selected", &name);
    if (rc == COG_OK) rc = record_value(txn, "profiles", name, "provider", &provider);
    if (rc == COG_OK) rc = resolve_connection(txn, provider, profile);
    if (rc != COG_OK) return rc;
    memcpy(profile->profile_name, name, strlen(name) + 1U);
    rc = record_value(txn, "profiles", name, "model", &model);
    if (rc == COG_OK) rc = resolve_limits(txn, "providers", provider, &profile->limits,
                                           layers ? &layers->provider : NULL);
    if (rc == COG_OK)
        rc = resolve_profile_model(txn, provider, model_override ? model_override : model, profile, layers);
    if (rc == COG_OK) rc = resolve_limits(txn, "profiles", name, &profile->limits,
                                           layers ? &layers->profile : NULL);
    if (rc != COG_OK) return rc;
    rc = record_value(txn, "profiles", name, "system-prompt", &prompt);
    if (rc == COG_ERROR_NOT_FOUND) return COG_OK;
    if (rc == COG_OK) rc = record_value(txn, "prompts", prompt, "file", &file);
    if (rc == COG_OK) memcpy(profile->system_prompt_file, file, strlen(file) + 1U);
    return rc;
}

cog_result_t cog_settings_resolve_provider(const char *directory, const char *name,
    cog_settings_profile_t *out)
{
    if (!directory || !name || !out) return COG_ERROR_NULL_PTR;
    cog_settings_profile_t profile = {0};
    cog_config_tree_t *tree = NULL;
    cog_config_txn_t *txn = NULL;
    cog_result_t rc = cog_settings_load_committed(directory, &tree);
    if (rc == COG_OK) rc = cog_config_begin(tree, &txn);
    if (rc == COG_OK) rc = resolve_connection(txn, name, &profile);
    cog_config_tree_free(tree);
    if (rc == COG_OK) *out = profile;
    return rc;
}

static cog_result_t profile_with_layers(const char *directory, const char *name,
    const char *model_override, cog_settings_profile_t *out, cog_settings_limit_layers_t *layers)
{
    if (!directory || !out) return COG_ERROR_NULL_PTR;
    cog_settings_profile_t profile = {0};
    cog_config_tree_t *tree = NULL;
    cog_config_txn_t *txn = NULL;
    cog_result_t rc = cog_settings_load_committed(directory, &tree);
    if (rc == COG_OK) rc = cog_config_begin(tree, &txn);
    if (rc == COG_OK) {
        if (cog_settings_v1_tree(txn)) rc = resolve_v1_profile(txn, name, model_override, NULL, &profile, layers, NULL, NULL);
        else rc = resolve_profile(txn, name, model_override, &profile, layers);
    }
    cog_config_tree_free(tree);
    if (rc == COG_OK) *out = profile;
    return rc;
}

cog_result_t cog_settings_resolve_selection(const char *directory, const char *name,
    const cog_settings_overrides_t *overrides, cog_settings_profile_t *out, cog_settings_selection_keys_t *keys)
{
    cog_settings_selection_keys_t selected = {0};
    if (!directory || !out || !overrides) return COG_ERROR_NULL_PTR;
    const char *ids[] = {name, overrides->provider, overrides->model,
        overrides->prompt && *overrides->prompt ? overrides->prompt : NULL};

    cog_config_tree_t *tree = NULL;
    cog_config_txn_t *txn = NULL;
    cog_settings_profile_t profile = {0};
    cog_result_t rc = cog_settings_load_committed(directory, &tree);
    if (rc == COG_OK) rc = cog_config_begin(tree, &txn);
    if (rc == COG_OK) {
        if (cog_settings_v1_tree(txn)) {
            for (size_t i = 0; i < sizeof(ids)/sizeof(ids[0]); ++i)
                if (ids[i] && !cog_settings_v1_id(ids[i],strlen(ids[i]))) rc = COG_ERROR_INVALID_ARG;
            if (rc == COG_OK) rc = resolve_v1_profile(txn, name, overrides->model, NULL, &profile, NULL, overrides, &selected);
        }
        else if (!overrides->provider && !overrides->prompt && !overrides->agents)
            rc = resolve_profile(txn, name, overrides->model, &profile, NULL);
        else rc = COG_ERROR_UNSUPPORTED;
    }
    if (rc == COG_OK && keys) *keys = selected;
    cog_config_tree_free(tree);
    if (rc == COG_OK) *out = profile;
    return rc;
}

cog_result_t cog_settings_resolve_profile(const char *directory, const char *name,
    const char *model_override, cog_settings_profile_t *out)
{
    return profile_with_layers(directory, name, model_override, out, NULL);
}

cog_result_t cog_settings_resolve_profile_limits(const char *directory, const char *name,
    const char *model_override, cog_settings_profile_t *out, cog_settings_limit_layers_t *layers)
{
    if (!layers) return COG_ERROR_NULL_PTR;
    cog_settings_limit_layers_t snapshot = {0};
    cog_result_t rc = profile_with_layers(directory, name, model_override, out, &snapshot);
    if (rc == COG_OK) *layers = snapshot;
    return rc;
}

cog_result_t cog_settings_resolve_agent_selection(const char *directory, const char *name,
    const char *profile_override, const char *model_override, cog_settings_agent_t *out, cog_settings_selection_keys_t *keys)
{
    cog_settings_selection_keys_t selected = {0};
    if (!directory || !name || !out) return COG_ERROR_NULL_PTR;
    cog_settings_agent_t agent = {0};
    cog_config_tree_t *tree = NULL;
    cog_config_txn_t *txn = NULL;
    const char *source;
    char preferred[COG_SETTINGS_NAME_CAPACITY];
    cog_result_t rc = cog_settings_load_committed(directory, &tree);
    if (rc == COG_OK) rc = cog_config_begin(tree, &txn);
    if (rc == COG_OK) rc = record_value(txn, "agents", name, "instructions", &source);
    if (rc == COG_OK) memcpy(agent.instructions_file, source, strlen(source) + 1U);
    bool versioned = rc == COG_OK && cog_settings_v1_tree(txn);
    if (versioned) rc = copy_optional(txn, "agents", name, "tools", agent.tools);
    if (rc == COG_OK && !versioned && !profile_override) {
        const char *names;
        rc = record_value(txn, "agents", name, "preferred-profiles", &names);
        if (rc == COG_OK) {
            size_t first = strcspn(names, " ");
            if (!name_ok(names, first)) rc = COG_ERROR_INVALID_ARG;
            else {
                memcpy(preferred, names, first);
                preferred[first] = '\0';
                profile_override = preferred;
            }
        } else if (rc == COG_ERROR_NOT_FOUND) rc = COG_OK;
    }
    if (rc == COG_OK) {
        if (versioned) rc = resolve_v1_profile(txn, profile_override, model_override, name, &agent.profile,NULL, NULL, &selected);
        else rc = resolve_profile(txn, profile_override, model_override, &agent.profile,NULL);
    }
    cog_config_tree_free(tree);
    if (rc == COG_OK && keys) *keys = selected;
    if (rc == COG_OK) *out = agent;
    return rc;
}

cog_result_t cog_settings_resolve_agent(const char *directory, const char *name,
    const char *profile_override, const char *model_override, cog_settings_agent_t *out)
{
    return cog_settings_resolve_agent_selection(directory,name,profile_override,model_override,out,NULL);
}

cog_result_t cog_settings_resolve_defaults(const char *directory, cog_settings_profile_t *out)
{
    if (!directory || !out) return COG_ERROR_NULL_PTR;
    cog_settings_profile_t defaults = {0};
    cog_config_tree_t *tree = NULL;
    cog_config_txn_t *txn = NULL;
    cog_result_t rc = cog_settings_load_committed(directory, &tree);
    if (rc == COG_OK) rc = cog_config_begin(tree, &txn);
    if (rc == COG_OK) rc = resolve_defaults(txn, &defaults);
    cog_config_tree_free(tree);
    if (rc == COG_OK) *out = defaults;
    return rc;
}

static cog_result_t validate_provider_url(cog_settings_t *s, const char *path, const char *url)
{
    const char *api, *contract;
    char record[KEY_CAP], key[KEY_CAP];
    cog_result_t rc = sibling_value(s, path, "api", &api);
    if (rc != COG_OK || !name_ok(api, strlen(api))) return COG_ERROR_INVALID_ARG;
    rc = join(record, "apis", api);
    if (rc == COG_OK) rc = join(key, record, "contract");
    if (rc != COG_OK) return rc;
    if (cog_config_get(s->candidate, key, &contract) != COG_OK) return COG_ERROR_INVALID_ARG;
    const struct api_scheme_policy *policy = policy_for(contract);
    if (!policy) return COG_ERROR_UNSUPPORTED;
    return base_url_valid(url, policy->allow_http) ? COG_OK : COG_ERROR_INVALID_ARG;
}
static cog_result_t validate_leaf(void *opaque, const char *path, const char *value)
{
    cog_settings_t *s = opaque;
    memcpy(s->invalid_field, path, strlen(path) + 1U);
    const struct field *f = lookup(path);
    if (!f) return COG_ERROR_INVALID_ARG;
    if (f->reference && reference_exists(s, f->reference, value) != COG_OK) return COG_ERROR_INVALID_ARG;
    const char *key = strrchr(path, '.') + 1;
    for (size_t i = 0; i < sizeof(limits) / sizeof(limits[0]); ++i) {
        if (strcmp(key, strrchr(limits[i].key, '.') + 1)) continue;
        cog_result_t rc = parse_limit(&limits[i], value, NULL);
        if (rc != COG_OK) return rc;
    }
    if (!strcmp(key, "parallel-tool-calls") && strcmp(value, "true") && strcmp(value, "false"))
        return COG_ERROR_INVALID_ARG;
    if (!strcmp(key, "base-url")) {
        cog_result_t rc = validate_provider_url(s, path, value);
        if (rc != COG_OK) return rc;
    }
    if (!strcmp(key, "contract") && !policy_for(value))
        return COG_ERROR_UNSUPPORTED;
    if (!strcmp(key, "revision") && strcmp(value, "1")) return COG_ERROR_UNSUPPORTED;
    if (!strcmp(f->pattern, "profiles.*.model")) {
        char collection[KEY_CAP];
        cog_result_t rc = model_collection(s, path, collection);
        if (rc != COG_OK) return COG_ERROR_INVALID_ARG;
        size_t count = 0;
        rc = cog_config_list(s->candidate, collection, NULL, 0, &count);
        if (rc != COG_OK && rc != COG_ERROR_NOT_FOUND) return rc;
        if (count && reference_exists(s, collection, value) != COG_OK) return COG_ERROR_INVALID_ARG;
    }
    if (!strcmp(key, "preferred-profiles")) {
        char names[VALUE_CAP];
        memcpy(names, value, strlen(value) + 1U);
        char *save = NULL;
        for (char *name = strtok_r(names, " ", &save); name; name = strtok_r(NULL, " ", &save))
            if (reference_exists(s, "profiles", name) != COG_OK) return COG_ERROR_INVALID_ARG;
    }
    return check_required(s, path);
}
static cog_result_t discard_file(cog_settings_t *s)
{
    if (unlinkat(s->dir, s->draft, 0) && errno != ENOENT) return COG_ERROR_IO;
    if (fsync(s->dir)) return COG_ERROR_INDETERMINATE;
    s->staged = false;
    return COG_OK;
}
static cog_result_t replace_view(cog_settings_t *s, cog_config_txn_t **dest, cog_config_txn_t *source)
{
    cog_config_rollback(*dest);
    cog_result_t rc = cog_config_begin(s->tree, dest);
    return rc == COG_OK ? walk(source, "", copy_leaf, *dest) : rc;
}
static cog_result_t compare_base(void *opaque, const char *path, const char *value)
{
    const char *other;
    cog_result_t rc = cog_config_get(opaque, path, &other);
    if (rc == COG_ERROR_NOT_FOUND || (rc == COG_OK && strcmp(other, value)))
        return COG_ERROR_AGAIN;
    return rc;
}

cog_result_t cog_settings_validate(cog_settings_t *s)
{
    if (!s) return COG_ERROR_NULL_PTR;
    if (s->failed) return COG_ERROR_INVALID_STATE;
    s->invalid_field[0] = 0;
    if (s->base_revision != s->revision) return COG_ERROR_AGAIN;
    if (s->json || cog_settings_v1_tree(s->base)) {
        cog_result_t rc = walk(s->base, "", compare_base, s->running);
        if (rc == COG_OK) rc = walk(s->running, "", compare_base, s->base);
        if (rc != COG_OK) return rc;
    }
    if (s->json || cog_settings_v1_tree(s->candidate))
        return cog_settings_v1_validate(s->candidate, s->invalid_field);
    if (!s->staged) return COG_OK;
    cog_result_t rc = walk(s->candidate, "", validate_leaf, s);
    if (rc == COG_OK) s->invalid_field[0] = 0;
    return rc;
}

cog_result_t cog_settings_commit(cog_settings_t *s)
{
    if (!s) return COG_ERROR_NULL_PTR;
    if (s->failed) return COG_ERROR_INVALID_STATE;
    if (!s->staged) return cog_settings_validate(s);
    cog_result_t rc = cog_settings_validate(s);
    if (rc != COG_OK) return rc;
    if (s->revision == UINT64_MAX) return COG_ERROR_LIMIT;
    bool json = s->json || cog_settings_v1_tree(s->candidate);
    /* Prepare in-memory post-commit views before publishing on disk. */
    rc = replace_view(s, &s->running, s->candidate);
    if (rc == COG_OK) rc = replace_view(s, &s->base, s->candidate);
    if (rc == COG_OK) rc = persist(s, false, s->candidate);
    if (rc == COG_OK) {
        s->json = json;
        s->base_revision = json ? 0 : s->revision + 1U;
        s->revision = s->base_revision;
        if (discard_file(s) != COG_OK) rc = COG_ERROR_INDETERMINATE;
    }
    if (rc != COG_OK) s->failed = true;
    return rc;
}
const char *cog_settings_invalid_field(const cog_settings_t *s)
{
    return s ? s->invalid_field : "";
}
cog_result_t cog_settings_revert(cog_settings_t *s)
{
    if (!s) return COG_ERROR_NULL_PTR;
    if (s->failed) return COG_ERROR_INVALID_STATE;
    if (!s->staged) return COG_OK;
    cog_result_t rc = replace_view(s, &s->candidate, s->running);
    if (rc == COG_OK) rc = replace_view(s, &s->base, s->running);
    if (rc == COG_OK) rc = discard_file(s);
    if (rc != COG_OK) s->failed = true;
    else s->base_revision = s->revision;
    return rc;
}
