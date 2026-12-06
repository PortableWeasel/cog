/** @file test_store_fencing.c
 * @brief Real exec/OS lock/crash tests and durable transaction syscall faults.
 * Link with wrappers around journal and manifest publication syscalls.
 * Fault wrappers call real syscalls except one deliberate EIO or abrupt exit.
 */
#define _POSIX_C_SOURCE 200809L
#include <cog/session_store.h>
#include <cog/session_pages.h>
#include <cog/session_summary.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <assert.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { (void)fprintf(stderr,"%s:%d: %s\n",__FILE__,__LINE__,#c); exit(1); } } while (0)
/* Test-only fault state, never linked into the production library. */
static unsigned boundary, trigger;
static bool crash_fault, enabled, fail_temp_unlink, fail_tail_truncate;
static int pause_ready_fd=-1, pause_release_fd=-1;
static bool watch_parent, fail_parent_sync;
static struct stat parent_identity;
static size_t parent_syncs, watched_publications;
static bool reject_allocations;
/* Observe linker-wrapper effects across builtin/libc leaf assumptions. */
static volatile size_t allocation_attempts, allocation_failure;
void *__real_malloc(size_t n);
void *__real_calloc(size_t n,size_t size);
void *__real_realloc(void *p,size_t n);
char *__real_strdup(const char *text);
void *__wrap_malloc(size_t n);
void *__wrap_calloc(size_t n,size_t size);
void *__wrap_realloc(void *p,size_t n);
char *__wrap_strdup(const char *text);
static bool allocation_fails(void)
{
    ++allocation_attempts;
    return reject_allocations || (allocation_failure != 0U && allocation_attempts == allocation_failure);
}
void *__wrap_malloc(size_t n) { return allocation_fails() ? NULL : __real_malloc(n); }
void *__wrap_calloc(size_t n,size_t size) { return allocation_fails() ? NULL : __real_calloc(n,size); }
void *__wrap_realloc(void *p,size_t n) { return allocation_fails() ? NULL : __real_realloc(p,n); }
char *__wrap_strdup(const char *text) { return allocation_fails() ? NULL : __real_strdup(text); }
int __real_unlinkat(int dir,const char *path,int flags);
int __wrap_unlinkat(int dir,const char *path,int flags);
int __real_fsync(int fd);
int __real_renameat(int olddir,const char *oldname,int newdir,const char *newname);
int __real_ftruncate(int fd,off_t length);
ssize_t __real_write(int fd,const void *p,size_t n);
int __wrap_fsync(int fd);
int __wrap_renameat(int olddir,const char *oldname,int newdir,const char *newname);
int __wrap_ftruncate(int fd,off_t length);
ssize_t __wrap_write(int fd,const void *p,size_t n);
static bool fail_now(void)
{
    if (!enabled) return false;
    ++boundary;
    if (boundary != trigger) return false;
    if (crash_fault) _exit(77);
    errno=EIO;return true;
}
int __wrap_fsync(int fd)
{
    if(watch_parent){
        struct stat st;CHECK(fstat(fd,&st)==0);
        if(st.st_dev==parent_identity.st_dev && st.st_ino==parent_identity.st_ino){
            ++parent_syncs;
            if(fail_parent_sync){errno=EIO;return -1;}
        }
    }
    return fail_now() ? -1 : __real_fsync(fd);
}
int __wrap_renameat(int a,const char *b,int c,const char *d)
{
    if(watch_parent && strcmp(d,"manifest.bin")==0){CHECK(parent_syncs!=0U);++watched_publications;}
    if(pause_ready_fd>=0){
        char ready='R';CHECK(__real_write(pause_ready_fd,&ready,1U)==1);CHECK(read(pause_release_fd,&ready,1U)==1);
        pause_ready_fd=-1;
    }
    return fail_now() ? -1 : __real_renameat(a,b,c,d);
}
int __wrap_unlinkat(int dir,const char *path,int flags)
{
    if(fail_temp_unlink && strcmp(path,".manifest.tmp")==0){fail_temp_unlink=false;errno=EIO;return -1;}
    return fail_now() ? -1 : __real_unlinkat(dir,path,flags);
}
int __wrap_ftruncate(int fd,off_t length)
{
    if(fail_tail_truncate){fail_tail_truncate=false;errno=EIO;return -1;}
    return fail_now() ? -1 : __real_ftruncate(fd,length);
}
ssize_t __wrap_write(int fd,const void *p,size_t n)
{ return fail_now() ? -1 : __real_write(fd,p,n); }
static void cleanup(const char *path)
{
    DIR *d=opendir(path);CHECK(d!=NULL);struct dirent *de;
    while((de=readdir(d))!=NULL){
        if(strcmp(de->d_name,".")==0 || strcmp(de->d_name,"..")==0)continue;
        char p[1024];CHECK(snprintf(p,sizeof(p),"%s/%s",path,de->d_name)>0);
        struct stat st;CHECK(lstat(p,&st)==0);if(S_ISDIR(st.st_mode))cleanup(p);else CHECK(unlink(p)==0);
    }
    CHECK(closedir(d)==0);CHECK(rmdir(path)==0);
}
static cog_store_t *store(const char *base,bool owned)
{ cog_store_t *s=NULL;CHECK(cog_store_new(&s,&(cog_store_config_t){.base_dir=base,.require_owner=owned,.max_record_bytes=1048576U})==COG_OK);return s; }
static cog_session_t *session(const char *id)
{ cog_session_t *s=NULL;CHECK(cog_session_new(&s,&(cog_session_config_t){.id=id,.max_nodes=16U,.max_payload_bytes=65536U})==COG_OK);return s; }
static cog_session_node_t *proposal(cog_session_t *s)
{
    const cog_message_tool_call_t c={.id="call",.name="effect",.arguments="{}",.arguments_len=2U};
    const cog_message_t m={.role=COG_MESSAGE_ROLE_ASSISTANT,.tool_calls=&c,.tool_call_count=1U};
    cog_session_node_t *n=NULL;CHECK(cog_session_append(s,&m,&n)==COG_OK);return n;
}
static int child_probe(const char *base,bool hold)
{
    cog_store_t *s=store(base,true);cog_store_owner_guard_t *g=NULL;
    cog_result_t rc=cog_store_owner_acquire(s,"process",(cog_store_owner_t){1U,101U},&g);
    if(!hold){cog_store_free(s);return rc==COG_ERROR_AGAIN ? 0 : 2;}
    CHECK(rc==COG_OK);
    cog_session_t *conversation=session("process");cog_session_node_t *n=proposal(conversation);
    CHECK(cog_session_tool_transition(conversation,n,"call",COG_TOOL_EXECUTION_PROPOSED,COG_TOOL_EXECUTION_STARTED)==COG_OK);
    CHECK(cog_store_save(s,conversation)==COG_OK);
    char ready='R';CHECK(write(STDOUT_FILENO,&ready,1U)==1);
    /* The parent kills this independently exec'd owner after durable STARTED. */
    for(;;)pause();
}
static void exec_probe(const char *exe,const char *base)
{
    pid_t pid=fork();CHECK(pid>=0);
    if(pid==0){execl(exe,exe,"probe",base,(char *)NULL);_exit(127);}
    int status;CHECK(waitpid(pid,&status,0)==pid);CHECK(WIFEXITED(status)&&WEXITSTATUS(status)==0);
}
static void process_crash(const char *exe,const char *base)
{
    cog_store_t *s=store(base,true);cog_store_checkpoint_t cp={0};
    cog_store_owner_t one={1U,101U},two={2U,202U},three={3U,303U};
    CHECK(cog_store_owner_compare_exchange(s,"process",(cog_store_owner_t){0},one,cp)==COG_OK);
    cog_store_owner_guard_t *g=NULL;CHECK(cog_store_owner_acquire(s,"process",one,&g)==COG_OK);
    char anchor[1024];CHECK(snprintf(anchor,sizeof(anchor),"%s/process/.owner.lock",base)>0);
    struct stat before,after;CHECK(stat(anchor,&before)==0);
    exec_probe(exe,base);CHECK(cog_store_delete(s,"process")==COG_ERROR_UNSUPPORTED);
    CHECK(cog_store_owner_release(g)==COG_OK);
    int pipefd[2];CHECK(pipe(pipefd)==0);pid_t pid=fork();CHECK(pid>=0);
    if(pid==0){CHECK(close(pipefd[0])==0);CHECK(dup2(pipefd[1],STDOUT_FILENO)==STDOUT_FILENO);CHECK(close(pipefd[1])==0);
        execl(exe,exe,"hold",base,(char *)NULL);_exit(127);}
    CHECK(close(pipefd[1])==0);char ready=0;CHECK(read(pipefd[0],&ready,1U)==1 && ready=='R');CHECK(close(pipefd[0])==0);
    CHECK(cog_store_owner_compare_exchange(s,"process",one,two,(cog_store_checkpoint_t){1U})==COG_ERROR_AGAIN);
    CHECK(kill(pid,SIGKILL)==0);int status;CHECK(waitpid(pid,&status,0)==pid && WIFSIGNALED(status));
    /* Reap/fence completed. Fresh process incarnation can now admit recovery. */
    CHECK(cog_store_owner_read(s,"process",&one,&cp)==COG_OK && cp.generation==1U);
    CHECK(cog_store_owner_compare_exchange(s,"process",one,two,cp)==COG_OK);
    CHECK(cog_store_owner_acquire(s,"process",two,&g)==COG_ERROR_INDETERMINATE && g==NULL);
    CHECK(cog_store_owner_acquire_recovery(s,"process",two,&g)==COG_OK);
    cog_session_t *conversation=NULL;CHECK(cog_store_load(s,"process",&conversation)==COG_OK);
    cog_message_t r={.role=COG_MESSAGE_ROLE_TOOL,.tool_call_id="call",.content="unknown effect acknowledged",.content_len=27U};
    CHECK(cog_session_reconcile_tool(conversation,cog_session_root(conversation),"call",COG_TOOL_EXECUTION_ACKNOWLEDGED,&r,NULL)==COG_OK);
    CHECK(cog_store_save(s,conversation)==COG_OK);CHECK(cog_store_owner_read(s,"process",&two,&cp)==COG_OK);
    CHECK(cog_store_owner_release(g)==COG_OK);CHECK(cog_store_owner_compare_exchange(s,"process",two,three,cp)==COG_OK);
    CHECK(cog_store_owner_acquire(s,"process",three,&g)==COG_OK);CHECK(cog_store_owner_release(g)==COG_OK);
    CHECK(stat(anchor,&after)==0 && before.st_dev==after.st_dev && before.st_ino==after.st_ino);
    CHECK(cog_store_delete(s,"process")==COG_ERROR_UNSUPPORTED);
    cog_session_free(conversation);cog_store_free(s);
}
static void job_admission_capacity(const char *base)
{
    const char *id = "job-capacity";
    cog_store_t *st = NULL;
    const cog_store_config_t sc = {.base_dir = base, .require_owner = true, .max_record_bytes = 8192U};
    CHECK(cog_store_new(&st, &sc) == COG_OK);
    const cog_store_owner_t owner = {1U, 11U};
    cog_store_owner_guard_t *guard = NULL;
    CHECK(cog_store_owner_compare_exchange(st, id, (cog_store_owner_t){0}, owner,
        (cog_store_checkpoint_t){0}) == COG_OK);
    CHECK(cog_store_owner_acquire(st, id, owner, &guard) == COG_OK);
    const cog_session_config_t cfg = {.id = id, .max_nodes = 8U, .max_payload_bytes = 32768U,
        .max_tool_jobs = 1U, .max_tool_job_output_bytes = 8192U};
    cog_session_t *conversation = NULL;
    CHECK(cog_session_new(&conversation, &cfg) == COG_OK);
    const cog_message_tool_call_t call = {.id = "launch", .name = "start_background",
        .arguments = "{}", .arguments_len = 2U};
    const cog_message_t assistant = {.role = COG_MESSAGE_ROLE_ASSISTANT, .tool_calls = &call,
        .tool_call_count = 1U};
    cog_session_node_t *node = NULL;
    CHECK(cog_session_append(conversation, &assistant, &node) == COG_OK);
    CHECK(cog_store_save(st, conversation) == COG_OK);
    cog_tool_job_id_t job_id;
    CHECK(cog_session_tool_job_intent(conversation, node, "launch", &job_id) == COG_OK);
    CHECK(cog_store_save(st, conversation) == COG_ERROR_LIMIT);
    cog_store_owner_t read_owner;
    cog_store_checkpoint_t cp;
    CHECK(cog_store_owner_read(st, id, &read_owner, &cp) == COG_OK && cp.generation == 1U);
    CHECK(cog_store_owner_release(guard) == COG_OK);
    cog_session_free(conversation);
    CHECK(cog_store_owner_acquire(st, id, owner, &guard) == COG_OK);
    CHECK(cog_store_owner_release(guard) == COG_OK);
    cog_store_free(st);
}

