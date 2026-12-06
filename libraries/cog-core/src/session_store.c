/** @file session_store.c
 * @brief Constructor-bounded immutable transactions and same-host fencing.
 */
#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L
#include "cog/session_store.h"
#include "cog/session_pages.h"
#include "cog/session_summary.h"
#include "session_store_codec.h"
#include "session_store_file.h"
#include "session_internal.h"
#include "page_receipts.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#define STORE_CAP ((size_t)16 * 1024U * 1024U)
#define ID_CAP 128U
#define MAN_SIZE 64U
#define MAN_LOG_SIZE 88U
#define MAN_DRAFT_SIZE 112U
#define MAN_PAGE_SIZE 136U
#define GEN_SIZE 40U
#define LOG_HEADER_SIZE 56U
#define DOMAIN ".cog-domain.lock"
#define ANCHOR ".owner.lock"
#define MANIFEST "manifest.bin"
#define TRANSACTIONS "transactions.bin"
#define STREAM_DRAFT "stream-draft.bin"

_Static_assert(sizeof(off_t) >= sizeof(int64_t), "file store requires large file offsets");

typedef struct manifest {
    uint64_t generation, size, checksum;
    cog_store_owner_t owner;
    bool present;
    uint64_t first_transaction, last_start, legacy_generation;
    uint64_t draft_parent, draft_size, draft_checksum;
    uint64_t page_generation, page_offset, page_previous;
} manifest_t;
struct cog_store_owner_guard {
    cog_store_t *store;
    struct cog_store_owner_guard *next;
    char id[ID_CAP + 1U];
    cog_store_owner_t owner;
    void *backend_guard;
    int fd;
    uint64_t stream_parent;
    size_t borrowers;
    bool recovery, blocked;
};
struct cog_store {
    const cog_store_vtable_t *backend;
    void *context;
    char *base;
    size_t capacity, wire_capacity, max_sessions;
    unsigned char *write_buffer, *read_buffer, *scratch, *compare_buffer;
    bool auto_save, require_owner, recover_tail;
    cog_store_owner_guard_t *guards;
    cog_media_writer_t *media;
};

static const char *const legacy_names[] = {
    "meta.json", "nodes.jsonl", "index.bin",
    "meta.json.tmp", "nodes.jsonl.tmp", "index.bin.tmp"
};
cog_result_t cog_store_file_legacy_probe(int dir, cog_store_legacy_files_t *out)
{
    if (out == NULL) return COG_ERROR_NULL_PTR;
    cog_store_legacy_files_t found = {0};
    for (size_t i = 0U; i < sizeof(legacy_names) / sizeof(legacy_names[0]); ++i) {
        struct stat info;
        if (fstatat(dir, legacy_names[i], &info, AT_SYMLINK_NOFOLLOW) == 0) {
            found.present = true;
            if (i == 0U) found.metadata = true;
        } else if (errno != ENOENT) return COG_ERROR_IO;
    }
    *out = found;
    return COG_OK;
}

