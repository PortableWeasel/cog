/* Immutable session assets. Reserved file sizes include framing. Each page
 * has its own checksum so a range read needs at most one page of scratch. */
#define MEDIA_PAGE 16384U
#define MEDIA_HEADER 64U
#define MEDIA_FILE "media."
#define MEDIA_STAGE ".media-stage."
#define MEDIA_NAME_BYTES (sizeof(MEDIA_STAGE) + COG_STORE_MEDIA_ID_BYTES)
#define MEDIA_SESSION_BYTES (128U * 1024U * 1024U)
#define MEDIA_DOMAIN_BYTES (512U * 1024U * 1024U)
#define MEDIA_SESSION_COUNT 128U
#define MEDIA_DOMAIN_COUNT 1024U

static const char *const media_types[] = {
    "image/png", "image/jpeg", "image/webp", "audio/wav", "audio/mpeg",
    "video/mp4", "video/webm"
};
enum media_format { MEDIA_PNG, MEDIA_JPEG, MEDIA_WEBP, MEDIA_WAV,
    MEDIA_MPEG, MEDIA_MP4, MEDIA_WEBM };

struct cog_media_writer {
    cog_store_t *store;
    cog_media_writer_t *next;
    char session[ID_CAP + 1U], id[COG_STORE_MEDIA_ID_BYTES];
    cog_store_owner_t owner;
    unsigned char prefix[16];
    size_t size, limit, type;
    uint64_t page_checksum;
    int fd, dir;
    bool sealed, renamed, published, failed, released;
};
static bool media_valid_id(const char *id)
{
    if (strnlen(id, COG_STORE_MEDIA_ID_BYTES) != COG_STORE_MEDIA_ID_BYTES - 1U) return false;
    for (size_t i = 0; id[i]; ++i)
        if (!(id[i] >= '0' && id[i] <= '9') && !(id[i] >= 'a' && id[i] <= 'f')) return false;
    return true;
}