/* Release the guard at each durable edge to simulate loss of the live owner. */
static void recover_background_job(const char *base, bool accepted)
{
    const char *id = accepted ? "receipt-job" : "intent-job";
    cog_store_t *st = store(base, true);
    cog_store_owner_t owner = {1U, 11U}, replacement = {2U, 12U};
    cog_store_checkpoint_t cp = {0U};
    cog_store_owner_guard_t *guard = NULL;
    CHECK(cog_store_owner_compare_exchange(st, id, (cog_store_owner_t){0}, owner, cp) == COG_OK);
    CHECK(cog_store_owner_acquire(st, id, owner, &guard) == COG_OK);
    cog_session_t *conversation = NULL;
    const cog_session_config_t cfg = {.id = id, .max_nodes = 12U, .max_payload_bytes = 32768U,
        .max_turn_events = accepted ? 2U : 0U, .max_tool_jobs = 2U, .max_tool_job_output_bytes = 256U};
    CHECK(cog_session_new(&conversation, &cfg) == COG_OK);
    if (accepted) {
        const cog_turn_event_t first = {.kind=COG_TURN_USER, .source_id=0, .ordinal=1, .text="launch", .text_bytes=6};
        uint64_t sequence;
        size_t count;
        CHECK(cog_session_admit_turn_event(conversation, 0, &first, &sequence) == COG_OK);
        CHECK(cog_session_commit_ready_turn_events(conversation, 0, NULL, &count) == COG_OK && count == 1);
    }
    const cog_message_tool_call_t call = {.id = "launch", .name = "start_background",
        .arguments = "{}", .arguments_len = 2U};
    const cog_message_t assistant = {.role = COG_MESSAGE_ROLE_ASSISTANT, .tool_calls = &call,
        .tool_call_count = 1U};
    cog_session_node_t *node = NULL;
    CHECK(cog_session_append(conversation, &assistant, &node) == COG_OK);
    CHECK(cog_store_save(st, conversation) == COG_OK);
    cog_tool_job_id_t job_id = 0U;
    CHECK(cog_session_tool_job_intent(conversation, node, "launch", &job_id) == COG_OK);
    CHECK(cog_store_save(st, conversation) == COG_OK);
    uint64_t receipt = 0U;
    if (accepted) {
        CHECK(cog_session_tool_job_accept(conversation, job_id) == COG_OK);
        CHECK(cog_store_save(st, conversation) == COG_OK);
        cog_tool_job_record_t job;
        CHECK(cog_session_tool_job(conversation, job_id, &job) == COG_OK);
        receipt = job.receipt_node_id;
        CHECK(receipt != 0U);
        const cog_message_t next = {.role = COG_MESSAGE_ROLE_USER,
            .content = "unrelated", .content_len = 9U};
        CHECK(cog_session_append(conversation, &next, NULL) == COG_OK);
        CHECK(cog_store_save(st, conversation) == COG_OK);
    }
    CHECK(cog_store_checkpoint_save(st, conversation, guard, &cp) == COG_ERROR_INDETERMINATE);
    CHECK(cog_store_owner_release(guard) == COG_OK);
    cog_session_free(conversation);
    CHECK(cog_store_owner_read(st, id, &owner, &cp) == COG_OK);
    CHECK(cog_store_owner_compare_exchange(st, id, owner, replacement, cp) == COG_OK);
    CHECK(cog_store_owner_acquire(st, id, replacement, &guard) == COG_ERROR_INDETERMINATE);
    CHECK(cog_store_owner_acquire_recovery(st, id, replacement, &guard) == COG_OK);
    cog_store_load_report_t report;
    CHECK(cog_store_load_ex(st, id, COG_STORE_LOAD_REPLAY, &conversation, &report) == COG_ERROR_INDETERMINATE);
    CHECK(conversation == NULL);
    CHECK(cog_store_history_load(st, id, &conversation, &report) == COG_OK);
    CHECK(report.checkpoint_generation == cp.generation);
    CHECK(report.indeterminate_jobs == 1U && report.indeterminate_tools == (accepted ? 0U : 1U));
    CHECK(!report.replay_safe && report.source_version == (accepted ? 6U : 4U));
    cog_tool_job_record_t job;
    CHECK(cog_session_tool_job(conversation, job_id, &job) == COG_OK);
    CHECK(job.state == COG_TOOL_JOB_INDETERMINATE && job.receipt_node_id == receipt);
    cog_session_snapshot_t restored;
    CHECK(cog_session_snapshot_view(conversation, &restored) == COG_OK);
    size_t nodes_before = restored.node_count;
    const cog_tool_output_t outcome = {.status = COG_ERROR_IO, .output = "x", .output_len = 1U,
        .side_effects_possible = true, .exit_status = 3, .exit_status_known = true};
    CHECK(cog_session_tool_job_reconcile(conversation, job_id, accepted ? &outcome : NULL,
        "fenced", 6U) == COG_OK);
    CHECK(cog_store_save(st, conversation) == COG_OK);
    CHECK(cog_store_owner_release(guard) == COG_OK);
    cog_session_free(conversation);
    CHECK(cog_store_load_ex(st, id, COG_STORE_LOAD_REPLAY, &conversation, &report) == COG_OK);
    CHECK(report.indeterminate_jobs == 0U && report.replay_safe);
    CHECK(cog_session_snapshot_view(conversation, &restored) == COG_OK);
    CHECK(restored.node_count == nodes_before + (accepted ? 0U : 1U));
    CHECK(cog_session_tool_job(conversation, job_id, &job) == COG_OK);
    CHECK(job.receipt_node_id == receipt && strcmp(job.evidence, "fenced") == 0);
    if (accepted) {
        CHECK(restored.turn_event_count == 2 && restored.turn_events[1].event.kind == COG_TURN_JOB_RESULT);
        CHECK(restored.turn_events[1].event.source_id == job_id && !restored.turn_events[1].node_id);
        CHECK(strstr(restored.turn_events[1].event.text, "exit_status=3\nx") != NULL);
        CHECK(job.state == COG_TOOL_JOB_FINISHED && job.outcome != NULL);
        CHECK(job.outcome->exit_status_known && job.outcome->exit_status == 3);
        CHECK(job.outcome->status == COG_ERROR_IO && strcmp(job.outcome->output, "x") == 0);
    } else CHECK(job.state == COG_TOOL_JOB_ACKNOWLEDGED);
    /* A replacement session with the same identity cannot overwrite operator
     * evidence, even under a freshly admitted normal owner. */
    CHECK(cog_store_owner_read(st, id, &replacement, &cp) == COG_OK);
    const cog_store_owner_t next_owner = {3U, 13U};
    CHECK(cog_store_owner_compare_exchange(st, id, replacement, next_owner, cp) == COG_OK);
    CHECK(cog_store_owner_acquire(st, id, next_owner, &guard) == COG_OK);
    cog_tool_job_record_t altered = restored.tool_jobs[0];
    altered.evidence = "forged";
    altered.evidence_bytes = 6U;
    restored.tool_jobs = &altered;
    cog_session_t *forged = NULL;
    CHECK(cog_session_restore(&forged, &cfg, &restored) == COG_OK);
    CHECK(cog_store_save(st, forged) == COG_ERROR_INVALID_STATE);
    CHECK(cog_store_owner_release(guard) == COG_OK);
    cog_session_free(forged);
    cog_session_free(conversation);
    cog_store_free(st);
}

