/** @file workspace_confine.c @brief OS confinement for agent proposal sessions. */
#define _GNU_SOURCE
#include "workspace_internal.h"
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <cog/workspace.h>
#include <sys/syscall.h>
#include <unistd.h>

#if defined(__linux__) && defined(SYS_landlock_create_ruleset) && (defined(__x86_64__) || defined(__aarch64__))
#include <fcntl.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/landlock.h>
#include <linux/magic.h>
#include <linux/sched.h>
#include <linux/seccomp.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/vfs.h>

#if defined(__x86_64__)
#define COG_AUDIT_ARCH AUDIT_ARCH_X86_64
#else
#define COG_AUDIT_ARCH AUDIT_ARCH_AARCH64
#endif

/* Build against older Linux headers, but require truncate mediation (ABI 3).
 * No device ioctls, socket syscalls or signal syscalls pass the syscall filter. */
#define FS_TRUNCATE (UINT64_C(1) << 14)
#define FS_ALL ((UINT64_C(1) << 15) - 1)
#define FS_READ (LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_READ_DIR | LANDLOCK_ACCESS_FS_EXECUTE)
#define FS_SCRATCH (FS_READ | LANDLOCK_ACCESS_FS_WRITE_FILE | LANDLOCK_ACCESS_FS_REMOVE_DIR | \
    LANDLOCK_ACCESS_FS_REMOVE_FILE | LANDLOCK_ACCESS_FS_MAKE_DIR | LANDLOCK_ACCESS_FS_MAKE_REG | \
    LANDLOCK_ACCESS_FS_MAKE_SYM | LANDLOCK_ACCESS_FS_REFER | FS_TRUNCATE)

static const struct {
        const char *path;
        uint64_t rights;
} system_paths[] = {
        {"/usr", FS_READ}, {"/bin", FS_READ}, {"/lib", FS_READ}, {"/lib64", FS_READ},
        {"/etc/ld.so.cache", LANDLOCK_ACCESS_FS_READ_FILE},
        {"/etc/localtime", LANDLOCK_ACCESS_FS_READ_FILE},
        {"/dev/null", LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_WRITE_FILE},
        {"/dev/zero", LANDLOCK_ACCESS_FS_READ_FILE}, {"/dev/urandom", LANDLOCK_ACCESS_FS_READ_FILE}
    };

bool cog_workspace_policy_path_allowed(const char *absolute)
{
    if (!absolute || absolute[0] != '/') return false;
    char resolved[COG_WORKSPACE_PATH_BYTES];
    struct stat st;
    if (!realpath(absolute,resolved) || strcmp(absolute,resolved) || stat(absolute,&st) || !S_ISDIR(st.st_mode))
        return false;
    /* procfs and sysfs are never operator-selected work or private storage.
     * dev/shm remains available for a separately owned private tmpfs subdir. */
    if (!cog_workspace_disjoint_paths("/proc",absolute) || !cog_workspace_disjoint_paths("/sys",absolute)) return false;
    for (size_t i=0; i<sizeof(system_paths)/sizeof(system_paths[0]); ++i) {
        const char *trusted = system_paths[i].path;
        if (!cog_workspace_disjoint_paths(trusted,absolute)) return false;
        if (realpath(trusted,resolved)) {
            if (!cog_workspace_disjoint_paths(resolved,absolute)) return false;
        } else if (errno != ENOENT) return false;
    }
    return true;
}

static bool grant(int ruleset, int object, uint64_t rights)
{
    const struct landlock_path_beneath_attr path = {.allowed_access = rights, .parent_fd = object};
    return syscall(SYS_landlock_add_rule, ruleset, LANDLOCK_RULE_PATH_BENEATH, &path, 0U) == 0;
}

cog_result_t cog_workspace_check_scratch(int root, int scratch)
{
    struct stat workspace_stat, scratch_stat;
    struct statfs fs;
    if (fstat(root, &workspace_stat) || fstat(scratch, &scratch_stat) || fstatfs(scratch, &fs))
        return COG_ERROR_IO;
    if (fs.f_type != TMPFS_MAGIC || scratch_stat.st_uid != geteuid() || (scratch_stat.st_mode & 0777) != 0700 ||
        scratch_stat.st_dev == workspace_stat.st_dev) return COG_ERROR_DENIED;
    return syscall(SYS_landlock_create_ruleset, NULL, 0U, LANDLOCK_CREATE_RULESET_VERSION) < 3
        ? COG_ERROR_UNSUPPORTED : COG_OK;
}

cog_result_t cog_workspace_ruleset(int root, int scratch, int *out)
{
    const struct landlock_ruleset_attr attr = {.handled_access_fs = FS_ALL};
    int ruleset = (int)syscall(SYS_landlock_create_ruleset, &attr, sizeof(attr), 0U);
    if (ruleset < 0) return COG_ERROR_UNSUPPORTED;
    bool ok = grant(ruleset, root, FS_READ) && grant(ruleset, scratch, FS_SCRATCH);
    for (size_t i = 0; ok && i < sizeof(system_paths) / sizeof(system_paths[0]); ++i) {
        int fd = open(system_paths[i].path, O_PATH | O_CLOEXEC);
        if (fd < 0) { ok = errno == ENOENT; continue; }
        ok = grant(ruleset, fd, system_paths[i].rights);
        (void)close(fd);
    }
    if (!ok) { (void)close(ruleset); return COG_ERROR_UNSUPPORTED; }
    *out = ruleset;
    return COG_OK;
}

#define ALLOW(name) BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_##name, 0, 1), \
                    BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW)
#define DENY BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM)

