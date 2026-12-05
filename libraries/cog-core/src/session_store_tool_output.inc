/* File-backend tool output is immutable and separate from transcript payloads.
 * Hold the ownership-domain lock during quota reservation and publication. */
#define TOOL_OUTPUT_PREFIX "tool-output."
#define TOOL_OUTPUT_STAGE ".tool-output.tmp"

static void tool_output_name(char name[80], uint64_t node, size_t index)
{
    (void)snprintf(name, 80U, TOOL_OUTPUT_PREFIX "%" PRIu64 ".%zu", node, index);
}

static cog_result_t output_quota(int base, const char *session, size_t bytes)
{
    directory_cursor_t sessions;
    cog_result_t rc = directory_open(base, &sessions);
    if (rc != COG_OK) return rc;
    size_t all_bytes = bytes, all_count = 1U;
    const char *id;
    while ((rc = directory_next(&sessions, &id)) == COG_OK && id) {
        if (valid_id(id) != COG_OK) continue;
        int dir = openat(base, id, O_DIRECTORY | O_NOFOLLOW | O_RDONLY | O_CLOEXEC);
        if (dir < 0) {
            if (errno == ENOTDIR || errno == ELOOP || errno == ENOENT) continue;
            rc = COG_ERROR_IO; break;
        }
        directory_cursor_t files;
        rc = directory_open(dir, &files);
        if (rc == COG_OK) {
            size_t own_bytes = bytes, own_count = 1U;
            bool own = strcmp(id, session) == 0;
            const char *name;
            while ((rc = directory_next(&files, &name)) == COG_OK && name) {
                if (strncmp(name, TOOL_OUTPUT_PREFIX, sizeof(TOOL_OUTPUT_PREFIX) - 1U) &&
                    strcmp(name, TOOL_OUTPUT_STAGE)) continue;
                struct stat st;
                if (fstatat(dir, name, &st, AT_SYMLINK_NOFOLLOW) || !S_ISREG(st.st_mode) ||
                    st.st_size < 0 || (uintmax_t)st.st_size > COG_STORE_TOOL_OUTPUT_BYTES) {
                    rc = COG_ERROR_IO; break;
                }
                all_bytes += (size_t)st.st_size;
                own_bytes += (size_t)st.st_size;
                ++all_count; ++own_count;
                if (all_bytes > 64U * 1024U * 1024U || all_count > 1024U ||
                    (own && (own_bytes > 16U * 1024U * 1024U || own_count > 256U))) {
                    rc = COG_ERROR_LIMIT; break;
                }
            }
            (void)close(files.fd);
        }
        (void)close(dir);
        if (rc != COG_OK) break;
    }
    (void)close(sessions.fd);
    return rc;
}

static cog_result_t write_tool_output(int base, int dir, const char *id, const char *name,
    const unsigned char *data, size_t size)
{
    int fd = openat(dir, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd >= 0) {
        /* Retried publication may encounter exactly its previous result. */
        struct stat st;
        cog_result_t rc = COG_ERROR_INVALID_STATE;
        if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_nlink == 1 &&
            st.st_size >= 0 && (uintmax_t)st.st_size == size) {
            unsigned char block[4096];
            rc = COG_OK;
            for (size_t at = 0; at < size;) {
                size_t n = size - at;
                if (n > sizeof(block)) n = sizeof(block);
                ssize_t got = read(fd, block, n);
                if (got < 0 && errno == EINTR) continue;
                if (got <= 0 || memcmp(block, data + at, (size_t)got)) {
                    rc = COG_ERROR_INVALID_STATE; break;
                }
                at += (size_t)got;
            }
        }
        (void)close(fd);
        return rc == COG_OK && fsync(dir) ? COG_ERROR_IO : rc;
    }
    if (errno != ENOENT) return COG_ERROR_IO;
    if (unlinkat(dir, TOOL_OUTPUT_STAGE, 0) && errno != ENOENT) return COG_ERROR_IO;
    cog_result_t rc = output_quota(base, id, size);
    if (rc != COG_OK) return rc;
    fd = openat(dir, TOOL_OUTPUT_STAGE, O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return COG_ERROR_IO;
    rc = io_write(fd, data, size);
    if (rc == COG_OK && fsync(fd)) rc = COG_ERROR_IO;
    if (close(fd) && rc == COG_OK) rc = COG_ERROR_IO;
    if (rc == COG_OK && renameat(dir, TOOL_OUTPUT_STAGE, dir, name)) rc = COG_ERROR_IO;
    if (rc != COG_OK) (void)unlinkat(dir, TOOL_OUTPUT_STAGE, 0);
    return rc == COG_OK && fsync(dir) ? COG_ERROR_IO : rc;
}