static void save_faults(bool crash)
{
    /* Each intercepted boundary is a real write/fsync/link/rename operation.
     * Restart must expose exactly the old or new complete transaction, never a
     * partial generation; immutable checkpoint 1 remains byte-valid throughout. */
    unsigned total=0U;
    for(unsigned at=1U;at<64U;++at){
        char base[]="/tmp/cog-store-publish-XXXXXX";CHECK(mkdtemp(base)!=NULL);
        cog_store_t *s=store(base,false);cog_session_t *c=session("transaction");
        cog_session_node_t *assistant=proposal(c);
        CHECK(cog_session_tool_transition(c,assistant,"call",COG_TOOL_EXECUTION_PROPOSED,COG_TOOL_EXECUTION_STARTED)==COG_OK);
        CHECK(cog_store_save(s,c)==COG_OK);
        CHECK(cog_session_tool_transition(c,assistant,"call",COG_TOOL_EXECUTION_STARTED,COG_TOOL_EXECUTION_SUCCEEDED)==COG_OK);
        const cog_message_t result={.role=COG_MESSAGE_ROLE_TOOL,.tool_call_id="call",.content="one effect",.content_len=10U};
        CHECK(cog_session_append(c,&result,NULL)==COG_OK);
        if(crash){
            pid_t pid=fork();CHECK(pid>=0);
            if(pid==0){boundary=0U;trigger=at;crash_fault=true;enabled=true;cog_result_t rc=cog_store_save(s,c);enabled=false;_exit(rc==COG_OK?0:3);}
            int status;CHECK(waitpid(pid,&status,0)==pid && WIFEXITED(status));
            CHECK(WEXITSTATUS(status)==0 || WEXITSTATUS(status)==77);
            if(WEXITSTATUS(status)==0)total=at-1U;
        }else{
            boundary=0U;trigger=at;crash_fault=false;enabled=true;cog_result_t rc=cog_store_save(s,c);enabled=false;
            CHECK(rc==COG_OK || rc==COG_ERROR_IO);if(rc==COG_OK)total=boundary;
        }
        cog_store_free(s);s=store(base,false);cog_session_t *out=NULL;cog_store_load_report_t r;
        CHECK(cog_store_load_ex(s,"transaction",COG_STORE_LOAD_REPLAY,&out,&r)==COG_OK);
        cog_session_snapshot_t v;CHECK(cog_session_snapshot_view(out,&v)==COG_OK);
        CHECK(v.node_count==1U || v.node_count==2U);CHECK(v.ledger_count==1U);
        if(v.node_count==1U)CHECK(v.ledger[0].state==COG_TOOL_EXECUTION_INDETERMINATE);
        else CHECK(v.ledger[0].state==COG_TOOL_EXECUTION_SUCCEEDED && strcmp(v.nodes[1].content,"one effect")==0);
        cog_session_free(out);out=NULL;
        CHECK(cog_store_checkpoint_load(s,"transaction",(cog_store_checkpoint_t){1U},COG_STORE_LOAD_REPLAY,&out,&r)==COG_OK);
        CHECK(cog_session_snapshot_view(out,&v)==COG_OK && v.node_count==1U &&
            v.ledger[0].state==COG_TOOL_EXECUTION_INDETERMINATE);cog_session_free(out);
        /* Recovery can retry without making earlier committed tokens reusable. */
        CHECK(cog_store_save(s,c)==COG_OK);
        cog_store_free(s);cog_session_free(c);cleanup(base);
        if(total!=0U)break;
    }
    CHECK(total>=10U);(void)printf("%s: %u transaction syscall boundaries\n",crash?"crash":"EIO",total);
}
static void cas_faults(bool crash)
{
    unsigned total=0U;
    for(unsigned at=1U;at<32U;++at){
        char base[]="/tmp/cog-store-owner-XXXXXX";CHECK(mkdtemp(base)!=NULL);
        cog_store_t *s=store(base,true);cog_store_owner_t zero={0},one={1U,111U},two={2U,222U};cog_store_checkpoint_t cp={0};
        CHECK(cog_store_owner_compare_exchange(s,"owner",zero,one,cp)==COG_OK);
        if(crash){
            pid_t pid=fork();CHECK(pid>=0);
            if(pid==0){boundary=0U;trigger=at;crash_fault=true;enabled=true;
                cog_result_t rc=cog_store_owner_compare_exchange(s,"owner",one,two,cp);enabled=false;_exit(rc==COG_OK?0:3);}
            int status;CHECK(waitpid(pid,&status,0)==pid && WIFEXITED(status));
            CHECK(WEXITSTATUS(status)==0 || WEXITSTATUS(status)==77);if(WEXITSTATUS(status)==0)total=at-1U;
        }else{
            boundary=0U;trigger=at;crash_fault=false;enabled=true;
            cog_result_t rc=cog_store_owner_compare_exchange(s,"owner",one,two,cp);enabled=false;
            CHECK(rc==COG_OK || rc==COG_ERROR_IO || rc==COG_ERROR_INDETERMINATE);if(rc==COG_OK)total=boundary;
        }
        cog_store_free(s);s=store(base,true);cog_store_owner_t actual;
        CHECK(cog_store_owner_read(s,"owner",&actual,&cp)==COG_OK && (actual.epoch==1U || actual.epoch==2U));
        /* Lost ACK or final directory fsync failure resolves by identical retry,
         * which revalidates and fsync-confirms instead of guessing rollback. */
        CHECK(cog_store_owner_compare_exchange(s,"owner",one,two,cp)==COG_OK);
        cog_store_owner_guard_t *g=NULL;CHECK(cog_store_owner_acquire(s,"owner",two,&g)==COG_OK);CHECK(cog_store_owner_release(g)==COG_OK);
        cog_store_free(s);cleanup(base);if(total!=0U)break;
    }
    CHECK(total>=8U);(void)printf("owner %s: %u syscall boundaries\n",crash?"crash":"EIO",total);
}
static void base_parent_durability(void)
{
    char parent[]="/tmp/cog-store-parent-durability-XXXXXX";CHECK(mkdtemp(parent)!=NULL);
    CHECK(stat(parent,&parent_identity)==0);
    char base[1024],manifest[1100];
    CHECK(snprintf(base,sizeof(base),"%s/newstore",parent)>0);
    CHECK(snprintf(manifest,sizeof(manifest),"%s/created/manifest.bin",base)>0);
    cog_store_t *s=store(base,false);cog_session_t *c=session("created");
    /* The parent descriptor must be synced before manifest publication. EIO
     * after mkdir is known prepublication failure, then an EEXIST retry must
     * fsync the parent again instead of assuming the root became durable. */
    watch_parent=true;fail_parent_sync=true;parent_syncs=0U;watched_publications=0U;
    CHECK(cog_store_save(s,c)==COG_ERROR_IO);
    CHECK(parent_syncs==1U && watched_publications==0U && access(manifest,F_OK)!=0);
    fail_parent_sync=false;parent_syncs=0U;
    CHECK(cog_store_save(s,c)==COG_OK && parent_syncs>=1U && watched_publications==1U);
    watch_parent=false;cog_session_free(c);cog_store_free(s);cleanup(base);
    /* Owner bootstrap has the same directory-root durability precondition. */
    CHECK(snprintf(base,sizeof(base),"%s/newowner",parent)>0);
    CHECK(snprintf(manifest,sizeof(manifest),"%s/created/manifest.bin",base)>0);
    s=store(base,true);cog_store_owner_t owner={1U,789U};
    watch_parent=true;fail_parent_sync=true;parent_syncs=0U;watched_publications=0U;
    CHECK(cog_store_owner_compare_exchange(s,"created",(cog_store_owner_t){0},owner,(cog_store_checkpoint_t){0})==COG_ERROR_IO);
    CHECK(parent_syncs==1U && watched_publications==0U && access(manifest,F_OK)!=0);
    fail_parent_sync=false;parent_syncs=0U;
    CHECK(cog_store_owner_compare_exchange(s,"created",(cog_store_owner_t){0},owner,(cog_store_checkpoint_t){0})==COG_OK);
    CHECK(parent_syncs>=1U && watched_publications==1U);
    watch_parent=false;cog_store_free(s);cleanup(base);CHECK(rmdir(parent)==0);
}
static void stale_temp_checkpoint(void)
{
    char base[]="/tmp/cog-store-stale-temp-XXXXXX";CHECK(mkdtemp(base)!=NULL);
    cog_store_t *s=store(base,false);cog_session_t *c=session("stale");
    CHECK(cog_store_save(s,c)==COG_OK);
    char manifest[1024],temporary[1024];
    CHECK(snprintf(manifest,sizeof(manifest),"%s/stale/manifest.bin",base)>0);
    CHECK(snprintf(temporary,sizeof(temporary),"%s/stale/.manifest.tmp",base)>0);
    /* A stale temporary name can alias the committed manifest. Publication
     * must preserve that inode even when detaching the name fails. */
    CHECK(link(manifest,temporary)==0);
    const cog_message_t m={.role=COG_MESSAGE_ROLE_USER,.content="later",.content_len=5U};
    CHECK(cog_session_append(c,&m,NULL)==COG_OK);fail_temp_unlink=true;
    CHECK(cog_store_save(s,c)==COG_ERROR_IO);
    cog_session_t *out=NULL;cog_store_load_report_t r;
    CHECK(cog_store_checkpoint_load(s,"stale",(cog_store_checkpoint_t){2U},COG_STORE_LOAD_REPLAY,&out,&r)==COG_ERROR_NOT_FOUND);
    CHECK(cog_store_checkpoint_load(s,"stale",(cog_store_checkpoint_t){1U},COG_STORE_LOAD_REPLAY,&out,&r)==COG_OK);
    CHECK(cog_session_is_empty(out));cog_session_free(out);
    fail_tail_truncate=true;
    CHECK(cog_store_save(s,c)==COG_ERROR_IO);
    CHECK(cog_store_save(s,c)==COG_OK);
    CHECK(cog_store_checkpoint_load(s,"stale",(cog_store_checkpoint_t){1U},COG_STORE_LOAD_REPLAY,&out,&r)==COG_OK);
    CHECK(cog_session_is_empty(out));cog_session_free(out);cog_session_free(c);cog_store_free(s);cleanup(base);
}
static void draft_publication(const char *base)
{
    cog_store_t *s=store(base,true);
    cog_store_t *reader=store(base,true);
    cog_session_t *c=session("draft");
    cog_session_t *loaded=NULL;
    cog_store_load_report_t report={0};
    cog_store_owner_t owner={1U,717U};
    cog_store_owner_guard_t *g=NULL;
    cog_store_checkpoint_t checkpoint;
    CHECK(cog_store_stream_drafts(s));
    CHECK(cog_store_owner_compare_exchange(s,"draft",(cog_store_owner_t){0},owner,
        (cog_store_checkpoint_t){0})==COG_OK);
    CHECK(cog_store_history_load(reader,"draft",&loaded,&report)==COG_ERROR_NOT_FOUND);
    CHECK(loaded==NULL && report.checkpoint_generation==0U);
    CHECK(cog_store_owner_acquire(s,"draft",owner,&g)==COG_OK);
    const cog_message_t user={.role=COG_MESSAGE_ROLE_USER,.content="prompt",.content_len=6U};
    CHECK(cog_session_append(c,&user,NULL)==COG_OK && cog_store_save(s,c)==COG_OK);
    CHECK(cog_store_stream_append(g,2U,0U,"bad",3U)==COG_ERROR_INVALID_STATE);
    CHECK(cog_store_stream_append(g,1U,0U,"first",5U)==COG_OK);
    CHECK(cog_store_owner_read(s,"draft",&owner,&checkpoint)==COG_OK && checkpoint.generation==1U);
    CHECK(cog_store_history_load(reader,"draft",&loaded,&report)==COG_OK);
    CHECK(report.checkpoint_generation==1U && report.replay_safe);
    cog_session_snapshot_t history;
    CHECK(cog_session_snapshot_view(loaded,&history)==COG_OK && history.node_count==1U);
    CHECK(strcmp(history.nodes[0].content,"prompt")==0);
    CHECK(cog_store_stream_append(g,1U,0U,"duplicate",9U)==COG_ERROR_INVALID_STATE);

    fail_temp_unlink=true;
    CHECK(cog_store_stream_append(g,1U,5U,"bad tail",8U)==COG_ERROR_IO);
    char text[32];
    size_t length=99U;
    CHECK(cog_store_stream_read(g,1U,text,5U,&length)==COG_ERROR_LIMIT && length==99U);
    CHECK(cog_store_stream_read(g,1U,text,sizeof(text),&length)==COG_OK &&
        length==5U && strcmp(text,"first")==0);
    CHECK(cog_store_save(s,c)==COG_OK);
    CHECK(cog_store_stream_append(g,1U,5U," second",7U)==COG_OK);
    CHECK(cog_store_stream_read(g,1U,text,sizeof(text),&length)==COG_OK &&
        length==12U && strcmp(text,"first second")==0);
    CHECK(cog_store_owner_read(s,"draft",&owner,&checkpoint)==COG_OK && checkpoint.generation==2U);

    const cog_message_t reply={.role=COG_MESSAGE_ROLE_ASSISTANT,.content=text,.content_len=length};
    CHECK(cog_session_append(c,&reply,NULL)==COG_OK && cog_store_save(s,c)==COG_OK);
    CHECK(cog_store_stream_read(g,2U,text,sizeof(text),&length)==COG_ERROR_NOT_FOUND);
    CHECK(cog_session_snapshot_view(loaded,&history)==COG_OK && history.node_count==1U);
    cog_session_free(loaded);
    loaded=NULL;
    CHECK(cog_store_history_load(reader,"draft",&loaded,&report)==COG_OK);
    CHECK(report.checkpoint_generation==3U);
    CHECK(cog_session_snapshot_view(loaded,&history)==COG_OK && history.node_count==2U);
    CHECK(history.nodes[1].parent_id==history.nodes[0].node_id);
    CHECK(strcmp(history.nodes[1].content,"first second")==0);
    CHECK(cog_store_owner_release(g)==COG_OK);
    cog_session_free(loaded);
    cog_store_free(reader);
    cog_session_free(c);cog_store_free(s);
}
static void session_limit_race(void)
{
    char base[]="/tmp/cog-store-limit-race-XXXXXX";CHECK(mkdtemp(base)!=NULL);
    cog_store_config_t cfg={.base_dir=base,.max_sessions=1U,.max_record_bytes=1048576U};
    cog_store_t *first=NULL,*second=NULL;CHECK(cog_store_new(&first,&cfg)==COG_OK && cog_store_new(&second,&cfg)==COG_OK);
    cog_session_t *a=session("first"),*b=session("second");
    int ready[2],release[2];CHECK(pipe(ready)==0 && pipe(release)==0);pid_t pid=fork();CHECK(pid>=0);
    if(pid==0){pause_ready_fd=ready[1];pause_release_fd=release[0];_exit(cog_store_save(first,a)==COG_OK?0:3);}
    CHECK(close(ready[1])==0 && close(release[0])==0);char byte;
    CHECK(read(ready[0],&byte,1U)==1);
    /* First session holds global admission through journal append and
     * manifest durability. A distinct session cannot pass its count check. */
    CHECK(cog_store_save(second,b)==COG_ERROR_AGAIN);
    CHECK(write(release[1],"R",1U)==1);int status;CHECK(waitpid(pid,&status,0)==pid && WIFEXITED(status) && WEXITSTATUS(status)==0);
    CHECK(cog_store_save(second,b)==COG_ERROR_LIMIT);
    CHECK(close(ready[0])==0 && close(release[1])==0);
    char **ids=NULL;size_t count=0U;CHECK(cog_store_list(first,&ids,&count)==COG_OK && count==1U);
    free(ids[0]);free(ids);cog_session_free(a);cog_session_free(b);cog_store_free(first);cog_store_free(second);cleanup(base);
}
static void bounded_allocations(void)
{
    char base[]="/tmp/cog-store-allocation-XXXXXX";CHECK(mkdtemp(base)!=NULL);
    cog_store_config_t cfg={.base_dir=base,.require_owner=true,.max_record_bytes=1048576U};
    size_t count=0U;
    for(size_t at=1U;at<16U;++at){
        allocation_attempts=0U;allocation_failure=at;cog_store_t *s=NULL;
        cog_result_t rc=cog_store_new(&s,&cfg);allocation_failure=0U;
        if(rc==COG_OK){count=allocation_attempts;cog_store_free(s);break;}
        CHECK(rc==COG_ERROR_NOMEM && s==NULL);
    }
    CHECK(count==6U);
    cog_store_t *s=store(base,true);cog_session_t *c=session("bounded");
    cog_store_owner_t owner={1U,123U};cog_store_checkpoint_t cp={0};
    allocation_attempts=0U;reject_allocations=true;
    CHECK(cog_store_owner_compare_exchange(s,"bounded",(cog_store_owner_t){0},owner,cp)==COG_OK);
    CHECK(allocation_attempts==0U);reject_allocations=false;
    cog_store_owner_guard_t *g=NULL;
    reject_allocations=true;CHECK(cog_store_owner_acquire(s,"bounded",owner,&g)==COG_ERROR_NOMEM && g==NULL);reject_allocations=false;
    CHECK(cog_store_owner_acquire(s,"bounded",owner,&g)==COG_OK);
    allocation_attempts=0U;reject_allocations=true;
    CHECK(cog_store_save(s,c)==COG_OK);
    CHECK(cog_store_owner_read(s,"bounded",&owner,&cp)==COG_OK);
    CHECK(cog_store_checkpoint_save(s,c,g,&cp)==COG_OK);
    CHECK(cog_store_owner_guard_borrow(g,"bounded")==COG_OK);CHECK(cog_store_owner_guard_return(g)==COG_OK);
    CHECK(cog_store_owner_release(g)==COG_OK);
    CHECK(cog_store_owner_compare_exchange(s,"bounded",owner,(cog_store_owner_t){2U,456U},cp)==COG_OK);
    CHECK(allocation_attempts==0U);reject_allocations=false;
    cog_session_free(c);cog_store_free(s);cleanup(base);
}
/* Positive control: optimized direct allocator calls must reach wrappers,
 * update the real oracle, and honor its fault injection before use. */