/* Default deny on this native syscall ABI. Landlock mediates path operations.
 * Limit clones to ordinary subprocesses/threads, including the shell's pipes.
 * External signaling, IPC, namespace creation, metadata edits, tracing and
 * asynchronous I/O interfaces are outside the workspace command contract. */
static const struct sock_filter agent_filter[] = {
    BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, arch)),
    BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, COG_AUDIT_ARCH, 1, 0),
    BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),
    BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
    BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_clone, 0, 4),
    BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[0])),
    BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, CLONE_NEWNS | CLONE_NEWUTS | CLONE_NEWIPC | CLONE_NEWUSER |
             CLONE_NEWPID | CLONE_NEWNET | CLONE_NEWCGROUP | CLONE_PARENT | CLONE_PTRACE |
             CLONE_UNTRACED | CLONE_NEWTIME, 0, 1),
    DENY,
    BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
#ifdef SYS_clone3
    BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_clone3, 0, 1),
    BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | ENOSYS),
#endif
    BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_fcntl, 0, 18),
    BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[1])),
#define ALLOW_FCNTL(cmd) BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, cmd, 0, 1), BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW)
    ALLOW_FCNTL(F_DUPFD), ALLOW_FCNTL(F_DUPFD_CLOEXEC), ALLOW_FCNTL(F_GETFD), ALLOW_FCNTL(F_SETFD),
    ALLOW_FCNTL(F_GETFL), ALLOW_FCNTL(F_SETFL), ALLOW_FCNTL(F_GETLK), ALLOW_FCNTL(F_SETLK),
    DENY,
    ALLOW(read), ALLOW(write), ALLOW(readv), ALLOW(writev), ALLOW(pread64), ALLOW(pwrite64),
    ALLOW(openat), ALLOW(close), ALLOW(close_range), ALLOW(fstat), ALLOW(newfstatat), ALLOW(statx),
    ALLOW(lseek), ALLOW(getdents64), ALLOW(readlinkat), ALLOW(getcwd), ALLOW(chdir), ALLOW(fchdir),
    ALLOW(faccessat), ALLOW(faccessat2), ALLOW(mkdirat), ALLOW(unlinkat), ALLOW(renameat),
    ALLOW(renameat2), ALLOW(symlinkat), ALLOW(linkat), ALLOW(truncate), ALLOW(ftruncate),
    ALLOW(fallocate), ALLOW(fsync), ALLOW(fdatasync), ALLOW(umask), ALLOW(statfs), ALLOW(fstatfs),
    ALLOW(copy_file_range), ALLOW(sendfile), ALLOW(pipe2), ALLOW(dup), ALLOW(dup3),
    ALLOW(wait4), ALLOW(waitid), ALLOW(execve), ALLOW(exit), ALLOW(exit_group),
    ALLOW(brk), ALLOW(mmap), ALLOW(mprotect), ALLOW(munmap), ALLOW(mremap), ALLOW(madvise),
    ALLOW(rt_sigaction), ALLOW(rt_sigprocmask), ALLOW(rt_sigreturn), ALLOW(rt_sigsuspend),
    ALLOW(rt_sigpending), ALLOW(sigaltstack), ALLOW(set_tid_address), ALLOW(set_robust_list),
    ALLOW(futex), ALLOW(rseq), ALLOW(clock_gettime), ALLOW(clock_nanosleep), ALLOW(nanosleep),
    ALLOW(gettimeofday), ALLOW(times), ALLOW(getrusage), ALLOW(uname), ALLOW(getrandom),
    ALLOW(getpid), ALLOW(getppid), ALLOW(gettid), ALLOW(getuid), ALLOW(geteuid),
    ALLOW(getgid), ALLOW(getegid), ALLOW(getgroups), ALLOW(getpgid), ALLOW(getsid),
    ALLOW(getcpu), ALLOW(sched_getaffinity), ALLOW(sched_yield), ALLOW(pselect6), ALLOW(ppoll),
#if defined(__x86_64__)
    ALLOW(open), ALLOW(creat), ALLOW(access), ALLOW(stat), ALLOW(lstat), ALLOW(getdents),
    ALLOW(readlink), ALLOW(mkdir), ALLOW(rmdir), ALLOW(unlink), ALLOW(rename), ALLOW(symlink),
    ALLOW(link), ALLOW(dup2), ALLOW(pipe), ALLOW(fork), ALLOW(vfork), ALLOW(poll), ALLOW(select),
    ALLOW(arch_prctl), ALLOW(getpgrp), ALLOW(time), ALLOW(getrlimit),
#endif
    DENY
};

bool cog_workspace_restrict_shell(int ruleset)
{
    const struct sock_fprog program = {
        .len = (unsigned short)(sizeof(agent_filter) / sizeof(agent_filter[0])),
        .filter = (struct sock_filter *)(void *)agent_filter
    };
    return prctl(PR_SET_NO_NEW_PRIVS, 1UL, 0UL, 0UL, 0UL) == 0 &&
        syscall(SYS_landlock_restrict_self, ruleset, 0U) == 0 &&
        prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program) == 0;
}
#else
bool cog_workspace_policy_path_allowed(const char *absolute) { (void)absolute; return false; }
cog_result_t cog_workspace_check_scratch(int root, int scratch)
{ (void)root; (void)scratch; return COG_ERROR_UNSUPPORTED; }
cog_result_t cog_workspace_ruleset(int root, int scratch, int *out)
{
    (void)root; (void)scratch; (void)out;
    return COG_ERROR_UNSUPPORTED;
}
bool cog_workspace_restrict_shell(int ruleset) { (void)ruleset; return false; }
#endif