cog_result_t cog_store_tool_output_save(cog_store_t *s, const char *id, uint64_t node,
    size_t index, const void *data, size_t size)
{
    if (!s || !id || !data) return COG_ERROR_NULL_PTR;
    if (!node || !size || valid_id(id) != COG_OK) return COG_ERROR_INVALID_ARG;
    if (size > COG_STORE_TOOL_OUTPUT_BYTES) return COG_ERROR_LIMIT;
    if (s->backend != &cog_store_file_backend) return COG_ERROR_UNSUPPORTED;
    int base, domain;
    cog_result_t rc = domain_lock(s, &base, &domain);
    if (rc != COG_OK) return rc;
    int dir = openat(base, id, O_DIRECTORY | O_NOFOLLOW | O_RDONLY | O_CLOEXEC);
    if (dir < 0) rc = errno == ENOENT ? COG_ERROR_NOT_FOUND : COG_ERROR_IO;
    else {
        manifest_t m;
        rc = manifest_read(dir, &m);
        cog_store_owner_guard_t *g = find_guard(s, id);
        if (rc == COG_OK && (!m.present || !m.generation)) rc = COG_ERROR_NOT_FOUND;
        if (rc == COG_OK && (s->require_owner || m.owner.epoch) &&
            (!g || g->recovery || g->blocked || !same_owner(g->owner, m.owner))) rc = COG_ERROR_DENIED;
        char name[80]; tool_output_name(name, node, index);
        if (rc == COG_OK) rc = write_tool_output(base, dir, id, name, data, size);
        (void)close(dir);
    }
    (void)close(domain); (void)close(base);
    return rc;
}

cog_result_t cog_store_tool_output_read(cog_store_t *s, const char *id, uint64_t node,
    size_t index, size_t offset, void *buffer, size_t capacity, size_t *written, size_t *total)
{
    if (!s || !id || (!buffer && capacity) || !written || !total) return COG_ERROR_NULL_PTR;
    if (!node || valid_id(id) != COG_OK) return COG_ERROR_INVALID_ARG;
    if (s->backend != &cog_store_file_backend) return COG_ERROR_UNSUPPORTED;
    int dir = session_dir(s, id);
    if (dir < 0) return errno == ENOENT ? COG_ERROR_NOT_FOUND : COG_ERROR_IO;
    char name[80]; tool_output_name(name, node, index);
    int fd = openat(dir, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    int saved = errno;
    (void)close(dir);
    if (fd < 0) return saved == ENOENT ? COG_ERROR_NOT_FOUND : COG_ERROR_IO;
    struct stat st;
    cog_result_t rc = COG_OK;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_nlink != 1 || st.st_size < 0 ||
        (uintmax_t)st.st_size > COG_STORE_TOOL_OUTPUT_BYTES) rc = COG_ERROR_IO;
    else if (offset > (size_t)st.st_size) rc = COG_ERROR_INVALID_ARG;
    else {
        size_t size = (size_t)st.st_size, n = size - offset;
        if (n > capacity) n = capacity;
        for (size_t at = 0; at < n;) {
            ssize_t got = pread(fd, (unsigned char *)buffer + at, n - at, (off_t)(offset + at));
            if (got < 0 && errno == EINTR) continue;
            if (got <= 0) { rc = COG_ERROR_IO; break; }
            at += (size_t)got;
        }
        if (rc == COG_OK) { *written = n; *total = size; }
    }
    (void)close(fd);
    return rc;
}