static void allocation_oracle_control(void)
{
    size_t before = allocation_attempts;
    unsigned char *bytes = malloc(8U);
    assert(bytes != NULL && allocation_attempts == before + 1U);
    bytes[0] = 0x5aU;
    before = allocation_attempts;
    unsigned char *grown = realloc(bytes, 16U);
    assert(grown != NULL && allocation_attempts == before + 1U && grown[0] == 0x5aU);
    bytes = grown;
    free(bytes);
    before = allocation_attempts;
    bytes = calloc(8U, 1U);
    assert(bytes != NULL && allocation_attempts == before + 1U);
    assert(bytes[0] == 0U && bytes[7] == 0U);
    free(bytes);
    before = allocation_attempts;
    char *text = strdup("oracle");
    assert(text != NULL && allocation_attempts == before + 1U && strcmp(text, "oracle") == 0);
    free(text);
    before = allocation_attempts;
    bytes = malloc(8U);
    free(bytes);
    assert(allocation_attempts == before + 1U); /* Detect optimized-away allocator pairs. */
    before = allocation_attempts;
    allocation_failure = allocation_attempts + 1U;
    bytes = malloc(8U);
    assert(bytes == NULL && allocation_attempts == before + 1U);
    allocation_failure = 0U;
    allocation_attempts = 0U;
}

