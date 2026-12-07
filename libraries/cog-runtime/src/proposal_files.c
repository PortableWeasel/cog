#define _POSIX_C_SOURCE 200809L
#include "proposal_internal.h"
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

static cog_result_t failure(void)
{
    return errno == ENOENT ? COG_ERROR_NOT_FOUND :
        errno == ELOOP || errno == ENOTDIR || errno == EACCES ? COG_ERROR_DENIED : COG_ERROR_IO;
}
static int directory(int parent, const char *name, bool create)
{
    int fd = openat(parent,name,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if (fd < 0 && errno == ENOENT && create) {
        if (mkdirat(parent,name,0700)) {
            if (errno != EEXIST) return -1;
        } else if (fsync(parent)) return -1;
        fd = openat(parent,name,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    }
    return fd;
}
static int open_root(const char *path)
{
    if (!path || path[0] != '/' || strlen(path) >= 4096U) {errno = EINVAL; return -1;}
    int fd = open("/",O_DIRECTORY|O_RDONLY|O_CLOEXEC);
    char copy[4096], *save = NULL;
    strcpy(copy,path);
    for (char *p = strtok_r(copy,"/",&save); fd >= 0 && p; p = strtok_r(NULL,"/",&save)) {
        if (!strcmp(p,".") || !strcmp(p,"..")) {close(fd); errno=EINVAL; return -1;}
        int child = directory(fd,p,false);
        int error = errno;
        close(fd); fd = child; errno = error;
    }
    return fd;
}
cog_result_t proposal_open(const cog_proposal_scope_t *scope, bool staging, proposal_scope_files_t *f)
{
    *f = (proposal_scope_files_t){.settings=-1,.workspace=-1,.private_dir=-1};
    if (!scope || !scope->session_id || !*scope->session_id || strlen(scope->session_id) > 127U ||
        strspn(scope->session_id,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.") != strlen(scope->session_id))
        return COG_ERROR_INVALID_ARG;
    f->settings = open_root(scope->settings_directory);
    if (f->settings < 0) return failure();
    f->workspace = open_root(scope->workspace);
    if (f->workspace < 0) return failure();
    struct stat s,w,st;
    if (fstat(f->settings,&s) || fstat(f->workspace,&w)) return COG_ERROR_IO;
    snprintf(f->identity,sizeof(f->identity),"%ju/%ju/%ju/%ju",
        (uintmax_t)s.st_dev,(uintmax_t)s.st_ino,(uintmax_t)w.st_dev,(uintmax_t)w.st_ino);
    snprintf(f->settings_path,sizeof(f->settings_path),"/proc/self/fd/%d/.",f->settings);
    f->private_dir = directory(f->settings,".proposals",true);
    if (f->private_dir < 0) return failure();
    if (fstat(f->private_dir,&st) || st.st_uid != geteuid() || (st.st_mode & 077)) return COG_ERROR_DENIED;
    if (flock(f->private_dir,LOCK_EX | (staging ? LOCK_NB : 0)) == 0) return COG_OK;
    return staging && errno == EWOULDBLOCK ? COG_ERROR_AGAIN : COG_ERROR_IO;
}
void proposal_close(proposal_scope_files_t *f)
{
    if (f->private_dir >= 0) close(f->private_dir);
    if (f->workspace >= 0) close(f->workspace);
    if (f->settings >= 0) close(f->settings);
}
cog_result_t proposal_digest(const void *bytes, size_t length, char hex[65])
{
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned n;
    if (!EVP_Digest(bytes,length,digest,&n,EVP_sha256(),NULL) || n != 32U) return COG_ERROR_IO;
    for (size_t i=0; i<n; ++i) snprintf(hex+i*2U,3,"%02x",(unsigned)digest[i]);
    return COG_OK;
}
cog_result_t proposal_read_file(int parent, const char *name, size_t max, bool private_file,
    char **bytes, size_t *len, char identity[192])
{
    *bytes = NULL; *len = 0;
    int fd = openat(parent,name,O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
    if (fd < 0) return failure();
    struct stat st;
    cog_result_t rc = COG_OK;
    if (fstat(fd,&st)) rc = COG_ERROR_IO;
    else if (!S_ISREG(st.st_mode) || st.st_nlink != 1 ||
        (private_file && (st.st_uid != geteuid() || (st.st_mode & 077)))) rc = COG_ERROR_DENIED;
    else if (st.st_size < 0 || (uintmax_t)st.st_size > max) rc = COG_ERROR_LIMIT;
    char *out = NULL;
    size_t size = 0, at = 0;
    if (rc == COG_OK) {
        size = (size_t)st.st_size;
        out = malloc(size+1U);
        if (!out) rc = COG_ERROR_NOMEM;
    }
    while (rc == COG_OK && at < size) {
        ssize_t n = read(fd,out+at,size-at);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) rc = COG_ERROR_IO;
        else at += (size_t)n;
    }
    if (rc == COG_OK && (read(fd,out+size,1) != 0 || memchr(out,0,size))) rc = COG_ERROR_PROTOCOL;
    if (rc == COG_OK && identity) {
        char hash[65];
        rc = proposal_digest(out,size,hash);
        if (rc == COG_OK) snprintf(identity,192,"%ju/%ju/%s",(uintmax_t)st.st_dev,(uintmax_t)st.st_ino,hash);
    }
    close(fd);
    if (rc != COG_OK) {free(out); return rc;}
    out[size] = 0; *bytes = out; *len = size;
    return COG_OK;
}
cog_result_t proposal_write_file(int parent, const char *name, const char *bytes, size_t len, bool replace)
{
    unsigned char random[12];
    if (RAND_bytes(random,sizeof(random)) != 1) return COG_ERROR_IO;
    char temp[35] = ".pending-";
    for (size_t i=0;i<sizeof(random);++i) snprintf(temp+9U+2U*i,3,"%02x",(unsigned)random[i]);
    int fd = openat(parent,temp,O_CREAT|O_EXCL|O_WRONLY|O_NOFOLLOW|O_CLOEXEC,0600);
    if (fd < 0) return failure();
    size_t at = 0;
    cog_result_t rc = COG_OK;
    while (at < len) {
        ssize_t n = write(fd,bytes+at,len-at);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {rc=COG_ERROR_IO; break;}
        at += (size_t)n;
    }
    if (rc == COG_OK && replace) {
        struct stat previous;
        if (fstatat(parent,name,&previous,AT_SYMLINK_NOFOLLOW) || !S_ISREG(previous.st_mode) ||
                previous.st_nlink != 1) rc=COG_ERROR_INVALID_STATE;
        else if (fchmod(fd,previous.st_mode & 0777U)) rc=COG_ERROR_IO;
    }
    if (rc == COG_OK && fsync(fd)) rc=COG_ERROR_IO;
    if (close(fd)) rc=COG_ERROR_IO;
    if (rc == COG_OK && replace && renameat(parent,temp,parent,name)) rc=COG_ERROR_IO;
    if (rc == COG_OK && !replace) {
        if (linkat(parent,temp,parent,name,0)) rc=errno==EEXIST ? COG_ERROR_INVALID_STATE : COG_ERROR_IO;
        else if (unlinkat(parent,temp,0)) rc=COG_ERROR_INDETERMINATE;
    }
    if (rc == COG_OK && fsync(parent)) rc=COG_ERROR_INDETERMINATE;
    if (rc != COG_OK) (void)unlinkat(parent,temp,0);
    return rc;
}
cog_result_t proposal_source_parent(const proposal_scope_files_t *f, const char *kind,
    const char *name, bool role_flat, bool create, int *parent, char leaf[96])
{
    *parent = -1;
    if (!proposal_name_valid(name)) return COG_ERROR_INVALID_ARG;
    if (!strcmp(kind,"role")) {
        *parent = directory(f->settings,role_flat ? "." : "agents",create);
        snprintf(leaf,96,"%s.md",name);
    } else if (!strcmp(kind,"skill")) {
        int a = directory(f->workspace,".agents",create);
        if (a < 0) return failure();
        int skills = directory(a,"skills",create);
        int e = errno;
        close(a); errno = e;
        if (skills < 0) return failure();
        *parent = directory(skills,name,create);
        e = errno; close(skills); errno = e;
        strcpy(leaf,"SKILL.md");
    } else return COG_ERROR_INVALID_ARG;
    return *parent >= 0 ? COG_OK : failure();
}