static cog_result_t media_id_new(char id[COG_STORE_MEDIA_ID_BYTES])
{
    unsigned char raw[16];
    static const char hex[] = "0123456789abcdef";
    for (size_t at = 0; at < sizeof(raw);) {
        ssize_t n = getrandom(raw + at, sizeof(raw) - at, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return COG_ERROR_IO;
        at += (size_t)n;
    }
    for (size_t i = 0U; i < sizeof(raw); ++i) {
        id[2U * i] = hex[raw[i] >> 4U];
        id[2U * i + 1U] = hex[raw[i] & 15U];
    }
    id[32] = '\0';
    return COG_OK;
}

static size_t media_file_bytes(size_t size)
{
    return MEDIA_HEADER + size + ((size + MEDIA_PAGE - 1U) / MEDIA_PAGE) * 8U;
}
static uint64_t media_page_seed(const char *id, size_t page)
{
    unsigned char ordinal[8];
    put64(ordinal, page);
    return checksum_append(checksum((const unsigned char *)id, 32U), ordinal, sizeof(ordinal));
}
static bool media_signature(const cog_media_writer_t *w)
{
    const unsigned char *p = w->prefix;
    size_t n = w->size;
    switch (w->type) {
    case MEDIA_PNG: return n >= 16U && !memcmp(p, "\211PNG\r\n\032\n", 8U) &&
        !memcmp(p + 8U, "\0\0\0\rIHDR", 8U);
    case MEDIA_JPEG: return n >= 4U && p[0] == 0xff && p[1] == 0xd8 && p[2] == 0xff;
    case MEDIA_WEBP:
    case MEDIA_WAV: {
        if (n < 12U || memcmp(p, "RIFF", 4U)) return false;
        uint32_t riff = (uint32_t)p[4] | ((uint32_t)p[5] << 8U) |
            ((uint32_t)p[6] << 16U) | ((uint32_t)p[7] << 24U);
        return riff == n - 8U && !memcmp(p + 8U, w->type == MEDIA_WEBP ? "WEBP" : "WAVE", 4U);
    }
    case MEDIA_MPEG: return (n >= 10U && !memcmp(p, "ID3", 3U)) ||
        (n >= 4U && p[0] == 0xff && (p[1] & 0xe0U) == 0xe0U && (p[1] & 6U) != 0U);
    case MEDIA_MP4: return n >= 16U && !memcmp(p + 4U, "ftyp", 4U);
    case MEDIA_WEBM: return n >= 8U && !memcmp(p, "\032\105\337\243", 4U);
    default: return false;
    }
}

/* Both reservation creation and promotion take the stable domain lock. Active
 * stages hold a separate flock from construction through abort or publication. */
typedef struct media_quota {
    size_t session_bytes, all_bytes, session_count, all_count;
} media_quota_t;
static cog_result_t media_charge(media_quota_t *q, bool own, size_t bytes)
{
    if (bytes > MEDIA_DOMAIN_BYTES - q->all_bytes || q->all_count >= MEDIA_DOMAIN_COUNT ||
        (own && (bytes > MEDIA_SESSION_BYTES - q->session_bytes || q->session_count >= MEDIA_SESSION_COUNT)))
        return COG_ERROR_LIMIT;
    q->all_bytes += bytes; ++q->all_count;
    if (own) { q->session_bytes += bytes; ++q->session_count; }
    return COG_OK;
}

static cog_result_t media_scan_dir(int dir, bool own, media_quota_t *quota)
{
    directory_cursor_t files;
    cog_result_t rc = directory_open(dir, &files);
    if (rc != COG_OK) return rc;
    const char *name;
    while ((rc = directory_next(&files, &name)) == COG_OK && name != NULL) {
        bool stage = !strncmp(name, MEDIA_STAGE, sizeof(MEDIA_STAGE) - 1U);
        if (!stage && strncmp(name, MEDIA_FILE, sizeof(MEDIA_FILE) - 1U)) continue;
        const char *id = name + (stage ? sizeof(MEDIA_STAGE) - 1U : sizeof(MEDIA_FILE) - 1U);
        if (!media_valid_id(id)) continue;
        struct stat st;
        int fd = openat(dir, name, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) {
            if (errno == ENOENT) continue;
            rc = COG_ERROR_IO; break;
        }
        if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_nlink > 1 || st.st_size < 0 ||
            (uintmax_t)st.st_size > media_file_bytes(COG_STORE_MEDIA_MAX_BYTES)) rc = COG_ERROR_IO;
        else if (stage && st.st_nlink == 0) { /* Concurrent writer aborted. */ }
        else if (stage && flock(fd, LOCK_EX | LOCK_NB) == 0) {
            if (unlinkat(dir, name, 0) && errno != ENOENT) rc = COG_ERROR_IO;
        } else if (stage && errno != EWOULDBLOCK) rc = COG_ERROR_IO;
        else rc = media_charge(quota, own, (size_t)st.st_size);
        (void)close(fd);
        if (rc != COG_OK) break;
    }
    (void)close(files.fd);
    return rc;
}
static cog_result_t media_reserve(cog_media_writer_t *w, int base)
{
    media_quota_t quota = {0};
    cog_result_t rc = media_charge(&quota, true, media_file_bytes(w->limit));
    if (rc != COG_OK) return rc;
    if (w->store->backend == &cog_store_null_backend) {
        for (cog_media_writer_t *p = w->store->media; p != NULL; p = p->next) {
            rc = media_charge(&quota, !strcmp(w->session, p->session),
                media_file_bytes(p->published ? p->size : p->limit));
            if (rc != COG_OK) break;
        }
        return rc;
    }
    directory_cursor_t sessions;
    rc = directory_open(base, &sessions);
    if (rc != COG_OK) return rc;
    const char *id;
    while ((rc = directory_next(&sessions, &id)) == COG_OK && id != NULL) {
        if (valid_id(id) != COG_OK) continue;
        int dir = openat(base, id, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (dir < 0) {
            if (errno == ELOOP || errno == ENOENT || errno == ENOTDIR) continue;
            rc = COG_ERROR_IO; break;
        }
        rc = media_scan_dir(dir, !strcmp(w->session, id), &quota);
        (void)close(dir);
        if (rc != COG_OK) break;
    }
    (void)close(sessions.fd);
    return rc;
}

static cog_result_t media_authority(cog_media_writer_t *w, bool initial)
{
    manifest_t m;
    cog_result_t rc = manifest_read(w->dir, &m);
    if (rc != COG_OK) return rc;
    if (!m.present || !m.generation) return COG_ERROR_NOT_FOUND;
    cog_store_owner_guard_t *g = find_guard(w->store, w->session);
    if ((w->store->require_owner || m.owner.epoch) &&
        (!g || g->blocked || g->recovery || !same_owner(g->owner, m.owner))) return COG_ERROR_DENIED;
    if (!initial && !same_owner(w->owner, m.owner)) return COG_ERROR_DENIED;
    w->owner = m.owner;
    return COG_OK;
}
static void media_name(char name[MEDIA_NAME_BYTES], const char *prefix, const char *id)
{
    (void)snprintf(name, MEDIA_NAME_BYTES, "%s%s", prefix, id);
}
static cog_result_t media_file_begin(cog_media_writer_t *w)
{
    int base, domain;
    cog_result_t rc = domain_lock(w->store, &base, &domain);
    if (rc != COG_OK) return rc;
    w->dir = openat(base, w->session, O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW | O_RDONLY);
    if (w->dir < 0) rc = errno == ENOENT ? COG_ERROR_NOT_FOUND : COG_ERROR_IO;
    if (rc == COG_OK) rc = media_authority(w, true);
    if (rc == COG_OK) rc = media_reserve(w, base);
    if (rc == COG_OK) {
        char stage[MEDIA_NAME_BYTES];
        media_name(stage, MEDIA_STAGE, w->id);
        w->fd = openat(w->dir, stage, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (w->fd < 0) rc = errno == EEXIST ? COG_ERROR_AGAIN : COG_ERROR_IO;
        else if (flock(w->fd, LOCK_EX | LOCK_NB) ||
            ftruncate(w->fd, (off_t)media_file_bytes(w->limit))) rc = COG_ERROR_IO;
    }
    (void)close(domain); (void)close(base);
    return rc;
}
cog_result_t cog_store_media_begin(cog_store_t *s, const char *session, const char *mime,
    size_t max_bytes, cog_media_writer_t **out)
{
    if (!out) return COG_ERROR_NULL_PTR;
    *out = NULL;
    if (!s || !session || !mime) return COG_ERROR_NULL_PTR;
    if (valid_id(session) != COG_OK || !max_bytes) return COG_ERROR_INVALID_ARG;
    if (max_bytes > COG_STORE_MEDIA_MAX_BYTES) return COG_ERROR_LIMIT;
    if (s->backend != &cog_store_file_backend && s->backend != &cog_store_null_backend)
        return COG_ERROR_UNSUPPORTED;
    size_t type = 0;
    while (type < sizeof(media_types) / sizeof(media_types[0]) && strcmp(mime, media_types[type])) ++type;
    if (type == sizeof(media_types) / sizeof(media_types[0])) return COG_ERROR_UNSUPPORTED;
    cog_media_writer_t *w = calloc(1U, sizeof(*w));
    if (!w) return COG_ERROR_NOMEM;
    w->dir = -1; w->fd = -1; w->type = type; w->store = s; w->limit = max_bytes;
    memcpy(w->session, session, strlen(session) + 1U);
    cog_result_t rc = media_id_new(w->id);
    if (rc == COG_OK && s->backend == &cog_store_file_backend) rc = media_file_begin(w);
    else if (rc == COG_OK) {
        rc = media_reserve(w, -1);
        if (rc == COG_OK) {
            w->fd = memfd_create("cog-media", MFD_CLOEXEC);
            if (w->fd < 0) rc = COG_ERROR_IO;
        }
    }
    if (rc == COG_OK && lseek(w->fd, MEDIA_HEADER, SEEK_SET) < 0) rc = COG_ERROR_IO;
    w->next = s->media; s->media = w;
    if (rc != COG_OK) cog_store_media_abort(w);
    else { w->page_checksum = media_page_seed(w->id, 0U); *out = w; }
    return rc;
}
static cog_result_t media_end_page(cog_media_writer_t *w)
{
    unsigned char encoded[8];
    put64(encoded, w->page_checksum);
    w->page_checksum = media_page_seed(w->id, w->size / MEDIA_PAGE);
    return io_write(w->fd, encoded, sizeof(encoded));
}
cog_result_t cog_store_media_write(cog_media_writer_t *w, const void *data, size_t n)
{
    if (!w || (!data && n)) return COG_ERROR_NULL_PTR;
    if (w->sealed || w->failed || w->released) return COG_ERROR_INVALID_STATE;
    if (n > w->limit - w->size) return COG_ERROR_LIMIT;
    const unsigned char *p = data;
    if (w->size < sizeof(w->prefix) && n) {
        size_t count = sizeof(w->prefix) - w->size;
        memcpy(w->prefix + w->size, p, count < n ? count : n);
    }
    while (n) {
        size_t count = MEDIA_PAGE - w->size % MEDIA_PAGE;
        if (count > n) count = n;
        cog_result_t rc = io_write(w->fd, p, count);
        if (rc == COG_OK) {
            w->page_checksum = checksum_append(w->page_checksum, p, count);
            w->size += count;
            if (!(w->size % MEDIA_PAGE)) rc = media_end_page(w);
        }
        if (rc != COG_OK) { w->failed = true; return rc; }
        n -= count; p += count;
    }
    return COG_OK;
}
static cog_result_t media_seal(cog_media_writer_t *w)
{
    if (!media_signature(w)) return COG_ERROR_PROTOCOL;
    cog_result_t rc = COG_OK;
    if (w->size % MEDIA_PAGE) rc = media_end_page(w);
    unsigned char header[MEDIA_HEADER] = {0};
    memcpy(header, "COGMD1", 6U);
    put64(header + 8U, w->size);
    put64(header + 16U, w->type);
    memcpy(header + 24U, w->id, 32U);
    put64(header + 56U, checksum(header, 56U));
    if (rc == COG_OK && (ftruncate(w->fd, (off_t)media_file_bytes(w->size)) ||
        lseek(w->fd, 0, SEEK_SET) < 0)) rc = COG_ERROR_IO;
    if (rc == COG_OK) rc = io_write(w->fd, header, sizeof(header));
    if (rc == COG_OK && w->dir >= 0 && fsync(w->fd)) rc = COG_ERROR_IO;
    if (rc != COG_OK) w->failed = true;
    else w->sealed = true;
    return rc;
}
cog_result_t cog_store_media_finish(cog_media_writer_t *w, char id[COG_STORE_MEDIA_ID_BYTES],
    size_t *byte_size)
{
    if (!w || !id || !byte_size) return COG_ERROR_NULL_PTR;
    if (w->released || w->failed) return COG_ERROR_INVALID_STATE;
    cog_result_t rc = w->sealed ? COG_OK : media_seal(w);
    if (rc != COG_OK) return rc;
    if (!w->published && w->dir >= 0) {
        int base, domain;
        rc = domain_lock(w->store, &base, &domain);
        if (rc != COG_OK) return rc;
        rc = media_authority(w, false);
        if (rc == COG_OK && !w->renamed) {
            char stage[MEDIA_NAME_BYTES], name[MEDIA_NAME_BYTES];
            media_name(stage, MEDIA_STAGE, w->id); media_name(name, MEDIA_FILE, w->id);
            if (renameat2(w->dir, stage, w->dir, name, RENAME_NOREPLACE)) rc = COG_ERROR_IO;
            else w->renamed = true;
        }
        if (rc == COG_OK && fsync(w->dir)) rc = COG_ERROR_IO;
        (void)close(domain); (void)close(base);
    }
    if (rc == COG_OK) {
        w->published = true;
        memcpy(id, w->id, COG_STORE_MEDIA_ID_BYTES); *byte_size = w->size;
    }
    return rc;
}
void cog_store_media_abort(cog_media_writer_t *w)
{
    if (!w) return;
    if (w->store->backend == &cog_store_null_backend && w->published) {
        w->released = true; return;
    }
    if (w->fd >= 0) {
        if (w->dir >= 0 && !w->renamed) {
            char stage[MEDIA_NAME_BYTES]; media_name(stage, MEDIA_STAGE, w->id);
            (void)unlinkat(w->dir, stage, 0);
        }
        (void)close(w->fd);
    }
    if (w->dir >= 0) (void)close(w->dir);
    cog_media_writer_t **link = &w->store->media;
    while (*link != w) link = &(*link)->next;
    *link = w->next;
    free(w);
}
static void media_store_close(cog_store_t *s)
{
    while (s->media) {
        /* Transient retained assets use the writer's memory-backed descriptor. */
        cog_media_writer_t *w = s->media;
        w->published = false;
        cog_store_media_abort(w);
    }
}
static cog_result_t media_pread(int fd, void *buf, size_t size, size_t offset)
{
    unsigned char *p = buf;
    while (size > 0U) {
        ssize_t n = pread(fd, p, size, (off_t)offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return COG_ERROR_IO;
        p += (size_t)n; offset += (size_t)n; size -= (size_t)n;
    }
    return COG_OK;
}
static cog_result_t media_read_pages(int fd, const char *id, size_t offset,
    void *buffer, size_t capacity, size_t *written, size_t *total, const char **mime)
{
    unsigned char header[MEDIA_HEADER];
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_nlink > 1 || st.st_size < MEDIA_HEADER)
        return COG_ERROR_IO;
    cog_result_t rc = media_pread(fd, header, sizeof(header), 0U);
    if (rc != COG_OK) return rc;
    uint64_t size64 = get64(header + 8U);
    if (memcmp(header, "COGMD1\0\0", 8U) || get64(header + 56U) != checksum(header, 56U) ||
        memcmp(header + 24U, id, 32U) || get64(header + 16U) >= sizeof(media_types) / sizeof(media_types[0]) ||
        !size64 || size64 > COG_STORE_MEDIA_MAX_BYTES ||
        (uintmax_t)st.st_size != media_file_bytes((size_t)size64)) return COG_ERROR_PROTOCOL;
    size_t size = (size_t)size64;
    if (offset > size) return COG_ERROR_INVALID_ARG;
    size_t want = size - offset;
    if (want > capacity) want = capacity;
    for (size_t n = 0U; n < want;) {
        unsigned char page[MEDIA_PAGE + 8U];
        size_t page_id = offset / MEDIA_PAGE, skip = offset % MEDIA_PAGE;
        size_t length = size - page_id * MEDIA_PAGE;
        if (length > MEDIA_PAGE) length = MEDIA_PAGE;
        rc = media_pread(fd, page, length + 8U, MEDIA_HEADER + page_id * (MEDIA_PAGE + 8U));
        if (rc != COG_OK) return rc;
        if (checksum_append(media_page_seed(id, page_id), page, length) != get64(page + length)) return COG_ERROR_PROTOCOL;
        size_t take = length - skip;
        if (take > want - n) take = want - n;
        memcpy((unsigned char *)buffer + n, page + skip, take);
        n += take; offset += take;
    }
    if (mime) *mime = media_types[get64(header + 16U)];
    *written = want; *total = size;
    return COG_OK;
}
static cog_result_t media_read(cog_store_t *s, const char *session, const char *id,
    size_t offset, void *buffer, size_t capacity, size_t *written, size_t *total, const char **mime)
{
    if (!s || !session || !id || (!buffer && capacity) || !written || !total) return COG_ERROR_NULL_PTR;
    if (valid_id(session) != COG_OK || !media_valid_id(id)) return COG_ERROR_INVALID_ARG;
    if (s->backend == &cog_store_null_backend) {
        for (cog_media_writer_t *w = s->media; w; w = w->next)
            if (w->published && !strcmp(w->id, id) && !strcmp(w->session, session))
                return media_read_pages(w->fd, id, offset, buffer, capacity, written, total, mime);
        return COG_ERROR_NOT_FOUND;
    }
    if (s->backend != &cog_store_file_backend) return COG_ERROR_UNSUPPORTED;
    int dir = session_dir(s, session);
    if (dir < 0) return errno == ENOENT ? COG_ERROR_NOT_FOUND : COG_ERROR_IO;
    char name[MEDIA_NAME_BYTES]; media_name(name, MEDIA_FILE, id);
    int fd = openat(dir, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    int saved = errno; (void)close(dir);
    if (fd < 0) return saved == ENOENT ? COG_ERROR_NOT_FOUND : COG_ERROR_IO;
    cog_result_t rc = media_read_pages(fd, id, offset, buffer, capacity, written, total, mime);
    (void)close(fd);
    return rc;
}

cog_result_t cog_store_media_read(cog_store_t *s, const char *session, const char *id,
    size_t offset, void *buffer, size_t capacity, size_t *written, size_t *total)
{
    return media_read(s, session, id, offset, buffer, capacity, written, total, NULL);
}
cog_result_t cog_store_media_info(cog_store_t *s, const char *session, const char *id,
    const char **mime, size_t *size)
{
    if (!mime) return COG_ERROR_NULL_PTR;
    size_t written;
    return media_read(s, session, id, 0U, NULL, 0U, &written, size, mime);
}