static cog_result_t valid_id(const char *id)
{
    if (id == NULL) return COG_ERROR_NULL_PTR;
    size_t n = strlen(id);
    if (n > ID_CAP) return COG_ERROR_OVERFLOW;
    if (n == 0U || strcmp(id, ".") == 0 || strcmp(id, "..") == 0 || strcmp(id, DOMAIN) == 0)
        return COG_ERROR_INVALID_ARG;
    for (size_t i = 0U; i < n; ++i)
        if ((unsigned char)id[i] < 32U || (unsigned char)id[i] == 127U || id[i] == '/' || id[i] == '\\')
            return COG_ERROR_INVALID_ARG;
    return COG_OK;
}
static uint64_t checksum_append(uint64_t h, const unsigned char *p, size_t n)
{
    for (size_t i = 0U; i < n; ++i) { h ^= p[i]; h *= UINT64_C(1099511628211); }
    return h;
}
static uint64_t checksum(const unsigned char *p, size_t n)
{ return checksum_append(UINT64_C(14695981039346656037), p, n); }
static void put64(unsigned char *p, uint64_t n)
{ for (unsigned i = 0U; i < 8U; ++i) p[i] = (unsigned char)(n >> (i * 8U)); }
static uint64_t get64(const unsigned char *p)
{
    uint64_t n = 0U;
    for (unsigned i = 0U; i < 8U; ++i) n |= (uint64_t)p[i] << (i * 8U);
    return n;
}
static bool same_owner(cog_store_owner_t a, cog_store_owner_t b)
{ return a.epoch == b.epoch && a.instance_id == b.instance_id; }
static cog_result_t io_write(int fd, const unsigned char *p, size_t n)
{
    while (n != 0U) {
        ssize_t k = write(fd, p, n);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return COG_ERROR_IO;
        p += (size_t)k; n -= (size_t)k;
    }
    return COG_OK;
}
static cog_result_t read_at(int dir, const char *name, unsigned char *p, size_t cap, size_t *size)
{
    int fd = openat(dir, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return errno == ENOENT ? COG_ERROR_NOT_FOUND : COG_ERROR_IO;
    struct stat st;
    cog_result_t rc = COG_OK;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) rc = COG_ERROR_IO;
    else if ((uintmax_t)st.st_size > (uintmax_t)cap) rc = COG_ERROR_LIMIT;
    else {
        size_t n = (size_t)st.st_size, at = 0U;
        while (at < n) {
            ssize_t k = read(fd, p + at, n - at);
            if (k < 0 && errno == EINTR) continue;
            if (k <= 0) { rc = COG_ERROR_IO; break; }
            at += (size_t)k;
        }
        unsigned char extra;
        if (rc == COG_OK && read(fd, &extra, 1U) != 0) rc = COG_ERROR_IO;
        if (rc == COG_OK) *size = n;
    }
    if (close(fd) != 0 && rc == COG_OK) rc = COG_ERROR_IO;
    return rc;
}
static int open_base(cog_store_t *s, bool create)
{
    if (create && mkdir(s->base, 0700) != 0 && errno != EEXIST) return -1;
    int base = open(s->base, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (base < 0 || !create) return base;
    /* Persist the configured store root's directory entry before any durable
     * owner/data success. Confirm even when mkdir returns EEXIST: an earlier
     * attempt may have created the root then failed this parent fsync. Opening
     * the actual parent's descriptor also handles relative/trailing-slash paths
     * without allocating or guessing a pathname split. */
    int parent = openat(base, "..", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (parent < 0) { int saved = errno; (void)close(base); errno = saved; return -1; }
    if (fsync(parent) != 0) {
        int saved = errno; (void)close(parent); (void)close(base); errno = saved; return -1;
    }
    (void)close(parent); return base;
}
static cog_result_t domain_lock(cog_store_t *s, int *base, int *lock)
{
    *base = open_base(s, true);
    *lock = -1;
    if (*base < 0) return COG_ERROR_IO;
    *lock = openat(*base, DOMAIN, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (*lock < 0 || flock(*lock, LOCK_EX | LOCK_NB) != 0) {
        cog_result_t rc = errno == EWOULDBLOCK ? COG_ERROR_AGAIN : COG_ERROR_IO;
        if (*lock >= 0) (void)close(*lock);
        (void)close(*base); *base = -1; *lock = -1; return rc;
    }
    if (fsync(*lock) != 0 || fsync(*base) != 0) {
        (void)close(*lock); (void)close(*base); *base = -1; *lock = -1; return COG_ERROR_IO;
    }
    return COG_OK;
}
/* All writers create/open the anchor under the stable ownership-domain lock.
 * No path in this implementation replaces or unlinks either lock inode. */
static cog_result_t session_lock(cog_store_t *s, const char *id, int *dir, int *lock)
{
    int base, domain;
    *dir = -1; *lock = -1;
    cog_result_t rc = domain_lock(s, &base, &domain);
    if (rc != COG_OK) return rc;
    if (mkdirat(base, id, 0700) != 0 && errno != EEXIST) rc = COG_ERROR_IO;
    if (rc == COG_OK) {
        *dir = openat(base, id, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (*dir < 0) rc = COG_ERROR_IO;
    }
    if (rc == COG_OK) {
        *lock = openat(*dir, ANCHOR, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (*lock < 0) rc = COG_ERROR_IO;
        else if (flock(*lock, LOCK_EX | LOCK_NB) != 0)
            rc = errno == EWOULDBLOCK ? COG_ERROR_AGAIN : COG_ERROR_IO;
        else if (fsync(*lock) != 0 || fsync(*dir) != 0 || fsync(base) != 0) rc = COG_ERROR_IO;
    }
    (void)close(domain); (void)close(base);
    if (rc != COG_OK) {
        if (*lock >= 0) (void)close(*lock);
        if (*dir >= 0) (void)close(*dir);
        *lock = -1; *dir = -1;
    }
    return rc;
}
static int session_dir(cog_store_t *s, const char *id)
{
    int base = open_base(s, false);
    if (base < 0) return -1;
    int dir = openat(base, id, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    int saved = errno; (void)close(base); errno = saved;
    return dir;
}
static cog_result_t manifest_read(int dir, manifest_t *m)
{
    unsigned char p[MAN_PAGE_SIZE]; size_t n = 0U;
    cog_result_t rc = read_at(dir, MANIFEST, p, sizeof(p), &n);
    if (rc == COG_ERROR_NOT_FOUND) { *m = (manifest_t){0}; return COG_OK; }
    if (rc == COG_ERROR_LIMIT) return COG_ERROR_IO;
    if (rc != COG_OK) return rc;
    bool draft = n == MAN_DRAFT_SIZE && memcmp(p, "COGMAN4\0", 8U) == 0;
    bool paged = n == MAN_PAGE_SIZE && memcmp(p, "COGMAN5\0", 8U) == 0;
    bool logged = paged || draft || (n == MAN_LOG_SIZE && memcmp(p, "COGMAN3\0", 8U) == 0);
    if ((!logged && (n != MAN_SIZE || memcmp(p, "COGMAN2\0", 8U) != 0)) ||
        get64(p + n - 8U) != checksum(p, n - 8U)) return COG_ERROR_IO;
    if (get64(p + 8U) != (paged ? 5U : draft ? 4U : logged ? 3U : 2U)) return COG_ERROR_UNSUPPORTED;
    manifest_t v = {.generation = get64(p + 16U), .size = get64(p + 24U),
        .checksum = get64(p + 32U), .owner = {get64(p + 40U), get64(p + 48U)}, .present = true};
    if (logged) {
        v.first_transaction = get64(p + 56U); v.last_start = get64(p + 64U);
        v.legacy_generation = get64(p + 72U);
        if (v.first_transaction == 0U || v.first_transaction > v.generation ||
            v.legacy_generation >= v.first_transaction || v.size > (uint64_t)INT64_MAX ||
            v.last_start > v.size || v.size - v.last_start < LOG_HEADER_SIZE ||
            ((v.generation == v.first_transaction) != (v.last_start == 0U))) return COG_ERROR_PROTOCOL;
    }
    if (paged) {
        v.page_generation = get64(p + 104U); v.page_offset = get64(p + 112U);
        v.page_previous = get64(p + 120U);
        if (v.page_generation <= v.first_transaction || v.page_generation > v.generation ||
            !v.page_offset || v.page_offset > v.last_start) return COG_ERROR_PROTOCOL;
    }
    if (draft || (paged && get64(p + 88U))) {
        v.draft_parent = get64(p + 80U); v.draft_size = get64(p + 88U);
        v.draft_checksum = get64(p + 96U);
        if (v.draft_parent == 0U || v.draft_size == 0U || v.draft_size > (uint64_t)INT64_MAX ||
            v.owner.epoch == 0U) return COG_ERROR_PROTOCOL;
    }
    if ((v.owner.epoch == 0U) != (v.owner.instance_id == 0U) ||
        (v.generation == 0U && (v.size != 0U || v.checksum != 0U)) ||
        (v.generation == 0U && v.owner.epoch == 0U)) return COG_ERROR_PROTOCOL;
    *m = v; return COG_OK;
}
static void generation_name(char *p, size_t cap, uint64_t g)
{ (void)snprintf(p, cap, "generation-%020" PRIu64 ".bin", g); }
static cog_result_t manifest_publish(int dir, const manifest_t *m, bool *published)
{
    *published = false;
    const char *tmp = ".manifest.tmp";
    bool logged = m->first_transaction != 0U;
    bool draft = m->draft_size != 0U;
    bool paged = m->page_generation != 0U;
    size_t size = paged ? MAN_PAGE_SIZE : draft ? MAN_DRAFT_SIZE : logged ? MAN_LOG_SIZE : MAN_SIZE;
    unsigned char p[MAN_PAGE_SIZE] = {0};
    (void)memcpy(p, paged ? "COGMAN5\0" : draft ? "COGMAN4\0" : logged ? "COGMAN3\0" : "COGMAN2\0", 8U);
    put64(p + 8U, paged ? 5U : draft ? 4U : logged ? 3U : 2U);
    put64(p + 16U, m->generation); put64(p + 24U, m->size); put64(p + 32U, m->checksum);
    put64(p + 40U, m->owner.epoch); put64(p + 48U, m->owner.instance_id);
    if (logged) {
        put64(p + 56U, m->first_transaction); put64(p + 64U, m->last_start);
        put64(p + 72U, m->legacy_generation);
    }
    if (draft) {
        put64(p + 80U, m->draft_parent); put64(p + 88U, m->draft_size);
        put64(p + 96U, m->draft_checksum);
    }
    if (paged) {
        put64(p + 104U, m->page_generation); put64(p + 112U, m->page_offset);
        put64(p + 120U, m->page_previous);
    }
    put64(p + size - 8U, checksum(p, size - 8U));
    /* Detach a stale temporary name before exclusive creation. */
    if (unlinkat(dir, tmp, 0) != 0 && errno != ENOENT) return COG_ERROR_IO;
    int fd = openat(dir, tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return COG_ERROR_IO;
    cog_result_t rc = io_write(fd, p, size);
    if (rc == COG_OK && fsync(fd) != 0) rc = COG_ERROR_IO;
    if (close(fd) != 0 && rc == COG_OK) rc = COG_ERROR_IO;
    if (rc == COG_OK) {
        if (renameat(dir, tmp, dir, MANIFEST) != 0) rc = COG_ERROR_IO;
        else *published = true;
    }
    if (rc != COG_OK) (void)unlinkat(dir, tmp, 0);
    if (rc == COG_OK && fsync(dir) != 0) rc = COG_ERROR_IO;
    return rc;
}
static cog_result_t durable_confirm(int dir, const manifest_t *m)
{
    char name[64];
    if (m->generation != 0U) {
        if (m->first_transaction == 0U) generation_name(name, sizeof(name), m->generation);
        int fd = openat(dir, m->first_transaction != 0U ? TRANSACTIONS : name,
            O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) return COG_ERROR_IO;
        int status = fsync(fd); (void)close(fd);
        if (status != 0) return COG_ERROR_IO;
    }
    int fd = openat(dir, MANIFEST, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return COG_ERROR_IO;
    int status = fsync(fd); (void)close(fd);
    return status == 0 && fsync(dir) == 0 ? COG_OK : COG_ERROR_IO;
}
static cog_result_t legacy_generation_read(cog_store_t *s, int dir, uint64_t g,
    const manifest_t *authoritative, cog_session_snapshot_t *snapshot)
{
    char name[64]; size_t n = 0U;
    generation_name(name, sizeof(name), g);
    cog_result_t rc = read_at(dir, name, s->read_buffer, s->capacity, &n);
    if (rc == COG_ERROR_NOT_FOUND && authoritative != NULL) return COG_ERROR_IO;
    if (rc != COG_OK) return rc;
    const unsigned char *p = s->read_buffer;
    if (n < GEN_SIZE || memcmp(p, "COGGEN2\0", 8U) != 0 || get64(p + 8U) != g ||
        get64(p + 16U) != (uint64_t)(n - GEN_SIZE) || get64(p + 32U) != checksum(p, 32U) ||
        get64(p + 24U) != checksum(p + GEN_SIZE, n - GEN_SIZE)) return COG_ERROR_IO;
    if (authoritative != NULL && (authoritative->size != (uint64_t)n ||
        authoritative->checksum != checksum(p, n))) return COG_ERROR_IO;
    cog_store_codec_workspace_t w = {s->scratch, s->capacity, 0U};
    return cog_store_codec_decode(p + GEN_SIZE, n - GEN_SIZE, &w, snapshot);
}
typedef struct log_frame {
    size_t size;
    uint64_t payload_checksum, previous_checksum, snapshot_size;
    bool page_start;
} log_frame_t;

static cog_result_t log_read_bytes(void *context, uint64_t offset, unsigned char *output, size_t size)
{
    const int fd = *(const int *)context;
    while (size != 0U) {
        ssize_t n = pread(fd, output, size, (off_t)offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return COG_ERROR_IO;
        output += (size_t)n; size -= (size_t)n; offset += (uint64_t)n;
    }
    return COG_OK;
}

static cog_result_t log_read_header(int *fd, uint64_t start, uint64_t end, uint64_t generation,
    unsigned char *p, log_frame_t *frame)
{
    if (start > end || end - start < LOG_HEADER_SIZE) return COG_ERROR_IO;
    cog_result_t rc = log_read_bytes(fd, start, p, LOG_HEADER_SIZE);
    if (rc != COG_OK) return rc;
    uint64_t size = get64(p + 16U), snapshot_size = get64(p + 32U);
    bool page = memcmp(p, "COGPAG1\0", 8U) == 0;
    if ((!page && memcmp(p, "COGTXN1\0", 8U) != 0) || get64(p + 8U) != generation ||
        size == 0U || size > SIZE_MAX - LOG_HEADER_SIZE || size > end - start - LOG_HEADER_SIZE ||
        snapshot_size <= GEN_SIZE || get64(p + 48U) != checksum(p, 48U)) return COG_ERROR_IO;
    *frame = (log_frame_t){(size_t)size + LOG_HEADER_SIZE, get64(p + 24U),
        get64(p + 40U), snapshot_size, page};
    return COG_OK;
}

static cog_result_t log_read_frame(cog_store_t *s, int *fd, uint64_t start, uint64_t end,
    uint64_t generation, log_frame_t *frame)
{
    unsigned char *p = s->write_buffer;
    cog_result_t rc = log_read_header(fd, start, end, generation, p, frame);
    if (rc != COG_OK) return rc;
    if (frame->size > s->wire_capacity || frame->snapshot_size > s->capacity) return COG_ERROR_LIMIT;
    const size_t size = frame->size - LOG_HEADER_SIZE;
    rc = log_read_bytes(fd, start + LOG_HEADER_SIZE, p + LOG_HEADER_SIZE, size);
    if (rc == COG_OK && frame->payload_checksum != checksum(p + LOG_HEADER_SIZE, size)) rc = COG_ERROR_IO;
    return rc;
}

static cog_result_t log_locate(int *fd, const manifest_t *m, uint64_t generation, uint64_t *start)
{
    if (generation == m->generation) {
        *start = m->last_start;
        return COG_OK;
    }
    unsigned char header[LOG_HEADER_SIZE];
    uint64_t at = 0U;
    for (uint64_t g = m->first_transaction; g < generation; ++g) {
        log_frame_t frame;
        cog_result_t rc = log_read_header(fd, at, m->size, g, header, &frame);
        if (rc != COG_OK) return rc;
        at += frame.size;
    }
    *start = at;
    return COG_OK;
}

/* Locate a self-contained page without materializing any older page. Each
 * reset is one full transaction. The preceding generation remains immutable. */
static cog_result_t log_page_base(int *fd, const manifest_t *m, uint64_t target,
    uint64_t *first, uint64_t *offset, uint64_t *previous)
{
    unsigned char header[LOG_HEADER_SIZE];
    uint64_t at = 0U;
    *first = m->first_transaction;
    *offset = 0U;
    *previous = 0U;
    if (!m->page_generation) return COG_OK;
    if (target >= m->page_generation) {
        *first = m->page_generation; *offset = m->page_offset; *previous = m->page_previous;
        return COG_OK;
    }
    for (uint64_t g = m->first_transaction; ; ++g) {
        log_frame_t frame;
        cog_result_t rc = log_read_header(fd, at, m->size, g, header, &frame);
        if (rc != COG_OK) return rc;
        if (frame.page_start) {
            *first = g;
            *offset = at;
            *previous = frame.previous_checksum;
        }
        if (g == target) return COG_OK;
        at += frame.size;
    }
}

static cog_result_t log_replay(cog_store_t *s, int *fd, const manifest_t *m, uint64_t generation,
    cog_session_snapshot_t *out)
{
    uint64_t start = 0U;
    cog_result_t rc = log_locate(fd, m, generation, &start);
    if (rc != COG_OK) return rc;
    log_frame_t frame;
    rc = log_read_frame(s, fd, start, m->size, generation, &frame);
    if (rc != COG_OK) return rc;
    const uint64_t end = start + frame.size;
    const uint64_t target_checksum = checksum(s->write_buffer, frame.size);
    if (generation == m->generation && (end != m->size || target_checksum != m->checksum))
        return COG_ERROR_IO;
    const unsigned char *payload = s->write_buffer + LOG_HEADER_SIZE;
    cog_store_codec_workspace_t ranges = {s->compare_buffer, s->capacity, 0U};
    cog_store_log_index_t index;
    uint64_t first, at, previous;
    rc = log_page_base(fd, m, generation, &first, &at, &previous);
    if (rc != COG_OK) return rc;
    const uint64_t base = at;
    rc = cog_store_log_index_init(&index, payload, frame.size - LOG_HEADER_SIZE, start == base, &ranges);
    if (rc != COG_OK) return rc;
    for (uint64_t g = first; ; ++g) {
        /* A first-generation target is already in the transaction buffer. */
        if (start != base) {
            rc = log_read_frame(s, fd, at, end, g, &frame);
            if (rc != COG_OK) return rc;
        }
        if (frame.previous_checksum != previous || (at == start) != (g == generation))
            return COG_ERROR_IO;
        previous = checksum(s->write_buffer, frame.size);
        if (g == generation && (at + frame.size != end || previous != target_checksum)) return COG_ERROR_IO;
        rc = cog_store_log_index_apply(&index, payload, frame.size - LOG_HEADER_SIZE, at + LOG_HEADER_SIZE);
        if (rc != COG_OK) return rc;
        if (g == generation) break;
        at += frame.size;
        if (at > start) return COG_ERROR_IO;
    }
    cog_store_codec_workspace_t bytes = {s->read_buffer, s->wire_capacity, 0U};
    cog_store_codec_workspace_t descriptors = {s->scratch, s->capacity, 0U};
    return cog_store_log_materialize(&index, log_read_bytes, fd, &bytes, &descriptors, out);
}

static cog_result_t generation_read(cog_store_t *s, int dir, uint64_t g,
    const manifest_t *m, cog_session_snapshot_t *out)
{
    if (g == 0U || g > m->generation) return COG_ERROR_NOT_FOUND;
    if (m->first_transaction == 0U)
        return legacy_generation_read(s, dir, g, g == m->generation ? m : NULL, out);
    if (g < m->first_transaction)
        return g > m->legacy_generation ? COG_ERROR_NOT_FOUND :
            legacy_generation_read(s, dir, g, NULL, out);
    int fd = openat(dir, TRANSACTIONS, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return COG_ERROR_IO;
    struct stat st;
    cog_result_t rc = fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ? COG_ERROR_IO :
        log_replay(s, &fd, m, g, out);
    (void)close(fd);
    return rc;
}

static cog_result_t append_synced(int dir, const char *name, uint64_t start,
    const unsigned char *p, size_t size)
{
    if (size > (uint64_t)INT64_MAX - start) return COG_ERROR_LIMIT;
    int flags = O_WRONLY | O_APPEND | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW;
    int fd = openat(dir, name, start == 0U ? flags | O_CREAT : flags, 0600);
    if (fd < 0) return COG_ERROR_IO;
    struct stat st;
    cog_result_t rc = COG_OK;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_nlink != 1 ||
        st.st_size < (off_t)start) rc = COG_ERROR_IO;
    /* Only a failed, unpublished tail may be removed. Readers of any
     * committed manifest can continue reading their immutable prefix. */
    if (rc == COG_OK && st.st_size > (off_t)start && ftruncate(fd, (off_t)start) != 0) rc = COG_ERROR_IO;
    if (rc == COG_OK) rc = io_write(fd, p, size);
    if (rc == COG_OK && fsync(fd) != 0) rc = COG_ERROR_IO;
    if (close(fd) != 0 && rc == COG_OK) rc = COG_ERROR_IO;
    if (rc == COG_OK && start == 0U && fsync(dir) != 0) rc = COG_ERROR_IO;
    return rc;
}

static cog_result_t log_append(int dir, manifest_t *m, uint64_t generation,
    unsigned char *p, size_t payload_size, size_t snapshot_size, bool page_start)
{
    const bool starting = m->first_transaction == 0U;
    const uint64_t start = starting ? 0U : m->size;
    const size_t size = payload_size + LOG_HEADER_SIZE;
    (void)memcpy(p, page_start ? "COGPAG1\0" : "COGTXN1\0", 8U);
    put64(p + 8U, generation); put64(p + 16U, payload_size);
    put64(p + 24U, checksum(p + LOG_HEADER_SIZE, payload_size));
    put64(p + 32U, snapshot_size); put64(p + 40U, starting ? 0U : m->checksum);
    put64(p + 48U, checksum(p, 48U));

    cog_result_t rc = append_synced(dir, TRANSACTIONS, start, p, size);
    if (rc != COG_OK) return rc;

    if (starting) {
        m->legacy_generation = m->generation;
        m->first_transaction = generation;
    }
    if (page_start) {
        m->page_generation = generation; m->page_offset = start; m->page_previous = m->checksum;
    }
    m->generation = generation;
    m->last_start = start;
    m->size = start + size;
    m->checksum = checksum(p, size);
    return COG_OK;
}

static cog_result_t legacy_read(cog_store_t *s, int dir, const char *id,
    cog_store_load_mode_t mode, cog_session_snapshot_t *v, cog_store_load_report_t *report)
{
    size_t mn = 0U, nn = 0U;
    cog_store_legacy_files_t files;
    cog_result_t rc = cog_store_file_legacy_probe(dir, &files);
    if (rc != COG_OK) return rc;
    if (!files.metadata) return files.present ? COG_ERROR_UNSUPPORTED : COG_ERROR_NOT_FOUND;
    rc = read_at(dir, "meta.json", s->write_buffer, s->capacity, &mn);
    if (rc != COG_OK) return rc;
    rc = read_at(dir, "nodes.jsonl", s->read_buffer, s->capacity, &nn);
    if (rc != COG_OK) return rc == COG_ERROR_NOT_FOUND ? COG_ERROR_IO : rc;
    cog_store_codec_workspace_t w = {s->scratch, s->capacity, 0U};
    return cog_store_codec_decode_v1(id, s->write_buffer, mn, s->read_buffer, nn,
        mode, s->recover_tail, &w, v, report);
}
static bool job_pending(cog_tool_job_state_t state)
{
    return state == COG_TOOL_JOB_INTENT || state == COG_TOOL_JOB_ACCEPTED ||
        state == COG_TOOL_JOB_INDETERMINATE;
}
static size_t pending_jobs(const cog_session_snapshot_t *v)
{
    size_t count = 0U;
    for (size_t i = 0U; i < v->tool_job_count; ++i)
        if (job_pending(v->tool_jobs[i].state)) ++count;
    return count;
}
static bool uncertainty(const cog_session_snapshot_t *v)
{
    if (pending_jobs(v) != 0U) return true;
    for (size_t i = 0U; i < v->ledger_count; ++i)
        if (v->ledger[i].state == COG_TOOL_EXECUTION_STARTED ||
            v->ledger[i].state == COG_TOOL_EXECUTION_INDETERMINATE) return true;
    return false;
}
static bool unresolved(const cog_session_snapshot_t *v)
{
    for (size_t i = 0U; i < v->ledger_count; ++i)
        if (v->ledger[i].state == COG_TOOL_EXECUTION_PROPOSED ||
            v->ledger[i].state == COG_TOOL_EXECUTION_STARTED ||
            v->ledger[i].state == COG_TOOL_EXECUTION_INDETERMINATE) return true;
    return false;
}
static bool str_eq(const char *a, const char *b)
{ return a == NULL || b == NULL ? a == b : strcmp(a, b) == 0; }
static bool bytes_eq(const void *a, size_t an, const void *b, size_t bn)
{ return an == bn && (an == 0U || (a != NULL && b != NULL && memcmp(a, b, an) == 0)); }
/* Compare a complete immutable node using the canonical codec, avoiding native
 * padding, pointer identity and accidentally omitted structured fields. */
static bool node_equal(cog_store_t *s, const cog_node_data_t *a, const cog_node_data_t *b)
{
    if (a->context_binding_id != b->context_binding_id) return false;
    cog_node_data_t av = *a, bv = *b;
    cog_message_t am = {0}, bm = {0};
    if (av.message == NULL && av.role <= COG_NODE_ASSISTANT) {
        am.role = (cog_message_role_t)av.role; am.content = av.content; am.content_len = av.content_len; av.message = &am;
    }
    if (bv.message == NULL && bv.role <= COG_NODE_ASSISTANT) {
        bm.role = (cog_message_role_t)bv.role; bm.content = bv.content; bm.content_len = bv.content_len; bv.message = &bm;
    }
    cog_session_snapshot_t v = {.session_id = "node", .nodes = &av, .node_count = 1U};
    size_t an = 0U, bn = 0U;
    if (cog_store_codec_encode(&v, s->write_buffer, s->capacity, &an) != COG_OK) return false;
    /* read_buffer and scratch hold the committed decoded data. The constructor
     * reserves a separate comparison buffer so full-capacity records still fit. */
    v.nodes = &bv;
    if (cog_store_codec_encode(&v, s->compare_buffer, s->capacity, &bn) != COG_OK) return false;
    return an == bn && memcmp(s->write_buffer, s->compare_buffer, an) == 0;
}
static const cog_node_data_t *node_find(const cog_session_snapshot_t *v, uint64_t id)
{
    for (size_t i = 0U; i < v->node_count; ++i) if (v->nodes[i].node_id == id) return &v->nodes[i];
    return NULL;
}
static const cog_tool_ledger_record_t *ledger_find(const cog_session_snapshot_t *v,
    uint64_t assistant, const char *id)
{
    for (size_t i = 0U; i < v->ledger_count; ++i)
        if (v->ledger[i].assistant_node_id == assistant && str_eq(v->ledger[i].call_id, id)) return &v->ledger[i];
    return NULL;
}
static bool audit_equal(const cog_tool_audit_record_t *a, const cog_tool_audit_record_t *b)
{
    return a->sequence == b->sequence && a->previous == b->previous && a->next == b->next &&
        a->explicit_reconciliation == b->explicit_reconciliation &&
        bytes_eq(a->evidence, a->evidence_len, b->evidence, b->evidence_len);
}
static bool recovery_result(const cog_session_snapshot_t *old, const cog_session_snapshot_t *now,
    const cog_node_data_t *n, bool recovery)
{
    if (n->message == NULL || n->message->role != COG_MESSAGE_ROLE_TOOL) return false;
    const cog_node_data_t *a = node_find(now, n->parent_id);
    while (a != NULL && a->role != COG_NODE_ASSISTANT) a = node_find(now, a->parent_id);
    if (a == NULL) return false;
    const cog_tool_ledger_record_t *l = ledger_find(old, a->node_id, n->message->tool_call_id);
    return l != NULL && ((!recovery && l->state == COG_TOOL_EXECUTION_PROPOSED) ||
        l->state == COG_TOOL_EXECUTION_STARTED || l->state == COG_TOOL_EXECUTION_INDETERMINATE);
}
static bool indeterminate(const cog_session_snapshot_t *v);
static bool context_history(const cog_session_snapshot_t *v)
{
    if (v->context_count != 0U || v->context_binding_count != 0U || v->context_high_water != 0U ||
        v->context_binding_high_water != 0U || v->selected_context_binding_id != 0U) return true;
    for (size_t i = 0U; i < v->node_count; ++i) if (v->nodes[i].context_binding_id != 0U) return true;
    return false;
}
static cog_result_t context_monotonic(const cog_session_snapshot_t *old,
    const cog_session_snapshot_t *now, bool recovery)
{
    if (now->context_count < old->context_count || now->context_binding_count < old->context_binding_count ||
        now->context_high_water < old->context_high_water ||
        now->context_binding_high_water < old->context_binding_high_water) return COG_ERROR_INVALID_STATE;
    for (size_t i = 0U; i < old->context_count; ++i) {
        const cog_session_context_t *a = &old->contexts[i], *b = &now->contexts[i];
        if (a->context_id != b->context_id || !str_eq(a->namespace_id, b->namespace_id) ||
            a->format != b->format || !bytes_eq(a->data, a->data_bytes, b->data, b->data_bytes)) return COG_ERROR_INVALID_STATE;
    }
    for (size_t i = old->context_count; i < now->context_count; ++i)
        if (now->contexts[i].context_id <= old->context_high_water) return COG_ERROR_INVALID_STATE;
    for (size_t i = 0U; i < old->context_binding_count; ++i) {
        const cog_session_context_binding_t *a = &old->context_bindings[i], *b = &now->context_bindings[i];
        if (a->binding_id != b->binding_id || a->previous_binding_id != b->previous_binding_id ||
            a->anchor_node_id != b->anchor_node_id || a->context_id != b->context_id) return COG_ERROR_INVALID_STATE;
    }
    for (size_t i = old->context_binding_count; i < now->context_binding_count; ++i)
        if (now->context_bindings[i].binding_id <= old->context_binding_high_water) return COG_ERROR_INVALID_STATE;
    if (recovery && (now->context_count != old->context_count ||
        now->context_high_water != old->context_high_water ||
        now->context_binding_high_water != old->context_binding_high_water)) return COG_ERROR_INVALID_STATE;
    if (pending_jobs(old) != 0U) {
        const cog_tool_job_record_t *job = &old->tool_jobs[old->tool_job_count - 1U];
        bool accepted = old->turn_event_count && job->state == COG_TOOL_JOB_ACCEPTED && !recovery;
        if (!accepted && (now->selected_context_binding_id != old->selected_context_binding_id ||
            now->context_binding_count != old->context_binding_count)) return COG_ERROR_INVALID_STATE;
        if (accepted && now->selected_context_binding_id != old->selected_context_binding_id &&
            (now->context_binding_count == old->context_binding_count ||
             now->context_bindings[old->context_binding_count].previous_binding_id != old->selected_context_binding_id))
            return COG_ERROR_INVALID_STATE;
        const cog_node_data_t *ancestor = node_find(now, now->active_node_id);
        while (ancestor != NULL && ancestor->node_id != old->active_node_id)
            ancestor = node_find(now, ancestor->parent_id);
        if (ancestor == NULL) return COG_ERROR_INVALID_STATE;
    }
    bool old_unresolved_remains = false;
    for (size_t i = 0U; i < old->ledger_count; ++i) {
        const cog_tool_ledger_record_t *l = &old->ledger[i];
        if (l->state != COG_TOOL_EXECUTION_PROPOSED && l->state != COG_TOOL_EXECUTION_STARTED &&
            l->state != COG_TOOL_EXECUTION_INDETERMINATE) continue;
        const cog_tool_ledger_record_t *next = ledger_find(now, l->assistant_node_id, l->call_id);
        if (next != NULL && (next->state == COG_TOOL_EXECUTION_PROPOSED || next->state == COG_TOOL_EXECUTION_STARTED ||
            next->state == COG_TOOL_EXECUTION_INDETERMINATE)) old_unresolved_remains = true;
    }
    if ((recovery || old_unresolved_remains) &&
        (now->context_binding_count != old->context_binding_count ||
         now->selected_context_binding_id != old->selected_context_binding_id)) return COG_ERROR_INVALID_STATE;
    return COG_OK;
}

static bool same_outcome(const cog_tool_output_t *a, const cog_tool_output_t *b)
{
    if (a == NULL || b == NULL) return a == b;
    return a->status == b->status && a->exit_status == b->exit_status &&
        a->exit_status_known == b->exit_status_known && a->truncated == b->truncated &&
        a->side_effects_possible == b->side_effects_possible &&
        bytes_eq(a->output, a->output_len, b->output, b->output_len);
}

static cog_result_t job_monotonic(const cog_session_snapshot_t *old,
    const cog_session_snapshot_t *now, bool recovery, bool append)
{
    if (now->tool_job_count < old->tool_job_count ||
        ((recovery || append) && old->tool_job_count != now->tool_job_count))
        return COG_ERROR_INVALID_STATE;
    for (size_t i = 0U; i < old->tool_job_count; ++i) {
        const cog_tool_job_record_t *a = &old->tool_jobs[i], *b = &now->tool_jobs[i];
        if (a->id != b->id || a->assistant_node_id != b->assistant_node_id ||
            !str_eq(a->call_id, b->call_id)) return COG_ERROR_INVALID_STATE;
        bool accept = a->state == COG_TOOL_JOB_INTENT && b->state == COG_TOOL_JOB_ACCEPTED;
        if (a->receipt_node_id != b->receipt_node_id && (!accept || recovery || append))
            return COG_ERROR_INVALID_STATE;
        if (a->state == b->state) {
            if (!same_outcome(a->outcome, b->outcome) ||
                !bytes_eq(a->evidence, a->evidence_bytes, b->evidence, b->evidence_bytes))
                return COG_ERROR_INVALID_STATE;
            continue;
        }
        if (!job_pending(a->state) || append) return COG_ERROR_INVALID_STATE;
        bool uncertain = b->state == COG_TOOL_JOB_INDETERMINATE;
        bool finish = b->state == COG_TOOL_JOB_FINISHED;
        if (recovery) {
            if (!uncertain && (!(finish || b->state == COG_TOOL_JOB_ACKNOWLEDGED) ||
                b->evidence_bytes == 0U)) return COG_ERROR_INVALID_STATE;
        } else if (a->state == COG_TOOL_JOB_INDETERMINATE || (!accept && !finish && !uncertain) ||
            b->evidence_bytes != 0U) return COG_ERROR_INVALID_STATE;
    }
    for (size_t i = old->tool_job_count; i < now->tool_job_count; ++i) {
        const cog_tool_job_record_t *j = &now->tool_jobs[i];
        const cog_tool_ledger_record_t *entry = ledger_find(old, j->assistant_node_id, j->call_id);
        if (j->state != COG_TOOL_JOB_INTENT || j->id <= old->audit_high_water ||
            entry == NULL || entry->state != COG_TOOL_EXECUTION_PROPOSED)
            return COG_ERROR_INVALID_STATE;
    }
    return COG_OK;
}

static cog_result_t monotonic(cog_store_t *s, const cog_session_snapshot_t *old,
    const cog_session_snapshot_t *now, bool recovery, bool append)
{
    if (old->turn_request_node_id && now->turn_branch_id == old->turn_branch_id) {
        if (now->turn_request_node_id == old->turn_request_node_id) {
            if (old->turn_request_started && !now->turn_request_started) return COG_ERROR_INVALID_STATE;
        } else {
            bool closed = false;
            for (size_t i = 0; i < now->node_count; ++i) {
                const cog_node_data_t *n = &now->nodes[i];
                if (n->node_id > old->node_id_high_water && n->parent_id == old->turn_request_node_id &&
                    n->message && n->message->role == COG_MESSAGE_ROLE_ASSISTANT) { closed = true; break; }
            }
            if (!closed) return COG_ERROR_INVALID_STATE;
        }
    }
    if (now->turn_branch_id != old->turn_branch_id) {
        uint64_t high = old->turn_branch_id, suspended;
        for (size_t i = 0; i < old->turn_event_count; ++i)
            if (old->turn_events[i].branch_id > high) high = old->turn_events[i].branch_id;
        if (recovery || !now->turn_fork_node_id) return COG_ERROR_INVALID_STATE;
        if (now->turn_branch_id <= high &&
            (cog_session_suspended_branch(old, now->turn_fork_node_id, &suspended) != COG_OK ||
             suspended != now->turn_branch_id)) return COG_ERROR_INVALID_STATE;
    }
    if (now->turn_event_count < old->turn_event_count) return COG_ERROR_INVALID_STATE;
    if (recovery && now->turn_event_count != old->turn_event_count) {
        if (now->turn_event_count - old->turn_event_count != 1U ||
            !old->tool_job_count || old->tool_job_count != now->tool_job_count) return COG_ERROR_INVALID_STATE;
        const cog_tool_job_record_t *before = &old->tool_jobs[old->tool_job_count - 1U];
        const cog_tool_job_record_t *job = &now->tool_jobs[now->tool_job_count - 1U];
        const cog_turn_admission_t *row = &now->turn_events[old->turn_event_count];
        if (!job_pending(before->state) || !before->receipt_node_id || job->state != COG_TOOL_JOB_FINISHED ||
            !job->outcome || row->node_id || row->branch_id != old->turn_branch_id ||
            row->event.kind != COG_TURN_JOB_RESULT || row->event.source_id != job->id || row->event.ordinal != 1U)
            return COG_ERROR_INVALID_STATE;
        char prefix[128];
        size_t bytes = cog_session_job_event_prefix(prefix, job->outcome);
        if (row->event.text_bytes < bytes || memcmp(row->event.text, prefix, bytes) ||
            !bytes_eq(row->event.text + bytes, row->event.text_bytes - bytes,
                      job->outcome->output, job->outcome->output_len)) return COG_ERROR_INVALID_STATE;
    }
    for (size_t i = 0; i < old->turn_event_count; ++i) {
        const cog_turn_admission_t *a = &old->turn_events[i], *b = &now->turn_events[i];
        if ((a->node_id != b->node_id && (recovery || a->node_id || b->node_id <= old->node_id_high_water)) ||
            a->branch_id != b->branch_id || a->event.kind != b->event.kind ||
            a->event.source_id != b->event.source_id || a->event.ordinal != b->event.ordinal ||
            !page_event_content_equal(&a->event, &b->event))
            return COG_ERROR_INVALID_STATE;
    }
    for (size_t i = old->turn_event_count; i < now->turn_event_count; ++i)
        if (now->turn_events[i].node_id && now->turn_events[i].node_id <= old->node_id_high_water)
            return COG_ERROR_INVALID_STATE;
    cog_result_t job_rc = job_monotonic(old, now, recovery, append);
    if (job_rc != COG_OK) return job_rc;
    if (!str_eq(old->working_directory, now->working_directory) ||
        !str_eq(old->session_id, now->session_id) || !str_eq(old->parent_session_id, now->parent_session_id) ||
        old->inspection_only != now->inspection_only || now->node_id_high_water < old->node_id_high_water ||
        now->audit_high_water < old->audit_high_water) return COG_ERROR_INVALID_STATE;
    cog_result_t context_rc = context_monotonic(old, now, recovery);
    if (context_rc != COG_OK) return context_rc;
    size_t retained = 0U;
    const bool results_only = recovery || unresolved(old) || indeterminate(now);
    for (size_t i = 0U; i < now->node_count; ++i) {
        const cog_node_data_t *n = &now->nodes[i];
        if (retained < old->node_count && n->node_id == old->nodes[retained].node_id) {
            if (!node_equal(s, &old->nodes[retained], n)) return COG_ERROR_INVALID_STATE;
            ++retained;
        } else if (n->node_id <= old->node_id_high_water || (results_only && !recovery_result(old, now, n, recovery))) {
            return COG_ERROR_INVALID_STATE;
        }
    }
    if (retained != old->node_count) return COG_ERROR_INVALID_STATE;
    for (size_t i = 0U; i < now->ledger_count; ++i) {
        const cog_tool_ledger_record_t *l = &now->ledger[i];
        if (ledger_find(old, l->assistant_node_id, l->call_id) == NULL)
            for (size_t k = 0U; k < l->audit_count; ++k)
                if (l->audit[k].sequence <= old->audit_high_water) return COG_ERROR_INVALID_STATE;
    }
    if (recovery && old->ledger_count != now->ledger_count) return COG_ERROR_INVALID_STATE;
    for (size_t i = 0U; i < old->ledger_count; ++i) {
        const cog_tool_ledger_record_t *a = &old->ledger[i];
        const cog_tool_ledger_record_t *b = ledger_find(now, a->assistant_node_id, a->call_id);
        if (b == NULL || b->audit_count < a->audit_count) return COG_ERROR_INVALID_STATE;
        for (size_t k = 0U; k < a->audit_count; ++k)
            if (!audit_equal(&a->audit[k], &b->audit[k])) return COG_ERROR_INVALID_STATE;
        cog_tool_execution_state_t state = a->state;
        for (size_t k = a->audit_count; k < b->audit_count; ++k) {
            const cog_tool_audit_record_t *q = &b->audit[k];
            if (q->sequence <= old->audit_high_water || q->previous != state) return COG_ERROR_INVALID_STATE;
            bool normal = (state == COG_TOOL_EXECUTION_PROPOSED &&
                (q->next == COG_TOOL_EXECUTION_STARTED || q->next == COG_TOOL_EXECUTION_DENIED)) ||
                (state == COG_TOOL_EXECUTION_STARTED && (q->next == COG_TOOL_EXECUTION_SUCCEEDED ||
                 q->next == COG_TOOL_EXECUTION_FAILED || q->next == COG_TOOL_EXECUTION_CANCELLED ||
                 q->next == COG_TOOL_EXECUTION_INDETERMINATE));
            bool reconcile = recovery && state == COG_TOOL_EXECUTION_INDETERMINATE &&
                q->explicit_reconciliation && q->evidence_len != 0U &&
                (q->next == COG_TOOL_EXECUTION_SUCCEEDED || q->next == COG_TOOL_EXECUTION_FAILED ||
                 q->next == COG_TOOL_EXECUTION_CANCELLED || q->next == COG_TOOL_EXECUTION_ACKNOWLEDGED);
            if ((!normal || q->explicit_reconciliation) && !reconcile) return COG_ERROR_INVALID_STATE;
            if (recovery && !reconcile && !(state == COG_TOOL_EXECUTION_STARTED &&
                q->next == COG_TOOL_EXECUTION_INDETERMINATE)) return COG_ERROR_INVALID_STATE;
            state = q->next;
        }
        if (state != b->state) return COG_ERROR_INVALID_STATE;
    }
    return COG_OK;
}
static cog_store_owner_guard_t *find_guard(cog_store_t *s, const char *id)
{
    for (cog_store_owner_guard_t *g = s->guards; g != NULL; g = g->next)
        if (strcmp(g->id, id) == 0) return g;
    return NULL;
}
/* The allocation-free semantic validator is shared with the restore constructor. */
static cog_result_t validate(const cog_session_snapshot_t *v, const char *id)
{
    if (!str_eq(v->session_id, id)) return COG_ERROR_PROTOCOL;
    return cog_session_snapshot_validate(v);
}
/* Linux getdents64 uses caller-provided storage, unlike fdopendir/readdir,
 * whose opaque DIR allocation would violate constructor-bounded runtime work.
 * The initial fenced file profile already requires Linux flock semantics. */
typedef struct directory_cursor {
    int fd;
    size_t at, size;
    unsigned char bytes[4096];
} directory_cursor_t;
static cog_result_t directory_open(int dir, directory_cursor_t *cursor)
{
    *cursor = (directory_cursor_t){.fd = openat(dir, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC)};
    return cursor->fd >= 0 ? COG_OK : COG_ERROR_IO;
}
static cog_result_t directory_next(directory_cursor_t *cursor, const char **name)
{
    *name = NULL;
    if (cursor->at == cursor->size) {
        long n;
        do { n = syscall(SYS_getdents64, cursor->fd, cursor->bytes, sizeof(cursor->bytes)); }
        while (n < 0 && errno == EINTR);
        if (n < 0) return COG_ERROR_IO;
        if (n == 0) return COG_OK;
        cursor->at = 0U; cursor->size = (size_t)n;
    }
    /* linux_dirent64: ino64, off64, reclen16, type8, name[]. Read native
     * scalars with memcpy, avoiding alignment assumptions about byte storage. */
    if (cursor->size - cursor->at < 20U) return COG_ERROR_IO;
    unsigned short length;
    (void)memcpy(&length, cursor->bytes + cursor->at + 16U, sizeof(length));
    if (length < 20U || (size_t)length > cursor->size - cursor->at ||
        memchr(cursor->bytes + cursor->at + 19U, '\0', (size_t)length - 19U) == NULL)
        return COG_ERROR_IO;
    *name = (const char *)cursor->bytes + cursor->at + 19U;
    cursor->at += length; return COG_OK;
}
static cog_result_t count_sessions(cog_store_t *s, size_t *count)
{
    int base = open_base(s, false);
    if (base < 0) return COG_ERROR_IO;
    directory_cursor_t cursor;
    cog_result_t rc = directory_open(base, &cursor); (void)close(base);
    if (rc != COG_OK) return rc;
    size_t n = 0U; const char *name;
    while ((rc = directory_next(&cursor, &name)) == COG_OK && name != NULL) {
        if (valid_id(name) != COG_OK) continue;
        int dir = session_dir(s, name);
        if (dir < 0) continue;
        struct stat st;
        if (fstatat(dir, MANIFEST, &st, AT_SYMLINK_NOFOLLOW) == 0 ||
            fstatat(dir, "meta.json", &st, AT_SYMLINK_NOFOLLOW) == 0) ++n;
        (void)close(dir);
    }
    (void)close(cursor.fd);
    if (rc == COG_OK) *count = n;
    return rc;
}
#include "session_store_tool_output.inc"
#include "session_store_media.inc"

static cog_result_t next_generation(int dir, uint64_t current, uint64_t *next)
{
    char name[64]; struct stat st;
    do {
        if (current == UINT64_MAX) return COG_ERROR_LIMIT;
        ++current; generation_name(name, sizeof(name), current);
        if (fstatat(dir, name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
            if (errno != ENOENT) return COG_ERROR_IO;
            *next = current; return COG_OK;
        }
    } while (true);
}
static bool file_exists(void *ctx, const char *id)
{
    cog_store_t *s = ctx;
    if (s == NULL || valid_id(id) != COG_OK) return false;
    int dir = session_dir(s, id);
    if (dir < 0) return false;
    struct stat st;
    bool found = fstatat(dir, MANIFEST, &st, AT_SYMLINK_NOFOLLOW) == 0 ||
        fstatat(dir, "meta.json", &st, AT_SYMLINK_NOFOLLOW) == 0;
    (void)close(dir); return found;
}
static cog_result_t file_list(void *ctx, char ***out, size_t *count);
static bool session_contains(const cog_session_t *s, const cog_session_node_t *wanted)
{
    const cog_session_node_t *n = cog_session_root(s);
    while (n != NULL) {
        if (n == wanted) return true;
        if (cog_node_first_child(n) != NULL) n = cog_node_first_child(n);
        else {
            while (n != NULL && cog_node_next_sibling(n) == NULL) n = cog_node_parent(n);
            if (n != NULL) n = cog_node_next_sibling(n);
        }
    }
    return false;
}
static bool indeterminate(const cog_session_snapshot_t *v)
{
    for (size_t i = 0U; i < v->tool_job_count; ++i)
        if (v->tool_jobs[i].state == COG_TOOL_JOB_INDETERMINATE) return true;
    for (size_t i = 0U; i < v->ledger_count; ++i)
        if (v->ledger[i].state == COG_TOOL_EXECUTION_INDETERMINATE) return true;
    return false;
}
static bool complete_path(const cog_session_snapshot_t *v)
{
    const cog_node_data_t *n = node_find(v, v->active_node_id);
    while (n != NULL) {
        if (n->message != NULL && n->message->status != COG_MESSAGE_COMPLETE) return false;
        n = node_find(v, n->parent_id);
    }
    return true;
}
static uint64_t stream_parent(const cog_session_snapshot_t *v)
{
    const cog_node_data_t *node = node_find(v, v->active_node_id);
    return node != NULL && node->message != NULL && node->message->status == COG_MESSAGE_COMPLETE &&
        !v->inspection_only && !unresolved(v) && !indeterminate(v) ? node->node_id : 0U;
}

static cog_result_t file_commit(cog_store_t *s, const cog_session_t *session,
    cog_store_owner_guard_t *guard, bool checkpoint, bool append, const cog_session_node_t *node,
    cog_store_checkpoint_t *out)
{
    cog_session_snapshot_t v, old;
    cog_result_t rc = cog_session_snapshot_view(session, &v);
    if (rc != COG_OK) return rc;
    rc = valid_id(v.session_id);
    if (rc != COG_OK) return rc;
    rc = validate(&v, v.session_id);
    if (rc != COG_OK) return rc;
    if (s->require_owner && (guard == NULL || guard->store != s || strcmp(guard->id, v.session_id) != 0))
        return COG_ERROR_INVALID_STATE;
    if (guard != NULL && (append || checkpoint) && guard->recovery) return COG_ERROR_INVALID_STATE;
    if (checkpoint && (pending_jobs(&v) != 0U || unresolved(&v) || v.inspection_only || !complete_path(&v))) return COG_ERROR_INDETERMINATE;
    int dir = -1, lock = -1, admission_base = -1, admission_domain = -1;
    if (guard != NULL) {
        if (guard->store != s || find_guard(s, v.session_id) != guard) return COG_ERROR_INVALID_STATE;
        dir = session_dir(s, v.session_id);
        if (dir < 0) return COG_ERROR_IO;
    } else {
        rc = session_lock(s, v.session_id, &dir, &lock);
        if (rc != COG_OK) return rc;
    }
    manifest_t m;
    rc = manifest_read(dir, &m);
    if (rc != COG_OK) goto done;
    if (m.owner.epoch != 0U && (guard == NULL || !same_owner(m.owner, guard->owner))) {
        rc = COG_ERROR_INVALID_STATE; goto done;
    }
    if (guard != NULL && !same_owner(m.owner, guard->owner)) { rc = COG_ERROR_INVALID_STATE; goto done; }
    if (m.generation != 0U) {
        rc = generation_read(s, dir, m.generation, &m, &old);
        if (rc == COG_OK) rc = validate(&old, v.session_id);
        if (rc != COG_OK) goto done;
        if (append && (node == NULL || node_find(&old, cog_node_data(node)->node_id) != NULL)) {
            rc = COG_ERROR_INVALID_STATE; goto done;
        }
        rc = monotonic(s, &old, &v, guard != NULL && guard->recovery, append);
        if (rc != COG_OK) goto done;
        if (append && v.node_count != old.node_count + 1U) { rc = COG_ERROR_INVALID_STATE; goto done; }
        if (append) for (size_t i = 0U; i < old.ledger_count; ++i) {
            const cog_tool_ledger_record_t *a = &old.ledger[i];
            const cog_tool_ledger_record_t *b = ledger_find(&v, a->assistant_node_id, a->call_id);
            if (b == NULL || a->state != b->state || a->audit_count != b->audit_count) {
                rc = COG_ERROR_INVALID_STATE; goto done;
            }
        }
    } else {
        if (v.tool_job_count != 0U) { rc = COG_ERROR_INVALID_STATE; goto done; }
        cog_store_legacy_files_t files;
        rc = cog_store_file_legacy_probe(dir, &files);
        if (rc != COG_OK) goto done;
        if (files.present && !files.metadata) { rc = COG_ERROR_UNSUPPORTED; goto done; }
        if (files.metadata) {
            if (append) { rc = COG_ERROR_UNSUPPORTED; goto done; }
            cog_store_load_report_t report;
            rc = legacy_read(s, dir, v.session_id, COG_STORE_LOAD_REPLAY, &old, &report);
            if (rc == COG_ERROR_UNSUPPORTED && v.inspection_only)
                rc = legacy_read(s, dir, v.session_id, COG_STORE_LOAD_INSPECT, &old, &report);
            if (rc == COG_OK) rc = validate(&old, v.session_id);
            if (rc == COG_OK) rc = monotonic(s, &old, &v, false, append);
            if (rc != COG_OK) goto done;
        }
        if (s->max_sessions != 0U && !file_exists(s, v.session_id)) {
            /* Admission and publication share the ownership-domain lock, so
             * distinct session locks cannot oversubscribe the global policy. */
            rc = domain_lock(s, &admission_base, &admission_domain);
            if (rc != COG_OK) goto done;
            size_t n = 0U; rc = count_sessions(s, &n);
            if (rc != COG_OK) goto done;
            if (n >= s->max_sessions) { rc = COG_ERROR_LIMIT; goto done; }
        }
    }
    if (append && (node == NULL || !session_contains(session, node))) {
        rc = COG_ERROR_INVALID_STATE; goto done;
    }
    size_t n = 0U;
    rc = cog_store_codec_measure(&v, s->capacity - GEN_SIZE, &n);
    if (rc != COG_OK) goto done;
    /* Keep room for the pending job even when foreground history keeps growing.
     * V4 stores job output once, and a pre-receipt TOOL message repeats its
     * text in three V2 fields. Fixed budgets include 4095 evidence bytes,
     * two audit rows, summary, node scalars, binding and wire string headers.
     */
    size_t remaining = s->capacity - GEN_SIZE - n;
    for (size_t i = 0U; i < v.tool_job_count; ++i) {
        const cog_tool_job_record_t *job = &v.tool_jobs[i];
        if (!job_pending(job->state)) continue;
        const size_t output = session->max_tool_job_output_bytes;
        const size_t terminal_overhead = 4095U + 64U;
        if (remaining < terminal_overhead || remaining - terminal_overhead < output) {
            rc = COG_ERROR_LIMIT; goto done;
        }
        remaining -= terminal_overhead + output;
        if (session->job_event_storage) {
            if (remaining < 256U || output > remaining - 256U) { rc = COG_ERROR_LIMIT; goto done; }
            remaining -= 256U + output;
        }
        if (job->receipt_node_id == 0U) {
            size_t id_bytes = strlen(job->call_id);
            const size_t message_overhead = 1024U;
            size_t text_max = output < 128U ? 128U : output;
            if (remaining < message_overhead || remaining - message_overhead < id_bytes ||
                (remaining - message_overhead - id_bytes) / 3U < text_max) {
                rc = COG_ERROR_LIMIT; goto done;
            }
            remaining -= message_overhead + id_bytes + 3U * text_max;
        }
    }
    uint64_t generation;
    if (m.first_transaction == 0U) {
        rc = next_generation(dir, m.generation, &generation);
        if (rc != COG_OK) goto done;
    } else {
        if (m.generation == UINT64_MAX) { rc = COG_ERROR_LIMIT; goto done; }
        generation = m.generation + 1U;
    }
    size_t delta_size = 0U;
    rc = cog_store_log_encode(&v, m.first_transaction == 0U ? NULL : &old,
        s->write_buffer + LOG_HEADER_SIZE, s->wire_capacity - LOG_HEADER_SIZE, &delta_size);
    if (rc != COG_OK) goto done;
    if (m.draft_size != 0U && (v.active_node_id != m.draft_parent ||
        v.selected_context_binding_id != old.selected_context_binding_id)) {
        m.draft_parent = 0U; m.draft_size = 0U; m.draft_checksum = 0U;
    }
    rc = log_append(dir, &m, generation, s->write_buffer, delta_size, n + GEN_SIZE, false);
    if (rc != COG_OK) goto done;
    bool published;
    rc = manifest_publish(dir, &m, &published);
    if (published) cog_session_mark_committed(session);
    if (guard != NULL && published) {
        guard->blocked = rc != COG_OK || indeterminate(&v);
        guard->stream_parent = stream_parent(&v);
    }
    if (rc == COG_OK && out != NULL) out->generation = m.generation;
 done:
    if (admission_domain >= 0) (void)close(admission_domain);
    if (admission_base >= 0) (void)close(admission_base);
    if (lock >= 0) (void)close(lock);
    (void)close(dir);
    return rc;
}
static cog_result_t file_save(void *ctx, const cog_session_t *session)
{
    cog_store_t *s = ctx;
    if (s == NULL || session == NULL) return COG_ERROR_NULL_PTR;
    return file_commit(s, session, find_guard(s, cog_session_id(session)), false, false, NULL, NULL);
}
static cog_result_t file_append(void *ctx, const cog_session_t *session, const cog_session_node_t *node)
{
    cog_store_t *s = ctx;
    if (s == NULL || session == NULL || node == NULL) return COG_ERROR_NULL_PTR;
    if (!session_contains(session, node)) return COG_ERROR_INVALID_STATE;
    return file_commit(s, session, find_guard(s, cog_session_id(session)), false, true, node, NULL);
}
static cog_result_t file_load_common(cog_store_t *s, const char *id, uint64_t exact, bool committed_only,
    cog_store_load_mode_t mode, cog_session_t **out, cog_store_load_report_t *report)
{
    if (out != NULL) *out = NULL;
    if (s == NULL || out == NULL || report == NULL) return COG_ERROR_NULL_PTR;
    cog_result_t arg_rc = valid_id(id);
    if (arg_rc != COG_OK) return arg_rc;
    if (mode != COG_STORE_LOAD_REPLAY && mode != COG_STORE_LOAD_INSPECT) return COG_ERROR_INVALID_ARG;
    int dir = session_dir(s, id);
    if (dir < 0) return errno == ENOENT ? COG_ERROR_NOT_FOUND : COG_ERROR_IO;
    manifest_t m;
    cog_session_snapshot_t v;
    cog_store_load_report_t r = {0};
    cog_result_t rc = manifest_read(dir, &m);
    if (rc == COG_OK && (exact != 0U || m.generation != 0U)) {
        uint64_t g = exact != 0U ? exact : m.generation;
        rc = generation_read(s, dir, g, &m, &v);
        if (rc == COG_OK)
            r.source_version = m.first_transaction != 0U && g >= m.first_transaction ?
                (v.turn_request_node_id ? COG_STORE_FORMAT_V7 : (v.turn_event_count || v.turn_branch_id) ? COG_STORE_FORMAT_V6 : v.working_directory != NULL ? COG_STORE_FORMAT_V5 :
                 v.tool_job_count != 0U ? COG_STORE_FORMAT_V4 :
                (context_history(&v) ? COG_STORE_FORMAT_V3 : COG_STORE_FORMAT_V2)) :
                (uint32_t)(s->read_buffer[GEN_SIZE + 7U] - '0');
        r.checkpoint_generation = g;
    } else if (rc == COG_OK) {
        rc = committed_only ? COG_ERROR_NOT_FOUND : legacy_read(s, dir, id, mode, &v, &r);
    }
    (void)close(dir);
    if (rc != COG_OK) return rc;
    if (!str_eq(v.session_id, id)) return COG_ERROR_PROTOCOL;
    if (v.inspection_only && mode == COG_STORE_LOAD_REPLAY) return COG_ERROR_UNSUPPORTED;
    cog_session_config_t cfg = {.id = id, .max_nodes = v.node_count > 4095U ? v.node_count + 1U : 4096U,
        .max_payload_bytes = s->capacity, .max_tool_calls_per_message = 16U};
    for (size_t i = 0U; i < v.node_count; ++i)
        if (v.nodes[i].message != NULL && v.nodes[i].message->tool_call_count > cfg.max_tool_calls_per_message)
            cfg.max_tool_calls_per_message = v.nodes[i].message->tool_call_count;
    r.source_audit_high_water = v.audit_high_water;
    r.contexts_present = context_history(&v);
    if (r.contexts_present) {
        cfg.max_contexts = v.context_count == 0U ? 1U : v.context_count;
        cfg.max_context_bindings = v.context_binding_count == 0U ? 1U : v.context_binding_count;
        for (size_t i = 0U; i < v.context_count; ++i) {
            if (v.contexts[i].namespace_id == NULL) return COG_ERROR_PROTOCOL;
            const size_t name = strlen(v.contexts[i].namespace_id);
            if (name == SIZE_MAX || v.contexts[i].data_bytes > SIZE_MAX - name - 1U ||
                name + 1U + v.contexts[i].data_bytes > s->capacity - cfg.max_context_bytes) return COG_ERROR_LIMIT;
            cfg.max_context_bytes += name + 1U + v.contexts[i].data_bytes;
        }
        if (cfg.max_context_bytes == 0U) cfg.max_context_bytes = 1U;
    }
    if (v.tool_job_count != 0U) {
        rc = validate(&v, id);
        if (rc != COG_OK) return rc;
        r.indeterminate_jobs = pending_jobs(&v);
        if (mode == COG_STORE_LOAD_REPLAY && r.indeterminate_jobs != 0U) return COG_ERROR_INDETERMINATE;
        cfg.max_tool_jobs = v.tool_job_count;
        cfg.max_tool_job_output_bytes = 1U;
        for (size_t i = 0U; i < v.tool_job_count; ++i) {
            const cog_tool_output_t *o = v.tool_jobs[i].outcome;
            if (o != NULL && o->output_len > cfg.max_tool_job_output_bytes)
                cfg.max_tool_job_output_bytes = o->output_len;
        }
    }
    cfg.max_turn_events = v.turn_event_count ? v.turn_event_count : ((v.turn_branch_id || v.turn_request_node_id) ? 1U : 0U);
    if (cfg.max_turn_events && r.indeterminate_jobs) ++cfg.max_turn_events;
    rc = cog_session_restore(out, &cfg, &v);
    if (rc != COG_OK) return rc;
    r.replay_safe = !v.inspection_only && r.indeterminate_jobs == 0U;
    for (size_t i = 0U; i < v.ledger_count; ++i)
        if (v.ledger[i].state == COG_TOOL_EXECUTION_STARTED || v.ledger[i].state == COG_TOOL_EXECUTION_INDETERMINATE)
            ++r.indeterminate_tools;
    *report = r; return COG_OK;
}
static cog_result_t file_load_ex(void *ctx, const char *id, cog_store_load_mode_t mode,
    cog_session_t **out, cog_store_load_report_t *report)
{ return file_load_common(ctx, id, 0U, false, mode, out, report); }
static cog_result_t file_load(void *ctx, const char *id, cog_session_t **out)
{ cog_store_load_report_t report; return file_load_ex(ctx, id, COG_STORE_LOAD_REPLAY, out, &report); }
static cog_result_t file_checkpoint_load(void *ctx, const char *id, cog_store_checkpoint_t cp,
    cog_store_load_mode_t mode, cog_session_t **out, cog_store_load_report_t *report)
{ return cp.generation == 0U ? COG_ERROR_NOT_FOUND : file_load_common(ctx, id, cp.generation, true, mode, out, report); }
static cog_result_t file_checkpoint_save(void *ctx, const cog_session_t *session, const void *guard,
    cog_store_checkpoint_t *out)
{
    cog_store_t *s = ctx; const cog_store_owner_guard_t *g = guard;
    if (s == NULL || session == NULL || g == NULL || out == NULL) return COG_ERROR_NULL_PTR;
    if (!s->require_owner || g->store != s || g->recovery || g->borrowers != 0U ||
        find_guard(s, cog_session_id(session)) != g) return COG_ERROR_INVALID_STATE;
    return file_commit(s, session, (cog_store_owner_guard_t *)g, true, false, NULL, out);
}
static cog_result_t file_owner_read(void *ctx, const char *id, cog_store_owner_t *owner, cog_store_checkpoint_t *cp)
{
    cog_store_t *s = ctx;
    if (s == NULL || owner == NULL || cp == NULL) return COG_ERROR_NULL_PTR;
    cog_result_t arg_rc = valid_id(id); if (arg_rc != COG_OK) return arg_rc;
    int dir = session_dir(s, id);
    if (dir < 0 && errno == ENOENT) { *owner = (cog_store_owner_t){0}; *cp = (cog_store_checkpoint_t){0}; return COG_OK; }
    if (dir < 0) return COG_ERROR_IO;
    manifest_t m;
    cog_result_t rc = manifest_read(dir, &m);
    if (rc == COG_OK && m.generation != 0U) {
        cog_session_snapshot_t v;
        rc = generation_read(s, dir, m.generation, &m, &v);
        if (rc == COG_OK) rc = validate(&v, id);
    }
    (void)close(dir);
    if (rc == COG_OK) { *owner = m.owner; cp->generation = m.generation; }
    return rc;
}
static cog_result_t file_owner_cas(void *ctx, const char *id, cog_store_owner_t expected,
    cog_store_owner_t next, cog_store_checkpoint_t cp)
{
    cog_store_t *s = ctx;
    if (s == NULL) return COG_ERROR_NULL_PTR;
    cog_result_t arg_rc = valid_id(id); if (arg_rc != COG_OK) return arg_rc;
    if ((expected.epoch == 0U) != (expected.instance_id == 0U) || expected.epoch == UINT64_MAX ||
        next.epoch != expected.epoch + 1U || next.instance_id == 0U) return COG_ERROR_INVALID_ARG;
    int dir, lock, admission_base = -1, admission_domain = -1;
    cog_result_t rc = session_lock(s, id, &dir, &lock);
    if (rc != COG_OK) return rc;
    manifest_t m;
    rc = manifest_read(dir, &m);
    if (rc != COG_OK) goto done;
    if (m.generation != cp.generation || (!same_owner(m.owner, expected) && !same_owner(m.owner, next))) {
        rc = COG_ERROR_INVALID_STATE; goto done;
    }
    if (m.generation != 0U) {
        cog_session_snapshot_t v;
        rc = generation_read(s, dir, m.generation, &m, &v);
        if (rc == COG_OK) rc = validate(&v, id);
        if (rc != COG_OK) goto done;
        if (v.inspection_only || (m.owner.epoch == 0U && uncertainty(&v))) { rc = COG_ERROR_INDETERMINATE; goto done; }
    } else {
        cog_store_legacy_files_t files;
        rc = cog_store_file_legacy_probe(dir, &files);
        if (rc != COG_OK) goto done;
        if (files.present) { rc = COG_ERROR_UNSUPPORTED; goto done; }
    }
    if (!m.present && s->max_sessions != 0U) {
        rc = domain_lock(s, &admission_base, &admission_domain);
        if (rc != COG_OK) goto done;
        size_t n = 0U; rc = count_sessions(s, &n);
        if (rc != COG_OK) goto done;
        if (n >= s->max_sessions) { rc = COG_ERROR_LIMIT; goto done; }
    }
    if (same_owner(m.owner, next)) {
        rc = durable_confirm(dir, &m);
        if (rc != COG_OK) rc = COG_ERROR_INDETERMINATE;
    } else {
        bool published; m.owner = next;
        rc = manifest_publish(dir, &m, &published);
        if (rc != COG_OK && published) rc = COG_ERROR_INDETERMINATE;
    }
 done:
    if (admission_domain >= 0) (void)close(admission_domain);
    if (admission_base >= 0) (void)close(admission_base);
    (void)close(lock); (void)close(dir); return rc;
}
static cog_result_t file_acquire_common(cog_store_t *s, const char *id, cog_store_owner_t expected,
    bool recovery, void **out)
{
    if (out != NULL) *out = NULL;
    if (s == NULL || out == NULL) return COG_ERROR_NULL_PTR;
    cog_result_t arg_rc = valid_id(id); if (arg_rc != COG_OK) return arg_rc;
    if (!s->require_owner) return COG_ERROR_UNSUPPORTED;
    int dir, lock;
    cog_result_t rc = session_lock(s, id, &dir, &lock);
    if (rc != COG_OK) return rc;
    manifest_t m;
    rc = manifest_read(dir, &m);
    bool uncertain = false;
    uint64_t parent = 0U;
    if (rc == COG_OK && (!same_owner(m.owner, expected) || expected.epoch == 0U)) rc = COG_ERROR_INVALID_STATE;
    if (rc == COG_OK && m.generation != 0U) {
        cog_session_snapshot_t v;
        rc = generation_read(s, dir, m.generation, &m, &v);
        if (rc == COG_OK) rc = validate(&v, id);
        if (rc == COG_OK && v.inspection_only) rc = COG_ERROR_UNSUPPORTED;
        if (rc == COG_OK) {
            uncertain = uncertainty(&v);
            parent = stream_parent(&v);
        }
    } else if (rc == COG_OK) {
        cog_store_legacy_files_t files;
        rc = cog_store_file_legacy_probe(dir, &files);
        if (rc == COG_OK && files.present) rc = COG_ERROR_UNSUPPORTED;
    }
    if (rc == COG_OK && uncertain != recovery) rc = recovery ? COG_ERROR_INVALID_STATE : COG_ERROR_INDETERMINATE;
    if (rc == COG_OK && durable_confirm(dir, &m) != COG_OK) rc = COG_ERROR_INDETERMINATE;
    if (rc == COG_OK) {
        /* Explicit guard constructor is the sole runtime allocation here. */
        cog_store_owner_guard_t *g = calloc(1U, sizeof(*g));
        if (g == NULL) rc = COG_ERROR_NOMEM;
        else {
            g->store = s; g->fd = lock; g->owner = expected; g->recovery = recovery;
            g->stream_parent = parent;
            (void)memcpy(g->id, id, strlen(id) + 1U);
            g->next = s->guards; s->guards = g; *out = g;
        }
    }
    (void)close(dir);
    if (rc != COG_OK) (void)close(lock);
    return rc;
}
static cog_result_t file_acquire(void *ctx, const char *id, cog_store_owner_t owner, void **out)
{ return file_acquire_common(ctx, id, owner, false, out); }
static cog_result_t file_acquire_recovery(void *ctx, const char *id, cog_store_owner_t owner, void **out)
{ return file_acquire_common(ctx, id, owner, true, out); }
static cog_result_t file_release(void *ctx, void *guard)
{
    cog_store_t *s = ctx; cog_store_owner_guard_t *g = guard;
    if (g == NULL) return COG_OK;
    if (s == NULL) return COG_ERROR_NULL_PTR;
    if (g->store != s || g->borrowers != 0U) return COG_ERROR_INVALID_STATE;
    cog_store_owner_guard_t **p = &s->guards;
    while (*p != NULL && *p != g) p = &(*p)->next;
    if (*p == NULL) return COG_ERROR_INVALID_STATE;
    *p = g->next;
    cog_result_t rc = close(g->fd) == 0 ? COG_OK : COG_ERROR_IO;
    free(g); return rc;
}

static bool legacy_file(const char *name)
{
    for (size_t i = 0U; i < sizeof(legacy_names) / sizeof(legacy_names[0]); ++i)
        if (strcmp(name, legacy_names[i]) == 0) return true;
    return false;
}
static cog_result_t file_delete(void *ctx, const char *id)
{
    cog_store_t *s = ctx;
    if (s == NULL) return COG_ERROR_NULL_PTR;
    cog_result_t arg_rc = valid_id(id); if (arg_rc != COG_OK) return arg_rc;
    int base, domain;
    cog_result_t rc = domain_lock(s, &base, &domain);
    if (rc != COG_OK) return rc;
    int dir = openat(base, id, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (dir < 0) { rc = errno == ENOENT ? COG_ERROR_NOT_FOUND : COG_ERROR_IO; goto done; }
    struct stat st;
    if (fstatat(dir, ANCHOR, &st, AT_SYMLINK_NOFOLLOW) == 0 ||
        fstatat(dir, MANIFEST, &st, AT_SYMLINK_NOFOLLOW) == 0) { rc = COG_ERROR_UNSUPPORTED; goto close_dir; }
    if (fstatat(dir, "meta.json", &st, AT_SYMLINK_NOFOLLOW) != 0) { rc = COG_ERROR_NOT_FOUND; goto close_dir; }
    directory_cursor_t cursor;
    rc = directory_open(dir, &cursor);
    if (rc != COG_OK) goto close_dir;
    const char *name;
    while ((rc = directory_next(&cursor, &name)) == COG_OK && name != NULL) {
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) continue;
        if (!legacy_file(name) || fstatat(dir, name, &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(st.st_mode)) {
            rc = COG_ERROR_IO; break;
        }
    }
    (void)close(cursor.fd);
    if (rc == COG_OK) rc = directory_open(dir, &cursor);
    if (rc == COG_OK) {
        while ((rc = directory_next(&cursor, &name)) == COG_OK && name != NULL)
            if (legacy_file(name) && unlinkat(dir, name, 0) != 0) { rc = COG_ERROR_IO; break; }
        (void)close(cursor.fd);
    }
    if (rc == COG_OK && (unlinkat(base, id, AT_REMOVEDIR) != 0 || fsync(base) != 0)) rc = COG_ERROR_IO;
 close_dir:
    (void)close(dir);
 done:
    (void)close(domain); (void)close(base); return rc;
}
static int compare_ids(const void *a, const void *b)
{ return strcmp(*(char *const *)a, *(char *const *)b); }
static cog_result_t file_list_bounded(cog_store_t *s, size_t max_count, char ***out, size_t *count)
{
    if (s == NULL || out == NULL || count == NULL) return COG_ERROR_NULL_PTR;
    *out = NULL; *count = 0U;
    int base = open_base(s, false);
    if (base < 0) return errno == ENOENT ? COG_OK : COG_ERROR_IO;
    directory_cursor_t cursor;
    cog_result_t rc = directory_open(base, &cursor); (void)close(base);
    if (rc != COG_OK) return rc;
    /* list is explicitly an output constructor; allocation belongs to caller. */
    size_t n = 0U; const char *name;
    while ((rc = directory_next(&cursor, &name)) == COG_OK && name != NULL) {
        if (!file_exists(s, name)) continue;
        if (n == max_count) { rc = COG_ERROR_LIMIT; break; }
        ++n;
    }
    if (rc != COG_OK) { (void)close(cursor.fd); return rc; }
    if (n > SIZE_MAX / sizeof(char *)) { (void)close(cursor.fd); return COG_ERROR_LIMIT; }
    char **ids = n == 0U ? NULL : calloc(n, sizeof(*ids));
    if (n != 0U && ids == NULL) { (void)close(cursor.fd); return COG_ERROR_NOMEM; }
    if (lseek(cursor.fd, 0, SEEK_SET) < 0) { (void)close(cursor.fd); free(ids); return COG_ERROR_IO; }
    cursor.at = 0U; cursor.size = 0U; size_t at = 0U;
    while ((rc = directory_next(&cursor, &name)) == COG_OK && name != NULL) if (file_exists(s, name)) {
        if (at == n) { rc = at == max_count ? COG_ERROR_LIMIT : COG_ERROR_AGAIN; break; }
        ids[at] = strdup(name);
        if (ids[at] == NULL) { rc = COG_ERROR_NOMEM; break; }
        ++at;
    }
    (void)close(cursor.fd);
    if (rc != COG_OK) { for (size_t i = 0U; i < at; ++i) free(ids[i]); free(ids); return rc; }
    if (at > 1U) qsort(ids, at, sizeof(*ids), compare_ids);
    *out = ids; *count = at; return COG_OK;
}
static cog_result_t file_list(void *ctx, char ***out, size_t *count)
{ return file_list_bounded(ctx, SIZE_MAX, out, count); }
static cog_result_t null_save(void *ctx, const cog_session_t *s)
{ (void)ctx; (void)s; return COG_ERROR_UNSUPPORTED; }
static cog_result_t null_append(void *ctx, const cog_session_t *s, const cog_session_node_t *n)
{ (void)n; return null_save(ctx, s); }
static cog_result_t null_load(void *ctx, const char *id, cog_session_t **out)
{ (void)ctx; (void)id; *out = NULL; return COG_ERROR_NOT_FOUND; }
static cog_result_t null_load_ex(void *ctx, const char *id, cog_store_load_mode_t mode,
    cog_session_t **out, cog_store_load_report_t *report)
{ (void)mode; (void)report; return null_load(ctx, id, out); }
static cog_result_t null_delete(void *ctx, const char *id)
{ (void)ctx; (void)id; return COG_ERROR_NOT_FOUND; }
static cog_result_t null_list(void *ctx, char ***ids, size_t *count)
{ (void)ctx; *ids = NULL; *count = 0U; return COG_OK; }
static bool null_exists(void *ctx, const char *id)
{ (void)ctx; (void)id; return false; }
const cog_store_vtable_t cog_store_file_backend = {
    .name = "file", .save = file_save, .load = file_load, .append = file_append,
    .delete_ = file_delete, .list = file_list, .exists = file_exists, .load_ex = file_load_ex,
    .checkpoint_save = file_checkpoint_save, .checkpoint_load = file_checkpoint_load,
    .owner_read = file_owner_read, .owner_compare_exchange = file_owner_cas,
    .owner_acquire = file_acquire, .owner_release = file_release, .owner_acquire_recovery = file_acquire_recovery,
    .capabilities = COG_STORE_CAP_CONTEXT_V3 | COG_STORE_CAP_TOOL_JOBS_V4 | COG_STORE_CAP_WORKING_DIRECTORY | COG_STORE_CAP_TURN_EVENTS | COG_STORE_CAP_MESSAGE_PARTS
};
const cog_store_vtable_t cog_store_null_backend = {
    .name = "null", .save = null_save, .load = null_load, .append = null_append,
    .delete_ = null_delete, .list = null_list, .exists = null_exists, .load_ex = null_load_ex
};
static bool fenced(const cog_store_vtable_t *v)
{
    return v->checkpoint_save != NULL && v->checkpoint_load != NULL && v->owner_read != NULL &&
        v->owner_compare_exchange != NULL && v->owner_acquire != NULL && v->owner_release != NULL &&
        v->owner_acquire_recovery != NULL;
}
/** @brief Explicit store/workspace constructor. */
cog_result_t cog_store_new(cog_store_t **out, const cog_store_config_t *config)
{
    if (out == NULL) return COG_ERROR_NULL_PTR;
    *out = NULL;
    cog_store_config_t c = config == NULL ? (cog_store_config_t){0} : *config;
    const cog_store_vtable_t *v = c.backend == NULL ? &cog_store_file_backend : c.backend;
    if ((v->capabilities & ~(COG_STORE_CAP_CONTEXT_V3 | COG_STORE_CAP_TOOL_JOBS_V4 | COG_STORE_CAP_WORKING_DIRECTORY | COG_STORE_CAP_TURN_EVENTS | COG_STORE_CAP_MESSAGE_PARTS)) != 0U ||
        (c.required_capabilities & ~v->capabilities) != 0U) return COG_ERROR_UNSUPPORTED;
    if ((v->capabilities & COG_STORE_CAP_TOOL_JOBS_V4) != 0U &&
        ((v->capabilities & COG_STORE_CAP_CONTEXT_V3) == 0U || !fenced(v))) return COG_ERROR_UNSUPPORTED;
    if (v->save == NULL || v->load == NULL || v->append == NULL || v->delete_ == NULL ||
        v->list == NULL || v->exists == NULL) return COG_ERROR_INVALID_ARG;
    bool any_fenced = v->checkpoint_save != NULL || v->checkpoint_load != NULL || v->owner_read != NULL ||
        v->owner_compare_exchange != NULL || v->owner_acquire != NULL || v->owner_release != NULL ||
        v->owner_acquire_recovery != NULL;
    if (v->load_ex == NULL || ((c.require_owner || any_fenced) && !fenced(v)) || c.compress)
        return COG_ERROR_UNSUPPORTED;
    size_t capacity = c.max_record_bytes == 0U ? STORE_CAP : c.max_record_bytes;
    if (capacity <= GEN_SIZE) return COG_ERROR_INVALID_ARG;
    if (v == &cog_store_file_backend && capacity > (SIZE_MAX - 256U) / 2U) return COG_ERROR_LIMIT;
    cog_store_t *s = calloc(1U, sizeof(*s));
    if (s == NULL) return COG_ERROR_NOMEM;
    s->backend = v; s->auto_save = c.auto_save; s->require_owner = c.require_owner;
    s->recover_tail = c.recover_truncated_tail; s->max_sessions = c.max_sessions; s->capacity = capacity;
    s->context = c.backend_context;
    if (v == &cog_store_file_backend || v == &cog_store_null_backend) s->context = s;
    if (v == &cog_store_file_backend) {
        /* A delta carries row ordinals, lengths and framing in addition to
         * the existing per-snapshot budget. Even the smallest row fits the
         * extra per-row overhead in this bounded reservation. */
        s->wire_capacity = 2U * capacity + 256U;
        s->base = strdup(c.base_dir == NULL ? "." : c.base_dir);
        s->write_buffer = malloc(s->wire_capacity); s->read_buffer = malloc(s->wire_capacity);
        s->scratch = malloc(capacity); s->compare_buffer = malloc(capacity);
        if (s->base == NULL || s->write_buffer == NULL || s->read_buffer == NULL || s->scratch == NULL || s->compare_buffer == NULL) {
            cog_store_free(s); return COG_ERROR_NOMEM;
        }
    }
    *out = s; return COG_OK;
}
/** @brief Destroy an explicitly quiesced store. */
void cog_store_free(cog_store_t *s)
{
    if (s == NULL) return;
    assert(s->guards == NULL);
    if (s->guards != NULL) return;
    media_store_close(s);
    free(s->compare_buffer); free(s->scratch); free(s->read_buffer); free(s->write_buffer); free(s->base); free(s);
}
static cog_result_t check_media_references(cog_store_t *store, const char *session,
    const cog_message_part_t *parts, size_t count)
{
    if (!count) return COG_OK;
    if (!(store->backend->capabilities & COG_STORE_CAP_MESSAGE_PARTS)) return COG_ERROR_UNSUPPORTED;
    /* External backends validate references in their own asset namespace. */
    if (store->backend != &cog_store_file_backend) return COG_OK;
    for (size_t i = 0; i < count; ++i) {
        if (parts[i].kind == COG_PART_TEXT) continue;
        const char *mime;
        size_t bytes;
        cog_result_t rc = cog_store_media_info(store, session, parts[i].asset_id, &mime, &bytes);
        if (rc != COG_OK) return rc;
        if (parts[i].byte_size != bytes || strcmp(parts[i].mime_type, mime))
            return COG_ERROR_PROTOCOL;
    }
    return COG_OK;
}

static cog_result_t context_capability(cog_store_t *s, const cog_session_t *session)
{
    cog_session_snapshot_t snapshot;
    cog_result_t rc = cog_session_snapshot_view(session, &snapshot);
    if (rc != COG_OK) return rc;
    for (size_t i = 0; i < snapshot.turn_event_count; ++i) {
        const cog_turn_event_t *event = &snapshot.turn_events[i].event;
        rc = check_media_references(s, snapshot.session_id, event->parts, event->part_count);
        if (rc != COG_OK) return rc;
    }
    for (size_t i = 0; i < snapshot.node_count; ++i) {
        const cog_message_t *msg = snapshot.nodes[i].message;
        if (!msg) continue;
        rc = check_media_references(s, snapshot.session_id, msg->parts, msg->part_count);
        if (rc != COG_OK) return rc;
    }
    if ((snapshot.turn_event_count || snapshot.turn_branch_id || snapshot.turn_request_node_id) && !(s->backend->capabilities & COG_STORE_CAP_TURN_EVENTS))
        return COG_ERROR_UNSUPPORTED;
    if (snapshot.working_directory != NULL && (s->backend->capabilities & COG_STORE_CAP_WORKING_DIRECTORY) == 0U)
        return COG_ERROR_UNSUPPORTED;
    if (snapshot.tool_job_count != 0U) {
        if ((s->backend->capabilities & COG_STORE_CAP_TOOL_JOBS_V4) == 0U) return COG_ERROR_UNSUPPORTED;
        if (!s->require_owner) return COG_ERROR_INVALID_STATE;
    }
    return context_history(&snapshot) && (s->backend->capabilities & COG_STORE_CAP_CONTEXT_V3) == 0U ?
        COG_ERROR_UNSUPPORTED : COG_OK;
}
/** @brief Dispatch a monotonic durable save. */
cog_result_t cog_store_save(cog_store_t *s, const cog_session_t *session)
{
    if (s == NULL || session == NULL) return COG_ERROR_NULL_PTR;
    cog_result_t rc = valid_id(cog_session_id(session));
    if (rc != COG_OK) return rc;
    if (s->require_owner && find_guard(s, cog_session_id(session)) == NULL) return COG_ERROR_INVALID_STATE;
    rc = context_capability(s, session);
    if (rc != COG_OK) return rc;
    rc = s->backend->save(s->context, session);
    if (rc == COG_OK || (rc == COG_ERROR_IO && s->backend != &cog_store_file_backend))
        cog_session_mark_committed(session);
    return rc;
}
/** @brief Dispatch version-aware constructor load. */
cog_result_t cog_store_load_ex(cog_store_t *s, const char *id, cog_store_load_mode_t mode,
    cog_session_t **out, cog_store_load_report_t *report)
{
    if (out != NULL) *out = NULL;
    if (s == NULL || id == NULL || out == NULL || report == NULL) return COG_ERROR_NULL_PTR;
    cog_result_t rc = valid_id(id);
    if (rc != COG_OK) return rc;
    if (mode != COG_STORE_LOAD_REPLAY && mode != COG_STORE_LOAD_INSPECT) return COG_ERROR_INVALID_ARG;
    return s->backend->load_ex(s->context, id, mode, out, report);
}
/** @brief Replay-mode constructor load. */
cog_result_t cog_store_load(cog_store_t *s, const char *id, cog_session_t **out)
{ cog_store_load_report_t r; return cog_store_load_ex(s, id, COG_STORE_LOAD_REPLAY, out, &r); }
/** @brief Append through the same complete generation transaction. */
cog_result_t cog_store_append(cog_store_t *s, const cog_session_t *session, const cog_session_node_t *node)
{
    if (s == NULL || session == NULL || node == NULL) return COG_ERROR_NULL_PTR;
    cog_result_t rc = valid_id(cog_session_id(session));
    if (rc != COG_OK) return rc;
    cog_store_owner_guard_t *g = find_guard(s, cog_session_id(session));
    if (s->require_owner && (g == NULL || g->recovery)) return COG_ERROR_INVALID_STATE;
    rc = context_capability(s, session);
    if (rc != COG_OK) return rc;
    rc = s->backend->append(s->context, session, node);
    if (rc == COG_OK || (rc == COG_ERROR_IO && s->backend != &cog_store_file_backend))
        cog_session_mark_committed(session);
    return rc;
}
/** @brief Delete only supported unowned legacy data. */
cog_result_t cog_store_delete(cog_store_t *s, const char *id)
{
    if (s == NULL) return COG_ERROR_NULL_PTR;
    cog_result_t rc = valid_id(id);
    return rc == COG_OK ? s->backend->delete_(s->context, id) : rc;
}
/** @brief Construct a caller-owned ID listing. */
cog_result_t cog_store_list(cog_store_t *s, char ***ids, size_t *count)
{
    if (s == NULL || ids == NULL || count == NULL) return COG_ERROR_NULL_PTR;
    *ids = NULL; *count = 0U; return s->backend->list(s->context, ids, count);
}
cog_result_t cog_store_history_list(cog_store_t *s, size_t max_count, char ***ids, size_t *count)
{
    if (ids != NULL) *ids = NULL;
    if (count != NULL) *count = 0U;
    if (s == NULL || ids == NULL || count == NULL) return COG_ERROR_NULL_PTR;
    if (s->backend == &cog_store_file_backend)
        return file_list_bounded(s, max_count, ids, count);
    return s->backend == &cog_store_null_backend ? COG_OK : COG_ERROR_UNSUPPORTED;
}
cog_result_t cog_store_history_load(cog_store_t *s, const char *id, cog_session_t **out,
    cog_store_load_report_t *report)
{
    if (out != NULL) *out = NULL;
    if (s == NULL || out == NULL || report == NULL) return COG_ERROR_NULL_PTR;
    if (s->backend == &cog_store_file_backend)
        return file_load_common(s, id, 0U, true, COG_STORE_LOAD_INSPECT, out, report);

    cog_store_owner_t owner;
    cog_store_checkpoint_t checkpoint;
    cog_result_t rc = cog_store_owner_read(s, id, &owner, &checkpoint);
    if (rc != COG_OK) return rc;
    if (checkpoint.generation == 0U) return COG_ERROR_NOT_FOUND;

    cog_store_load_report_t inspection = {0};
    rc = cog_store_checkpoint_load(s, id, checkpoint, COG_STORE_LOAD_INSPECT, out, &inspection);
    if (rc == COG_OK) {
        inspection.checkpoint_generation = checkpoint.generation;
        *report = inspection;
    }
    return rc;
}
cog_result_t cog_store_history_times(cog_store_t *s, const char *id, uint64_t generation,
                                     uint64_t *created_ms, uint64_t *updated_ms)
{
    if (!s || !id || !created_ms || !updated_ms) return COG_ERROR_NULL_PTR;
    if (!generation || valid_id(id) != COG_OK) return COG_ERROR_INVALID_ARG;
    if (s->backend != &cog_store_file_backend) return COG_ERROR_UNSUPPORTED;
    int dir = session_dir(s, id);
    if (dir < 0) return errno == ENOENT ? COG_ERROR_NOT_FOUND : COG_ERROR_IO;
    int fd = openat(dir, MANIFEST, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    cog_result_t rc = COG_OK;
    unsigned char header[24];
    struct stat publication;
    if (fd < 0) rc = errno == ENOENT ? COG_ERROR_NOT_FOUND : COG_ERROR_IO;
    else if (fstat(fd, &publication) || !S_ISREG(publication.st_mode)) rc = COG_ERROR_IO;
    else rc = log_read_bytes(&fd, 0, header, sizeof(header));
    if (rc == COG_OK && get64(header + 16) != generation) rc = COG_ERROR_AGAIN;
    if (rc == COG_OK) {
        struct statx birth;
        *created_ms = 0;
        if (statx(dir, "", AT_EMPTY_PATH, STATX_BTIME, &birth) == 0 &&
            (birth.stx_mask & STATX_BTIME) && birth.stx_btime.tv_sec >= 0)
            *created_ms = (uint64_t)birth.stx_btime.tv_sec * 1000U + birth.stx_btime.tv_nsec / 1000000U;
        *updated_ms = publication.st_mtim.tv_sec < 0 ? 0 :
            (uint64_t)publication.st_mtim.tv_sec * 1000U + (uint64_t)publication.st_mtim.tv_nsec / 1000000U;
    }
    if (fd >= 0) close(fd);
    close(dir);
    return rc;
}

/** @brief Query presence without granting replay or execution. */
bool cog_store_exists(cog_store_t *s, const char *id)
{ return s != NULL && valid_id(id) == COG_OK && s->backend->exists(s->context, id); }
/** @brief Query configured automatic-save policy. */
bool cog_store_auto_save(const cog_store_t *s) { return s != NULL && s->auto_save; }
/** @brief Query fenced profile. */
bool cog_store_requires_owner(const cog_store_t *s) { return s != NULL && s->require_owner; }
/** @brief Save a quiescent exact checkpoint under a matching normal guard. */
cog_result_t cog_store_checkpoint_save(cog_store_t *s, const cog_session_t *session,
    const cog_store_owner_guard_t *g, cog_store_checkpoint_t *cp)
{
    if (s == NULL || session == NULL || g == NULL || cp == NULL) return COG_ERROR_NULL_PTR;
    if (!s->require_owner || g->store != s || g->recovery || g->borrowers != 0U ||
        find_guard(s, cog_session_id(session)) != g) return COG_ERROR_INVALID_STATE;
    cog_result_t rc = context_capability(s, session);
    if (rc != COG_OK) return rc;
    rc = s->backend->checkpoint_save(s->context, session,
        s->backend == &cog_store_file_backend ? (const void *)g : g->backend_guard, cp);
    if (rc == COG_OK || (rc == COG_ERROR_IO && s->backend != &cog_store_file_backend))
        cog_session_mark_committed(session);
    return rc;
}
/** @brief Load one exact immutable token. */
cog_result_t cog_store_checkpoint_load(cog_store_t *s, const char *id, cog_store_checkpoint_t cp,
    cog_store_load_mode_t mode, cog_session_t **out, cog_store_load_report_t *report)
{
    if (out != NULL) *out = NULL;
    if (s == NULL || out == NULL || report == NULL) return COG_ERROR_NULL_PTR;
    cog_result_t rc = valid_id(id); if (rc != COG_OK) return rc;
    if (mode != COG_STORE_LOAD_REPLAY && mode != COG_STORE_LOAD_INSPECT) return COG_ERROR_INVALID_ARG;
    if (!fenced(s->backend)) return COG_ERROR_UNSUPPORTED;
    return s->backend->checkpoint_load(s->context, id, cp, mode, out, report);
}
/** @brief Read diagnostics from validated committed state. */
cog_result_t cog_store_owner_read(cog_store_t *s, const char *id, cog_store_owner_t *owner, cog_store_checkpoint_t *cp)
{
    if (s == NULL || owner == NULL || cp == NULL) return COG_ERROR_NULL_PTR;
    cog_result_t rc = valid_id(id); if (rc != COG_OK) return rc;
    if (!fenced(s->backend)) return COG_ERROR_UNSUPPORTED;
    return s->backend->owner_read(s->context, id, owner, cp);
}
/** @brief Durably compare/exchange an exact owner and latest checkpoint. */
cog_result_t cog_store_owner_compare_exchange(cog_store_t *s, const char *id, cog_store_owner_t expected,
    cog_store_owner_t next, cog_store_checkpoint_t cp)
{
    if (s == NULL) return COG_ERROR_NULL_PTR;
    cog_result_t rc = valid_id(id); if (rc != COG_OK) return rc;
    if (!fenced(s->backend)) return COG_ERROR_UNSUPPORTED;
    if ((expected.epoch == 0U) != (expected.instance_id == 0U) || expected.epoch == UINT64_MAX ||
        next.epoch != expected.epoch + 1U || next.instance_id == 0U) return COG_ERROR_INVALID_ARG;
    return s->backend->owner_compare_exchange(s->context, id, expected, next, cp);
}
static cog_result_t acquire(cog_store_t *s, const char *id, cog_store_owner_t expected,
    bool recovery, cog_store_owner_guard_t **out)
{
    if (out != NULL) *out = NULL;
    if (s == NULL || out == NULL) return COG_ERROR_NULL_PTR;
    cog_result_t rc = valid_id(id); if (rc != COG_OK) return rc;
    if (!s->require_owner || !fenced(s->backend)) return COG_ERROR_UNSUPPORTED;
    if (find_guard(s, id) != NULL) return COG_ERROR_AGAIN;
    cog_store_owner_guard_t *g = NULL;
    if (s->backend != &cog_store_file_backend) {
        g = calloc(1U, sizeof(*g));
        if (g == NULL) return COG_ERROR_NOMEM;
    }
    void *handle = NULL;
    rc = recovery ? s->backend->owner_acquire_recovery(s->context, id, expected, &handle) :
        s->backend->owner_acquire(s->context, id, expected, &handle);
    if (rc != COG_OK) { free(g); return rc; }
    if (s->backend == &cog_store_file_backend) g = handle;
    else {
        g->store = s; g->backend_guard = handle; g->owner = expected; g->recovery = recovery;
        (void)memcpy(g->id, id, strlen(id) + 1U);
    }
    if (s->backend != &cog_store_file_backend) { g->next = s->guards; s->guards = g; }
    *out = g; return COG_OK;
}
/** @brief Construct a normal exclusive execution guard. */
cog_result_t cog_store_owner_acquire(cog_store_t *s, const char *id, cog_store_owner_t expected,
    cog_store_owner_guard_t **out) { return acquire(s, id, expected, false, out); }
/** @brief Construct a restricted recovery guard. */
cog_result_t cog_store_owner_acquire_recovery(cog_store_t *s, const char *id, cog_store_owner_t expected,
    cog_store_owner_guard_t **out) { return acquire(s, id, expected, true, out); }
/** @brief Borrow one normal execution constructor admission. */
cog_result_t cog_store_owner_guard_borrow(cog_store_owner_guard_t *g, const char *id)
{
    if (g == NULL || id == NULL) return COG_ERROR_NULL_PTR;
    if (g->recovery || g->blocked || strcmp(g->id, id) != 0) return COG_ERROR_INVALID_STATE;
    if (g->borrowers == SIZE_MAX) return COG_ERROR_LIMIT;
    ++g->borrowers; return COG_OK;
}
/** @brief Return one completed execution borrow. */
cog_result_t cog_store_owner_guard_return(cog_store_owner_guard_t *g)
{
    if (g == NULL) return COG_ERROR_NULL_PTR;
    if (g->borrowers == 0U) return COG_ERROR_INVALID_STATE;
    --g->borrowers; return COG_OK;
}
/** @brief Destroy a drained guard and release its independently opened lock. */
cog_result_t cog_store_owner_release(cog_store_owner_guard_t *g)
{
    if (g == NULL) return COG_OK;
    if (g->borrowers != 0U) return COG_ERROR_INVALID_STATE;
    cog_store_t *s = g->store;
    if (s->backend == &cog_store_file_backend) return file_release(s, g);
    cog_result_t rc = s->backend->owner_release(s->context, g->backend_guard);
    if (rc == COG_ERROR_INVALID_STATE) return rc;
    cog_store_owner_guard_t **p = &s->guards;
    while (*p != NULL && *p != g) p = &(*p)->next;
    assert(*p == g); *p = g->next; free(g); return rc;
}

bool cog_store_stream_drafts(const cog_store_t *s)
{ return s != NULL && s->require_owner && s->backend == &cog_store_file_backend; }

static cog_result_t stream_open(cog_store_owner_guard_t *g, manifest_t *m, int *dir)
{
    if (!cog_store_stream_drafts(g->store)) return COG_ERROR_UNSUPPORTED;
    if (g->recovery || g->blocked || find_guard(g->store, g->id) != g) return COG_ERROR_INVALID_STATE;
    int fd = session_dir(g->store, g->id);
    if (fd < 0) return COG_ERROR_IO;
    cog_result_t rc = manifest_read(fd, m);
    if (rc == COG_OK && !same_owner(m->owner, g->owner)) rc = COG_ERROR_INVALID_STATE;
    if (rc != COG_OK) (void)close(fd);
    else *dir = fd;
    return rc;
}

cog_result_t cog_store_stream_append(cog_store_owner_guard_t *g, uint64_t parent,
    size_t offset, const char *text, size_t length)
{
    if (g == NULL || text == NULL) return COG_ERROR_NULL_PTR;
    if (length == 0U || parent == 0U) return COG_ERROR_INVALID_ARG;
    if (offset > g->store->capacity || length > g->store->capacity - offset) return COG_ERROR_LIMIT;
    const cog_message_t span = {.role = COG_MESSAGE_ROLE_ASSISTANT, .content = text, .content_len = length};
    cog_result_t rc = cog_message_validate(&span);
    if (rc != COG_OK) return rc;
    manifest_t m;
    int dir;
    rc = stream_open(g, &m, &dir);
    if (rc != COG_OK) return rc;
    if (m.first_transaction == 0U || parent != g->stream_parent || offset != m.draft_size ||
        (offset != 0U && parent != m.draft_parent)) rc = COG_ERROR_INVALID_STATE;
    const unsigned char *p = (const unsigned char *)text;
    if (rc == COG_OK) rc = append_synced(dir, STREAM_DRAFT, m.draft_size, p, length);
    if (rc == COG_OK) {
        m.draft_parent = parent;
        m.draft_size += length;
        m.draft_checksum = offset == 0U ? checksum(p, length) : checksum_append(m.draft_checksum, p, length);
        bool published;
        rc = manifest_publish(dir, &m, &published);
        if (published && rc != COG_OK) g->blocked = true;
    }
    (void)close(dir);
    return rc;
}

cog_result_t cog_store_stream_read(cog_store_owner_guard_t *g, uint64_t parent,
    char *text, size_t capacity, size_t *length)
{
    if (g == NULL || text == NULL || length == NULL) return COG_ERROR_NULL_PTR;
    manifest_t m;
    int dir;
    cog_result_t rc = stream_open(g, &m, &dir);
    if (rc != COG_OK) return rc;
    if (m.draft_size == 0U) rc = COG_ERROR_NOT_FOUND;
    else if (parent != g->stream_parent || parent != m.draft_parent) rc = COG_ERROR_INVALID_STATE;
    else if (m.draft_size >= capacity || m.draft_size > g->store->capacity) rc = COG_ERROR_LIMIT;
    if (rc == COG_OK) {
        int fd = openat(dir, STREAM_DRAFT, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
        const size_t size = (size_t)m.draft_size;
        unsigned char *buffer = g->store->read_buffer;
        struct stat st;
        if (fd < 0 || fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) rc = COG_ERROR_IO;
        else rc = log_read_bytes(&fd, 0U, buffer, size);
        if (fd >= 0) (void)close(fd);
        if (rc == COG_OK && checksum(buffer, size) != m.draft_checksum) rc = COG_ERROR_IO;
        if (rc == COG_OK) {
            const cog_message_t span = {.role = COG_MESSAGE_ROLE_ASSISTANT,
                .content = (const char *)buffer, .content_len = size};
            if (cog_message_validate(&span) != COG_OK) rc = COG_ERROR_PROTOCOL;
            else {
                (void)memcpy(text, buffer, size);
                text[size] = '\0';
                *length = size;
            }
        }
    }
    (void)close(dir);
    return rc;
}

/* Every page is an ordinary, independently decodable snapshot transaction.
 * Only this owner-checked transition may start a new page. Normal save never
 * accepts deletion of nodes or receipts relative to the resident checkpoint. */
static bool paging_idle(const cog_session_t *session)
{
    if (session->inspection_only || session->turn_request_node_id ||
        session->turn_fork_node_id || session->child_reservation_count) return false;
    for (size_t i = 0U; i < session->turn_event_count; ++i)
        if (!session->turn_events[i].node_id) return false;
    return true;
}

static cog_result_t page_guard(cog_store_t *s, cog_store_owner_guard_t *g, cog_session_t *live)
{
    if (!s || !g || !live) return COG_ERROR_NULL_PTR;
    if (s->backend != &cog_store_file_backend || !s->require_owner) return COG_ERROR_UNSUPPORTED;
    if (find_guard(s, live->id) != g || g->blocked || g->recovery || g->borrowers ||
        !paging_idle(live)) return COG_ERROR_INVALID_STATE;
    return COG_OK;
}

static cog_session_config_t page_capacity(const cog_session_t *s)
{
    return (cog_session_config_t){.id = s->id, .max_nodes = s->max_nodes,
        .max_payload_bytes = s->arena_capacity, .max_tool_calls_per_message = s->max_calls,
        .max_contexts = s->max_contexts, .max_context_bytes = s->max_context_bytes,
        .max_context_bindings = s->max_context_bindings, .max_tool_jobs = s->max_tool_jobs,
        .max_tool_job_output_bytes = s->max_tool_job_output_bytes,
        .working_directory = s->working_directory, .max_turn_events = s->max_turn_events};
}

static cog_result_t publish_page(cog_store_t *s, cog_store_owner_guard_t *g,
                                 cog_session_t *live, const cog_session_snapshot_t *source, cog_session_snapshot_t *next)
{
    cog_session_config_t cap = page_capacity(live);
    cog_session_t *replacement = NULL;
    cog_session_snapshot_t retained = *next;
    cog_session_context_t *records = NULL;
    unsigned char *map = NULL;
    cog_result_t rc = page_receipts_install(source, live, &retained, &records, &map);
    if (rc == COG_OK && map) {
        if (cap.max_contexts < retained.context_count) cap.max_contexts = retained.context_count;
        if (!cap.max_context_bindings) cap.max_context_bindings = 1U;
        size_t used = 0;
        for (size_t i = 0; i < retained.context_count; ++i) {
            size_t name = strlen(retained.contexts[i].namespace_id)+1U;
            if (name > SIZE_MAX-used || retained.contexts[i].data_bytes > SIZE_MAX-used-name) {
                rc = COG_ERROR_LIMIT; break;
            }
            used += name + retained.contexts[i].data_bytes;
        }
        if (cap.max_context_bytes < used) cap.max_context_bytes = used;
    }
    if (rc == COG_OK) rc = cog_session_restore(&replacement, &cap, &retained);
    free(map); free(records);
    if (rc != COG_OK) return rc;
    int dir = session_dir(s, live->id);
    manifest_t m;
    if (dir < 0) rc = COG_ERROR_IO;
    else rc = manifest_read(dir, &m);
    if (rc == COG_OK && (!same_owner(m.owner, g->owner) || m.draft_size ||
        !m.first_transaction || m.generation == UINT64_MAX)) rc = COG_ERROR_INVALID_STATE;
    cog_session_snapshot_t old, current;
    if (rc == COG_OK) rc = generation_read(s, dir, m.generation, &m, &old);
    if (rc == COG_OK && (unresolved(&old) || pending_jobs(&old) || !complete_path(&old)))
        rc = COG_ERROR_INDETERMINATE;
    if (rc == COG_OK) rc = cog_session_snapshot_view(live, &current);
    size_t a = 0U, b = 0U;
    if (rc == COG_OK) rc = cog_store_codec_encode(&current, s->write_buffer, s->capacity, &a);
    if (rc == COG_OK) rc = cog_store_codec_encode(&old, s->compare_buffer, s->capacity, &b);
    if (rc == COG_OK && (a != b || memcmp(s->write_buffer, s->compare_buffer, a)))
        rc = COG_ERROR_INVALID_STATE;
    if (rc == COG_OK) rc = cog_session_snapshot_view(replacement, &current);
    if (rc == COG_OK) rc = cog_store_codec_measure(&current, s->capacity - GEN_SIZE, &a);
    if (rc == COG_OK) rc = cog_store_log_encode(&current, NULL, s->write_buffer + LOG_HEADER_SIZE,
                                                s->wire_capacity - LOG_HEADER_SIZE, &b);
    if (rc == COG_OK) rc = log_append(dir, &m, m.generation + 1U, s->write_buffer, b, a + GEN_SIZE, true);
    bool published = false;
    if (rc == COG_OK) rc = manifest_publish(dir, &m, &published);
    if (published) {
        bool attached = live->attached;
        cog_session_t old_session = *live;
        *live = *replacement;
        *replacement = old_session;
        /* Page payloads rotate, but session identity remains borrowed by the
         * host and workspace for the full lifetime of this session. */
        free(live->id);
        live->id = replacement->id;
        replacement->id = NULL;
        free(live->working_directory);
        live->working_directory = replacement->working_directory;
        replacement->working_directory = NULL;
        live->attached = attached;
        for (size_t i = 0U; i < live->max_nodes; ++i)
            if (live->nodes[i].used) live->nodes[i].session = live;
        cog_session_mark_committed(live);
        g->stream_parent = stream_parent(&current);
        if (rc != COG_OK) { g->blocked = true; rc = COG_ERROR_INDETERMINATE; }
    }
    if (dir >= 0) (void)close(dir);
    cog_session_free(replacement);
    return rc;
}

static bool page_contains(const uint64_t *ids, size_t count, uint64_t id)
{
    size_t lo = 0U, hi = count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2U;
        if (ids[mid] < id) lo = mid + 1U;
        else hi = mid;
    }
    return lo < count && ids[lo] == id;
}

cog_result_t cog_store_page_history(cog_store_t *s, cog_store_owner_guard_t *g,
    cog_session_t *live, const uint64_t *ids, size_t count)
{
    cog_result_t rc = page_guard(s, g, live);
    if (rc != COG_OK) return rc;
    if (!ids || !count || count >= live->node_count) return COG_ERROR_INVALID_ARG;
    for (size_t i = 0U; i < count; ++i)
        if (!ids[i] || (i && ids[i] <= ids[i-1U])) return COG_ERROR_INVALID_ARG;
    cog_session_summary_t coverage;
    rc = cog_session_summary_view(live, NULL, &coverage);
    if (rc != COG_OK) return rc;
    if (ids[0] <= coverage.first_node_id || ids[count - 1U] >= coverage.last_node_id)
        return COG_ERROR_INVALID_ARG;
    /* Walk the active path backwards. A sealed run must begin with a user
     * input and end with a final assistant. A fork point protects the
     * shared prefix required by every other resident branch. */
    size_t remaining = count;
    bool in_run = false;
    const cog_message_t *first = NULL;
    for (const cog_session_node_t *n = cog_session_active(live); n; n = cog_node_parent(n)) {
        const cog_node_data_t *row = cog_node_data(n);
        const cog_session_node_t *child = cog_node_first_child(n);
        if (remaining && child && cog_node_next_sibling(child)) return COG_ERROR_INVALID_STATE;
        bool selected = remaining && ids[remaining - 1U] == row->node_id;
        if (selected) {
            const cog_message_t *m = row->message;
            if (m->status != COG_MESSAGE_COMPLETE || m->role == COG_MESSAGE_ROLE_SYSTEM ||
                (m->role == COG_MESSAGE_ROLE_USER && m->name) ||
                (!in_run && (m->role != COG_MESSAGE_ROLE_ASSISTANT || m->tool_call_count)))
                return COG_ERROR_INVALID_ARG;
            first = m;
            --remaining;
        } else if (in_run && first->role != COG_MESSAGE_ROLE_USER) return COG_ERROR_INVALID_ARG;
        in_run = selected;
    }
    if (remaining || (in_run && first->role != COG_MESSAGE_ROLE_USER)) return COG_ERROR_INVALID_ARG;
    cog_session_snapshot_t original;
    rc = cog_session_snapshot_view(live, &original);
    if (rc != COG_OK) return rc;
    if (page_contains(ids, count, original.active_node_id)) return COG_ERROR_INVALID_STATE;
    for (size_t i = 0; i < original.context_binding_count; ++i)
        if (page_contains(ids, count, original.context_bindings[i].anchor_node_id)) return COG_ERROR_INVALID_STATE;
    for (size_t i = 0; i < original.tool_job_count; ++i)
        if (page_contains(ids, count, original.tool_jobs[i].assistant_node_id) ||
            page_contains(ids, count, original.tool_jobs[i].receipt_node_id)) return COG_ERROR_INVALID_STATE;
    cog_node_data_t *nodes = calloc(original.node_count, sizeof(*nodes));
    cog_tool_ledger_record_t *ledger = original.ledger_count ? calloc(original.ledger_count, sizeof(*ledger)) : NULL;
    cog_turn_admission_t *events = original.turn_event_count ? calloc(original.turn_event_count, sizeof(*events)) : NULL;
    if (!nodes || (original.ledger_count && !ledger) || (original.turn_event_count && !events)) rc = COG_ERROR_NOMEM;
    cog_session_snapshot_t next = original;
    next.nodes = nodes; next.node_count = 0U;
    next.ledger = ledger; next.ledger_count = 0U;
    next.turn_events = events; next.turn_event_count = 0U;
    for (size_t i = 0; rc == COG_OK && i < original.node_count; ++i) {
        cog_node_data_t n = original.nodes[i];
        if (page_contains(ids, count, n.node_id)) continue;
        while (page_contains(ids, count, n.parent_id)) {
            const cog_node_data_t *parent = node_find(&original, n.parent_id);
            if (!parent) { rc = COG_ERROR_PROTOCOL; break; }
            n.parent_id = parent->parent_id;
        }
        nodes[next.node_count++] = n;
    }
    if (rc == COG_OK && next.node_count != original.node_count - count) rc = COG_ERROR_INVALID_ARG;
    for (size_t i = 0; rc == COG_OK && i < original.ledger_count; ++i)
        if (!page_contains(ids, count, original.ledger[i].assistant_node_id))
            ledger[next.ledger_count++] = original.ledger[i];
    for (size_t i = 0; rc == COG_OK && i < original.turn_event_count; ++i) {
        cog_turn_admission_t row = original.turn_events[i];
        if (!page_contains(ids, count, row.node_id)) events[next.turn_event_count++] = row;
        else if (row.event.kind != COG_TURN_USER) rc = COG_ERROR_INVALID_STATE;
    }
    cog_session_context_t *contexts = original.context_count ? calloc(original.context_count, sizeof(*contexts)) : NULL;
    if (original.context_count && !contexts) rc = COG_ERROR_NOMEM;
    next.contexts = contexts; next.context_count = 0U;
    for (size_t i = 0; rc == COG_OK && i < original.context_count; ++i) {
        const cog_session_context_t *c = &original.contexts[i];
        cog_session_summary_t summary;
        cog_result_t decoded = cog_session_summary_decode(c, &summary);
        if (decoded != COG_OK && decoded != COG_ERROR_NOT_FOUND) { rc = decoded; break; }
        if (decoded == COG_OK && page_contains(ids, count, summary.last_node_id)) continue;
        contexts[next.context_count++] = *c;
    }
    if (rc == COG_OK) rc = publish_page(s, g, live, &original, &next);
    free(contexts);
    free(events); free(ledger); free(nodes);
    return rc;
}

cog_result_t cog_store_previous_page(cog_store_t *s, const char *id, cog_store_checkpoint_t before,
                                     cog_session_t **out, cog_store_checkpoint_t *page)
{
    if (!out || !s || !id || !page) return COG_ERROR_NULL_PTR;
    *out = NULL;
    if (s->backend != &cog_store_file_backend) return COG_ERROR_UNSUPPORTED;
    cog_result_t rc = valid_id(id);
    if (rc != COG_OK) return rc;
    int dir = session_dir(s, id);
    if (dir < 0) return errno == ENOENT ? COG_ERROR_NOT_FOUND : COG_ERROR_IO;
    manifest_t m;
    rc = manifest_read(dir, &m);
    uint64_t first = 0U, start, checksum_before;
    if (rc == COG_OK && (!m.page_generation || before.generation > m.generation ||
        (before.generation && before.generation < m.first_transaction))) rc = COG_ERROR_NOT_FOUND;
    if (rc == COG_OK) {
        int fd = openat(dir, TRANSACTIONS, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) rc = COG_ERROR_IO;
        else {
            rc = log_page_base(&fd, &m, before.generation ? before.generation : m.generation,
                               &first, &start, &checksum_before);
            (void)close(fd);
        }
        if (rc == COG_OK && first == m.first_transaction) rc = COG_ERROR_NOT_FOUND;
    }
    (void)close(dir);
    if (rc != COG_OK) return rc;
    cog_store_load_report_t report;
    rc = file_load_common(s, id, first - 1U, true, COG_STORE_LOAD_INSPECT, out, &report);
    if (rc == COG_OK) page->generation = first - 1U;
    return rc;
}

static bool same_page_path(const cog_session_snapshot_t *a, const cog_session_snapshot_t *b, uint64_t id)
{
    while (id) {
        const cog_node_data_t *left = node_find(a, id), *right = node_find(b, id);
        if (!left || !right || left->parent_id != right->parent_id) return false;
        id = left->parent_id;
    }
    return true;
}

/* A newly selected archived fork needs exactly its prior ancestry. Loading
 * later siblings into the active page would immediately re-trigger pressure
 * on a short fork and retain configuration from the abandoned continuation. */
static cog_result_t publish_fork_page(cog_store_t *s, cog_store_owner_guard_t *g,
    cog_session_t *live, const cog_session_snapshot_t *old, uint64_t target, uint64_t branch)
{
    cog_session_snapshot_t next = *old;
    const cog_node_data_t *tip = node_find(old, target);
    if (!tip || !tip->message || tip->message->status != COG_MESSAGE_COMPLETE) return COG_ERROR_INVALID_STATE;
    cog_node_data_t *nodes = calloc(old->node_count, sizeof(*nodes));
    cog_turn_admission_t *events = old->turn_event_count ? calloc(old->turn_event_count, sizeof(*events)) : NULL;
    cog_tool_ledger_record_t *ledger = old->ledger_count ? calloc(old->ledger_count, sizeof(*ledger)) : NULL;
    cog_tool_job_record_t *jobs = old->tool_job_count ? calloc(old->tool_job_count, sizeof(*jobs)) : NULL;
    cog_session_context_binding_t *bindings = old->context_binding_count ?
        calloc(old->context_binding_count, sizeof(*bindings)) : NULL;
    cog_session_context_t *contexts = old->context_count ? calloc(old->context_count, sizeof(*contexts)) : NULL;
    cog_result_t rc = (!nodes || (old->turn_event_count && !events) || (old->ledger_count && !ledger) ||
        (old->tool_job_count && !jobs) ||
        (old->context_binding_count && !bindings) || (old->context_count && !contexts)) ? COG_ERROR_NOMEM : COG_OK;
    size_t start = old->node_count;
    for (const cog_node_data_t *n = tip; rc == COG_OK && n; n = node_find(old, n->parent_id)) {
        if (!start) { rc = COG_ERROR_PROTOCOL; break; }
        nodes[--start] = *n;
    }
    next.nodes = nodes ? nodes + start : NULL;
    next.node_count = old->node_count - start;
    next.turn_events = events; next.turn_event_count = 0U;
    next.ledger = ledger; next.ledger_count = 0U;
    next.tool_jobs = jobs; next.tool_job_count = 0U;
    next.context_bindings = bindings; next.context_binding_count = 0U;
    next.contexts = contexts; next.context_count = 0U;
    for (size_t i = 0; rc == COG_OK && i < old->turn_event_count; ++i)
        if (node_find(&next, old->turn_events[i].node_id)) events[next.turn_event_count++] = old->turn_events[i];
    for (size_t i = 0; rc == COG_OK && i < old->ledger_count; ++i)
        if (node_find(&next, old->ledger[i].assistant_node_id)) ledger[next.ledger_count++] = old->ledger[i];
    /* Job visibility is determined by its launch and receipt ancestry. All
     * jobs on the previous branch remain inspectable in its sealed head.
     * audit_high_water below prevents a later fork from reissuing a job ID. */
    for (size_t i = 0; rc == COG_OK && i < old->tool_job_count; ++i) {
        const cog_tool_job_record_t *job = &old->tool_jobs[i];
        if (!node_find(&next, job->assistant_node_id)) continue;
        if (job->receipt_node_id && !node_find(&next, job->receipt_node_id)) {
            rc = COG_ERROR_INVALID_STATE;
            break;
        }
        jobs[next.tool_job_count++] = *job;
    }
    for (size_t i = 0; rc == COG_OK && i < old->context_binding_count; ++i) {
        uint64_t anchor = old->context_bindings[i].anchor_node_id;
        if (!anchor || node_find(&next, anchor)) bindings[next.context_binding_count++] = old->context_bindings[i];
    }
    for (size_t i = 0; rc == COG_OK && i < old->context_count; ++i) {
        cog_session_summary_t summary;
        cog_result_t decoded = cog_session_summary_decode(&old->contexts[i], &summary);
        if (decoded == COG_OK && !node_find(&next, summary.last_node_id)) continue;
        if (decoded != COG_OK && decoded != COG_ERROR_NOT_FOUND) { rc = decoded; break; }
        contexts[next.context_count++] = old->contexts[i];
    }
    next.active_node_id = target;
    next.node_id_high_water = live->next_node_id - 1U; next.audit_high_water = live->audit_high_water;
    next.context_high_water = live->context_high_water; next.context_binding_high_water = live->context_binding_high_water;
    next.turn_branch_id = branch; next.turn_fork_node_id = target;
    next.selected_context_binding_id = tip->context_binding_id;
    if (rc == COG_OK) rc = publish_page(s, g, live, old, &next);
    free(contexts); free(bindings); free(jobs); free(ledger); free(events); free(nodes);
    return rc;
}

cog_result_t cog_store_restore_fork_page(cog_store_t *s, cog_store_owner_guard_t *g,
                                         cog_session_t *live, uint64_t node_id)
{
    if (!s || !g || !live) return COG_ERROR_NULL_PTR;
    if (s->backend != &cog_store_file_backend) return COG_ERROR_UNSUPPORTED;
    cog_result_t rc;
    if (!node_id) return COG_ERROR_INVALID_ARG;
    cog_session_snapshot_t head;
    rc = cog_session_snapshot_view(live, &head);
    if (rc != COG_OK) return rc;
    const bool resident = node_find(&head, node_id) != NULL;
    if (node_id > head.node_id_high_water) return COG_ERROR_NOT_FOUND;
    uint64_t high_branch = head.turn_branch_id;
    for (size_t i = 0; i < head.turn_event_count; ++i)
        if (head.turn_events[i].branch_id > high_branch) high_branch = head.turn_events[i].branch_id;
    if (high_branch == UINT64_MAX) return COG_ERROR_LIMIT;
    cog_store_checkpoint_t cursor = {0};
    cog_session_t *best = NULL;
    bool changed = !resident;
    for (;;) {
        cog_session_t *archived = NULL;
        rc = cog_store_previous_page(s, live->id, cursor, &archived, &cursor);
        if (rc == COG_ERROR_NOT_FOUND) break;
        if (rc != COG_OK) { cog_session_free(best); return rc; }
        cog_session_snapshot_t page;
        rc = cog_session_snapshot_view(archived, &page);
        if (rc != COG_OK) { cog_session_free(archived); cog_session_free(best); return rc; }
        if (page.node_id_high_water < node_id) { cog_session_free(archived); break; }
        if (node_find(&page, node_id)) {
            if (resident && !same_page_path(&head, &page, node_id)) changed = true;
            cog_session_free(best);
            best = archived;
        } else cog_session_free(archived);
    }
    if (!changed || !best) {
        cog_session_free(best);
        return resident ? COG_OK : COG_ERROR_NOT_FOUND;
    }
    cog_session_snapshot_t old;
    rc = page_guard(s, g, live);
    if (rc == COG_OK) rc = cog_session_snapshot_view(best, &old);
    const cog_node_data_t *target = rc == COG_OK ? node_find(&old, node_id) : NULL;
    if (rc == COG_OK && (!target || !paging_idle(best) || unresolved(&old) || pending_jobs(&old))) rc = COG_ERROR_INDETERMINATE;
    if (rc == COG_OK) rc = publish_fork_page(s, g, live, &old, node_id, high_branch + 1U);
    cog_session_free(best);
    return rc;
}


cog_result_t cog_store_admit_page_event(cog_store_t *store, cog_session_t *s, uint64_t branch,
    const cog_turn_event_t *e, uint64_t *sequence, bool *added)
{
    if (!s || !e || !sequence || !added) return COG_ERROR_NULL_PTR;
    size_t before = s->turn_event_count;
    cog_result_t rc = cog_session_admit_turn_event(s, branch, e, sequence);
    if (rc != COG_ERROR_UNSUPPORTED || !store) {
        if (rc == COG_OK) *added = s->turn_event_count > before;
        return rc;
    }
    /* An archived key requires its original branch and payload comparison.
     * Only the owner of this exact session/store may authorize an absent key. */
    cog_store_owner_guard_t *g = find_guard(store,s->id);
    if (!g || g->blocked || g->recovery || store->backend != &cog_store_file_backend) return COG_ERROR_DENIED;
    cog_store_checkpoint_t cursor = {0};
    bool saw_page = false;
    for (;;) {
        cog_session_t *archived = NULL;
        rc = cog_store_previous_page(store, s->id, cursor, &archived, &cursor);
        if (rc == COG_ERROR_NOT_FOUND) break;
        if (rc != COG_OK) return rc;
        saw_page = true;
        for (size_t i = 0; i < archived->turn_event_count; ++i) {
            const cog_turn_admission_t *row = &archived->turn_events[i];
            if (row->branch_id != branch || row->event.kind != e->kind ||
                row->event.source_id != e->source_id || row->event.ordinal != e->ordinal) continue;
            page_receipts_t map;
            rc = page_receipts_read(archived->contexts, archived->context_count, archived->turn_event_count, &map);
            if (rc == COG_OK && !page_event_content_equal(e, &row->event)) rc = COG_ERROR_PROTOCOL;
            if (rc == COG_OK) { *sequence = page_receipt_at(&map,i); *added = false; }
            cog_session_free(archived);
            return rc;
        }
        cog_session_free(archived);
    }
    if (!saw_page) return COG_ERROR_INDETERMINATE;
    rc = page_receipt_admit(s, branch, e, sequence, true, false);
    if (rc == COG_OK) *added = s->turn_event_count > before;
    return rc;
}