static void history_page_rollover(const char *base)
{
    cog_store_t *db = store(base, true);
    cog_store_owner_t owner = {1U, 120U};
    cog_store_checkpoint_t cursor = {0U};
    CHECK(cog_store_owner_compare_exchange(db,"paged",(cog_store_owner_t){0},owner,cursor)==COG_OK);
    cog_store_owner_guard_t *guard = NULL;
    CHECK(cog_store_owner_acquire(db,"paged",owner,&guard)==COG_OK);
    cog_session_t *live = NULL;
    cog_session_config_t cfg = {.id="paged", .max_nodes=12U, .max_payload_bytes=32768U, .max_turn_events=12U,
                                .max_contexts=4U, .max_context_bindings=1U, .max_context_bytes=2048U,
                                .working_directory="/workspace"};
    CHECK(cog_session_new(&live,&cfg)==COG_OK);
    CHECK(cog_session_set_parent(live,"parent")==COG_OK);
    CHECK(cog_store_save(db,live)==COG_OK);
    const char *session_id = cog_session_id(live);
    const char *directory = cog_session_working_directory(live);
    const unsigned char jpeg[] = {0xff,0xd8,0xff,0xe0,0xff,0xd9};
    cog_media_writer_t *writer = NULL;
    char asset_id[COG_STORE_MEDIA_ID_BYTES];
    size_t bytes;
    CHECK(cog_store_media_begin(db,"paged","image/jpeg",sizeof(jpeg),&writer)==COG_OK);
    CHECK(cog_store_media_write(writer,jpeg,sizeof(jpeg))==COG_OK);
    CHECK(cog_store_media_finish(writer,asset_id,&bytes)==COG_OK);
    cog_store_media_abort(writer);
    const cog_message_part_t media[] = {{.kind=COG_PART_IMAGE,.asset_id=asset_id,.mime_type="image/jpeg",.byte_size=sizeof(jpeg)},
                                        {.kind=COG_PART_TEXT,.text="caption",.text_len=7}};
    cog_turn_event_t media_event = {.kind=COG_TURN_USER,.ordinal=999,.parts=media,.part_count=2,.requested_outputs=COG_OUTPUT_AUDIO};
    for (uint64_t n = 1U; n <= 22U; ++n) {
        cog_message_t message = {.role=n%2U ? COG_MESSAGE_ROLE_USER : COG_MESSAGE_ROLE_ASSISTANT,
                                 .content="turn", .content_len=4U};
        cog_session_node_t *node = NULL;
        if (n % 2U) {
            cog_turn_event_t e = {.kind=COG_TURN_USER,.ordinal=n==3U ? 999U : n,.text="turn",.text_bytes=4};
            if (n == 3U) e = media_event;
            if (n == 15U) {
                e.kind = COG_TURN_CHILD_MESSAGE; e.source_id = 7U; e.ordinal = 1U;
            }
            uint64_t sequence; bool added; size_t committed;
            CHECK(cog_store_admit_page_event(db,live,1U,&e,&sequence,&added)==COG_OK && added);
            CHECK(sequence==(n+1U)/2U);
            CHECK(cog_session_commit_ready_turn_events(live,1U,NULL,&committed)==COG_OK && committed==1U);
            node = cog_session_active(live);
        } else CHECK(cog_session_append(live,&message,&node)==COG_OK);
        CHECK(cog_node_data(node)->node_id==n);
        if (n == 10U || n == 16U) {
            cog_session_summary_t summary = {.first_node_id=1U, .last_node_id=n,
                .previous_id=n == 10U ? 0U : 1U, .message_count=n, .text="summary", .text_bytes=7U};
            CHECK(cog_session_summary_add(live,&summary)==COG_OK);
        }
        CHECK(cog_store_save(db,live)==COG_OK);
        if (n == 10U || n == 16U) {
            uint64_t ids[6];
            for (size_t i=0;i<6U;++i) ids[i]=n-7U+i;
            if (n == 10U) {
                CHECK(cog_store_page_history(db,guard,live,ids+1U,5U)==COG_ERROR_INVALID_ARG);
                CHECK(cog_store_page_history(db,guard,live,ids,5U)==COG_ERROR_INVALID_ARG);
                enabled=true; trigger=1U; boundary=0U; crash_fault=false;
                CHECK(cog_store_page_history(db,guard,live,ids,6U)==COG_ERROR_IO);
                enabled=false;
                CHECK(cog_node_data(cog_session_active(live))->node_id==10U);
            }
            CHECK(cog_store_page_history(db,guard,live,ids,6U)==COG_OK);
            CHECK(cog_session_id(live)==session_id && !strcmp(cog_session_parent_id(live),"parent"));
            CHECK(cog_session_working_directory(live)==directory);
        }
    }
    CHECK(cog_store_owner_release(guard)==COG_OK);
    cog_store_free(db); cog_session_free(live);
    db=store(base,true);
    CHECK(cog_store_owner_acquire(db,"paged",owner,&guard)==COG_OK);
    cog_store_load_report_t report;
    CHECK(cog_store_load_ex(db,"paged",COG_STORE_LOAD_REPLAY,&live,&report)==COG_OK);
    CHECK(cog_node_data(cog_session_active(live))->node_id==22U);
    uint64_t high, ordinal, sequence;
    bool added;
    CHECK(cog_session_turn_receipt_limits(live,&high,&ordinal)==COG_OK && high==11U && ordinal==999U);
    cog_turn_event_t replay = media_event;
    CHECK(cog_session_admit_turn_event(live,1U,&replay,&sequence)==COG_ERROR_UNSUPPORTED);
    CHECK(cog_store_admit_page_event(db,live,1U,&replay,&sequence,&added)==COG_OK && !added && sequence==2U);
    replay.requested_outputs = COG_OUTPUT_IMAGE;
    CHECK(cog_store_admit_page_event(db,live,1U,&replay,&sequence,&added)==COG_ERROR_PROTOCOL);
    replay = (cog_turn_event_t){.kind=COG_TURN_USER,.ordinal=21U,.text="turn",.text_bytes=4U};
    CHECK(cog_session_admit_turn_event(live,1U,&replay,&sequence)==COG_OK && sequence==11U);

    const cog_turn_event_t child = {.kind=COG_TURN_CHILD_MESSAGE,.source_id=7U,.ordinal=1U,.text="turn",.text_bytes=4U};
    CHECK(cog_session_admit_turn_event(live,1U,&child,&sequence)==COG_OK && sequence==8U);
    cog_session_t *archived = NULL;
    CHECK(cog_store_previous_page(db,"paged",cursor,&archived,&cursor)==COG_OK);
    CHECK(cog_node_data(cog_session_active(archived))->node_id==16U);
    cog_session_free(archived);
    CHECK(cog_store_previous_page(db,"paged",cursor,&archived,&cursor)==COG_OK);
    CHECK(cog_node_data(cog_session_active(archived))->node_id==10U);
    cog_session_free(archived);
    CHECK(cog_store_previous_page(db,"paged",cursor,&archived,&cursor)==COG_ERROR_NOT_FOUND);
    CHECK(cog_store_restore_fork_page(db,guard,live,4U)==COG_OK);
    cog_session_snapshot_t view;
    CHECK(cog_session_snapshot_view(live,&view)==COG_OK);
    CHECK(view.node_id_high_water==22U && view.turn_fork_node_id==4U);
    CHECK(view.turn_event_count >= 2U && view.turn_events[1].event.part_count==2U);
    CHECK(view.turn_events[1].event.requested_outputs==COG_OUTPUT_AUDIO);
    CHECK(!strcmp(view.turn_events[1].event.parts[0].asset_id,asset_id));
    CHECK(cog_session_turn_receipt_limits(live,&high,&ordinal)==COG_OK && high==11U && ordinal==999U);
    CHECK(cog_store_admit_page_event(db,live,1U,&child,&sequence,&added)==COG_OK && !added && sequence==8U);
    replay.ordinal = 1000U;
    CHECK(cog_store_admit_page_event(db,live,view.turn_branch_id,&replay,&sequence,&added)==COG_OK && added && sequence==12U);
    CHECK(cog_store_save(db,live)==COG_OK);
    CHECK(cog_store_admit_page_event(db,live,view.turn_branch_id,&replay,&sequence,&added)==COG_OK && !added && sequence==12U);
    CHECK(cog_store_owner_release(guard)==COG_OK);
    cog_session_free(live); cog_store_free(db);
}

int main(int argc,char **argv)
{
    if(argc==3)return child_probe(argv[2],strcmp(argv[1],"hold")==0);
    allocation_oracle_control();
    char exe[1024];ssize_t n=readlink("/proc/self/exe",exe,sizeof(exe)-1U);CHECK(n>0);exe[(size_t)n]='\0';
    char base[]="/tmp/cog-store-process-XXXXXX";CHECK(mkdtemp(base)!=NULL);
    history_page_rollover(base);
    job_admission_capacity(base);
    draft_publication(base);
    recover_background_job(base, false);
    recover_background_job(base, true);
    process_crash(exe,base);cleanup(base);bounded_allocations();session_limit_race();stale_temp_checkpoint();base_parent_durability();save_faults(false);save_faults(true);cas_faults(false);cas_faults(true);
    (void)puts("test_store_fencing: ok");return 0;
}
