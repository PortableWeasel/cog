#define _GNU_SOURCE
#include "session_config.h"
#include "host_runtime.h"
#include <cog/instruction_codec.h>
#include "cli_prefix.h"
#include "yyjson.h"
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

static bool id_string(yyjson_val *v, bool empty)
{
    const char *s = yyjson_get_str(v);
    size_t n = yyjson_get_len(v);
    return s && strlen(s) == n && ((!n && empty) || (n && n < 65 && *s >= 'a' && *s <= 'z' &&
        strspn(s, "abcdefghijklmnopqrstuvwxyz0123456789_-") == n));
}

cog_result_t cli_selection_parse(const char *json, size_t bytes, cli_session_selection_t *s, bool complete)
{
    if (bytes >= SESSION_SELECTION_BYTES) return COG_ERROR_LIMIT;
    yyjson_doc *doc = yyjson_read(json, bytes, 0);
    yyjson_val *obj = yyjson_doc_get_root(doc), *key, *val;
    size_t i, max;
    unsigned seen = 0;
    cog_result_t rc = COG_ERROR_INVALID_ARG;
    if (!yyjson_is_obj(obj)) goto done;
    yyjson_obj_foreach(obj, i, max, key, val) {
        const char *field = yyjson_get_str(key);
        if (strlen(field) != yyjson_get_len(key)) goto done;
        const char *fields[] = {"preset", "provider", "model", "prompt", "agents", "revision"};
        size_t idx = 0;
        while (idx < 6 && strcmp(field, fields[idx])) ++idx;
        if (idx == 6 || (!complete && (idx==0 || idx==5)) || (seen & (1U << idx))) goto done;
        seen |= 1U << idx;
        if (idx == 5) {
            if (!yyjson_is_uint(val) || !yyjson_get_uint(val)) goto done;
            s->revision = yyjson_get_uint(val);
        } else if (idx == 4) {
            if (!yyjson_is_arr(val) || yyjson_arr_size(val) > COG_SETTINGS_PROFILE_AGENTS_MAX) goto done;
            size_t j, count;
            yyjson_val *a;
            char *p = s->agents;
            *p++ = '[';
            yyjson_arr_foreach(val, j, count, a) {
                if (!id_string(a, false)) goto done;
                if (j) *p++ = ',';
                *p++ = '"';
                memcpy(p, yyjson_get_str(a), yyjson_get_len(a));
                p += yyjson_get_len(a);
                *p++ = '"';
            }
            *p++ = ']';
            *p = 0;
        } else {
            char *dest[] = {s->preset,s->provider,s->model,s->prompt};
            if (!id_string(val, idx == 3)) goto done;
            strcpy(dest[idx], yyjson_get_str(val));
        }
    }
    if (complete && (seen & 31U) != 31U) goto done;
    rc = COG_OK;
done:
    yyjson_doc_free(doc);
    return rc;
}

cog_result_t cli_selection_json(const cli_session_selection_t *s, char *json, size_t capacity)
{
    int n = snprintf(json,capacity,"{\"revision\":%" PRIu64 ",\"preset\":\"%s\",\"provider\":\"%s\","
        "\"model\":\"%s\",\"prompt\":\"%s\",\"agents\":%s}",s->revision,s->preset,s->provider,
        s->model,s->prompt,s->agents);
    return n < 0 || (size_t)n >= capacity ? COG_ERROR_LIMIT : COG_OK;
}

cog_result_t cli_selection_from_profile(cli_session_selection_t *s, const cog_cli_saved_selection_t *saved)
{
    const cog_settings_profile_t *p = &saved->profile;
    if (!p->schema_version || !saved->keys.model[0]) return COG_ERROR_UNSUPPORTED;
    strcpy(s->preset,p->profile_name);
    strcpy(s->provider,p->provider_name);
    strcpy(s->model,saved->keys.model);
    strcpy(s->prompt,saved->keys.prompt);
    char *at = s->agents;
    *at++ = '[';
    for (size_t i=0; i<p->agent_count; ++i) {
        if (i) *at++ = ',';
        *at++ = '"';
        size_t len = strlen(p->agents[i].name);
        memcpy(at,p->agents[i].name,len);
        at+=len;
        *at++ = '"';
    }
    *at++ = ']';
    *at = 0;
    return COG_OK;
}

cog_result_t cli_selection_load(const cli_session_selection_t *s, cog_cli_options_t *opts, cog_cli_saved_selection_t *saved)
{
    cog_settings_overrides_t overrides = {s->provider,s->model,s->prompt,s->agents};
    return cog_cli_load_overrides(s->preset,NULL,&overrides,opts,saved);
}

int cli_selection_dir(const char *store)
{
    char path[COG_PROJECT_PATH_CAP];
    const char *slash = strrchr(store,'/');
    if (!slash || (size_t)(slash-store) >= sizeof(path)) return -1;
    memcpy(path,store,(size_t)(slash-store));
    path[slash-store] = 0;
    return open(path,O_DIRECTORY|O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
}

static cog_result_t selection_record(int dir, cli_session_selection_t *s)
{
    int fd = openat(dir,"selection.json",O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
    if (fd < 0) return errno == ENOENT ? COG_ERROR_NOT_FOUND : COG_ERROR_IO;
    char json[SESSION_SELECTION_BYTES];
    ssize_t n = read(fd,json,sizeof(json));
    close(fd);
    if (n <= 0) return COG_ERROR_IO;
    return cli_selection_parse(json,(size_t)n,s,true);
}

static cog_result_t write_record(int dir, const char *name, const void *bytes, size_t size)
{
    int fd = openat(dir,"selection.tmp",O_WRONLY|O_CREAT|O_TRUNC|O_NOFOLLOW|O_CLOEXEC,0600);
    if (fd < 0) return COG_ERROR_IO;
    const char *p = bytes;
    size_t done = 0;
    cog_result_t rc = COG_OK;
    while (done < size) {
        ssize_t n = write(fd,p+done,size-done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { rc=COG_ERROR_IO; break; }
        done += (size_t)n;
    }
    if (rc == COG_OK && fsync(fd)<0) rc = COG_ERROR_IO;
    if (close(fd)<0) rc = COG_ERROR_IO;
    if (rc == COG_OK && (renameat(dir,"selection.tmp",dir,name)<0 || fsync(dir)<0)) rc = COG_ERROR_IO;
    if (rc != COG_OK) unlinkat(dir,"selection.tmp",0);
    return rc;
}

cog_result_t cli_selection_save(int dir, const cli_session_selection_t *s)
{
    char data[SESSION_SELECTION_BYTES];
    cog_result_t rc = cli_selection_json(s,data,sizeof(data));
    if (rc == COG_OK) rc = write_record(dir,"selection.json",data,strlen(data));
    if (rc == COG_OK && unlinkat(dir,"selection.intent",0)<0 && errno!=ENOENT) rc=COG_ERROR_IO;
    return rc;
}

/* The session store and settings record have independent atomic writers.
 * Journal the exact proposed manifest first. A restart can identify whether
 * the runtime durably published that binding even if the process died before
 * publishing the convenient JSON projection. */
cog_result_t cli_selection_stage(int dir, const cli_session_selection_t *s,
                                 const cog_instruction_snapshot_t *snapshot, bool deferred)
{
    char json[SESSION_SELECTION_BYTES];
    cog_instruction_manifest_t m;
    size_t n=0;
    cog_result_t rc=cli_selection_json(s,json,sizeof(json));
    if (rc==COG_OK) rc=cog_instruction_snapshot_view(snapshot,&m);
    if (rc==COG_OK) rc=cog_instruction_manifest_encode(&m,NULL,0,&n);
    if (rc!=COG_OK && rc!=COG_ERROR_OVERFLOW) return rc;
    if (!n || n>CLI_HOST_INSTRUCTION_BYTES) return COG_ERROR_LIMIT;
    size_t prefix=strlen(json)+1U;
    char *bytes=malloc(prefix+n);
    if (!bytes) return COG_ERROR_NOMEM;
    memcpy(bytes,json,prefix-1);
    bytes[prefix-1]='\n';
    rc=cog_instruction_manifest_encode(&m,(unsigned char *)bytes+prefix,n,&n);
    if (rc==COG_OK) rc=write_record(dir,deferred ? "selection.resume" : "selection.intent",bytes,prefix+n);
    free(bytes);
    return rc;
}

/* Return the journal entry and whether its exact context was published. For
 * an unconsumed deferred preset, optionally restore the pinned bytes against
 * the current role descriptor ceiling. */
static cog_result_t read_journal(int dir, const char *name, cog_project_t *project, const char *id,
    cli_session_selection_t *entry, bool *published, uint64_t expected,
    const cog_runtime_config_t *config, cog_instruction_snapshot_t **snapshot)
{
    int fd=openat(dir,name,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
    if (fd<0) return errno==ENOENT ? COG_ERROR_NOT_FOUND : COG_ERROR_IO;
    struct stat st;
    FILE *f=fdopen(fd,"rb");
    if (!f) { close(fd); return COG_ERROR_IO; }
    cog_result_t rc=COG_ERROR_INVALID_ARG;
    char *data=NULL;
    *published=false;
    cog_session_t *session=NULL;
    if (fstat(fd,&st)<0 || !S_ISREG(st.st_mode) || st.st_size<=0 ||
        st.st_size>CLI_HOST_INSTRUCTION_BYTES+SESSION_SELECTION_BYTES) goto done;
    size_t bytes=(size_t)st.st_size;
    data=malloc(bytes);
    if (!data) { rc=COG_ERROR_NOMEM; goto done; }
    if (fread(data,1,bytes,f)!=bytes) { rc=COG_ERROR_IO; goto done; }
    const char *sep=memchr(data,'\n',bytes);
    if (!sep) goto done;
    cli_session_selection_t pending={0};
    rc=cli_selection_parse(data,(size_t)(sep-data),&pending,true);
    if (rc==COG_OK && expected && pending.revision!=expected) goto done;
    cog_store_load_report_t report;
    if (rc==COG_OK) rc=cog_project_history_load(project,id,&session,&report);
    cog_session_snapshot_t state;
    if (rc==COG_OK) rc=cog_session_snapshot_view(session,&state);
    if (rc==COG_OK) {
        size_t len=bytes-(size_t)(sep+1-data);
        for (size_t i=0;i<state.context_count;++i) {
            const cog_session_context_t *c=&state.contexts[i];
            if (c->format != COG_INSTRUCTION_CONTEXT_FORMAT ||
                strcmp(c->namespace_id,COG_INSTRUCTION_CONTEXT_NAMESPACE) ||
                c->data_bytes!=len || memcmp(c->data,sep+1,len)) continue;
            for (size_t j=0;j<state.context_binding_count;++j)
                if (state.context_bindings[j].context_id==c->context_id) *published=true;
            break;
        }
        *entry=pending;
        if (!*published && snapshot) rc=cog_instruction_snapshot_decode(snapshot,
            &config->instruction_limits,(const unsigned char *)sep+1,len,COG_INSTRUCTION_EXECUTE,
            config->tools.bindings,config->tools.binding_count);
    }
done:
    cog_session_free(session);
    free(data);
    fclose(f);
    return rc;
}

cog_result_t cli_selection_read(int dir, cog_project_t *project, const char *id, cli_session_selection_t *out)
{
    bool published=false;
    cli_session_selection_t pending={0};
    cog_result_t rc=read_journal(dir,"selection.intent",project,id,&pending,&published,0,NULL,NULL);
    if (rc==COG_OK && published) { *out=pending; return COG_OK; }
    return rc==COG_OK || rc==COG_ERROR_NOT_FOUND ? selection_record(dir,out) : rc;
}

cog_result_t cli_selection_deferred(cog_project_t *project, const char *store, uint64_t revision,
                                    const cog_runtime_config_t *config, cog_instruction_snapshot_t **snapshot)
{
    int dir=cli_selection_dir(store);
    if (dir<0) return COG_ERROR_IO;
    cli_session_selection_t entry={0};
    bool published=false;
    cog_result_t rc=read_journal(dir,"selection.resume",project,config->session_id,&entry,
                                 &published,revision,config,snapshot);
    close(dir);
    return rc==COG_ERROR_NOT_FOUND ? COG_OK : rc;
}

cog_result_t cli_selection_check_guard(void *context)
{
    const cli_selection_guard_t *guard=context;
    int dir=cli_selection_dir(guard->binding->store);
    if (dir<0) return COG_ERROR_IO;
    cli_session_selection_t observed={0};
    cog_result_t rc=cli_selection_read(dir,guard->project,guard->binding->session_id,&observed);
    close(dir);
    if (rc==COG_ERROR_NOT_FOUND) return guard->expected.revision ? COG_ERROR_INVALID_STATE : COG_OK;
    if (rc!=COG_OK) return rc;
    const cli_session_selection_t *expected=&guard->expected;
    if (observed.revision!=expected->revision || strcmp(observed.preset,expected->preset) ||
        strcmp(observed.provider,expected->provider) || strcmp(observed.model,expected->model) ||
        strcmp(observed.prompt,expected->prompt) || strcmp(observed.agents,expected->agents)) return COG_ERROR_INVALID_STATE;
    return COG_OK;
}

static void socket_address(int dir, struct sockaddr_un *addr)
{
    addr->sun_family = AF_UNIX;
    snprintf(addr->sun_path,sizeof(addr->sun_path),"/proc/self/fd/%d/selection.sock",dir);
}

cog_result_t cli_selection_listen(int dir, int *listener)
{
    int fd = socket(AF_UNIX,SOCK_SEQPACKET|SOCK_CLOEXEC|SOCK_NONBLOCK,0);
    if (fd < 0) return COG_ERROR_IO;
    struct sockaddr_un addr = {0};
    socket_address(dir,&addr);
    /* Called only after the runtime acquired the exclusive durable session guard. */
    if ((unlinkat(dir,"selection.sock",0) < 0 && errno != ENOENT) ||
        bind(fd,(struct sockaddr *)&addr,sizeof(addr)) < 0 || listen(fd,8) < 0) {
        close(fd);
        return COG_ERROR_IO;
    }
    *listener = fd;
    return COG_OK;
}

static bool own_peer(int fd)
{
    struct ucred creds;
    socklen_t len = sizeof(creds);
    return getsockopt(fd,SOL_SOCKET,SO_PEERCRED,&creds,&len)==0 && creds.uid==geteuid();
}

void cli_selection_serve(int dir, int listener, int *peer, uint64_t incarnation, cli_session_selection_t *active,
                         cli_selection_apply_fn apply, void *context)
{
    if (*peer < 0) {
        *peer = accept4(listener,NULL,NULL,SOCK_NONBLOCK|SOCK_CLOEXEC);
        if (*peer < 0) return;
        if (!own_peer(*peer)) { close(*peer); *peer = -1; return; }
    }
    char msg[SESSION_SELECTION_BYTES+64];
    ssize_t n = recv(*peer,msg,sizeof(msg)-1,MSG_TRUNC);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
    cog_result_t rc = COG_ERROR_INVALID_ARG;
    if (n > 0 && (size_t)n < sizeof(msg)) {
        msg[n] = 0;
        char *command;
        errno = 0;
        uintmax_t owner = strtoumax(msg,&command,10);
        if (errno || command == msg || *command != '\n') rc = COG_ERROR_INVALID_ARG;
        else if (owner && owner != incarnation) rc = COG_ERROR_INVALID_STATE;
        else if (!strcmp(++command,"get")) rc = COG_OK;
        else {
            char *end;
            errno = 0;
            uintmax_t expected = strtoumax(command,&end,10);
            cli_session_selection_t next = {0};
            if (!errno && end > command && *end == '\n') {
                if (expected != active->revision) rc = COG_ERROR_INVALID_STATE;
                else if (expected == UINT64_MAX) rc = COG_ERROR_LIMIT;
                else rc = cli_selection_parse(end+1,(size_t)n-(size_t)(end+1-msg),&next,true);
                if (rc == COG_OK) {
                    next.revision = expected+1;
                    /* Finalize the previous revision before replacing its intent. */
                    rc = cli_selection_save(dir,active);
                    if (rc == COG_OK) rc = apply(context,&next);
                    if (rc == COG_OK) {
                        *active = next;
                        rc = cli_selection_save(dir,active);
                    }
                }
            }
        }
    }
    if (rc == COG_OK) rc = cli_selection_json(active,msg,sizeof(msg));
    if (rc != COG_OK) snprintf(msg,sizeof(msg),"session-config: %s",cog_cli_result_name(rc));
    (void)send(*peer,msg,strlen(msg),MSG_NOSIGNAL);
    close(*peer);
    *peer = -1;
}

static cog_result_t admit(void *unused, cog_project_path_kind_t kind, const char *path)
{
    (void)unused; (void)kind; (void)path;
    return COG_OK;
}

int cog_cli_session_config(int argc, char **argv)
{
    const char *path=NULL,*id=NULL,*set=NULL,*revision=NULL,*incarnation=NULL;
    for (int i=0; i<argc; ++i) {
        const char **dest = !strcmp(argv[i],"--project") ? &path : !strcmp(argv[i],"--session") ? &id :
            !strcmp(argv[i],"--incarnation") ? &incarnation : !strcmp(argv[i],"--set") ? &set : !strcmp(argv[i],"--if-revision") ? &revision : NULL;
        if (!dest || *dest || ++i==argc) goto usage;
        *dest=argv[i];
    }
    if (!id || !*id || (set==NULL)!=(revision==NULL) || (path && *path != '/') ||
        (incarnation && (!*incarnation || *incarnation=='0' || strlen(incarnation)>20 || strspn(incarnation,"0123456789")!=strlen(incarnation))) ||
        (revision && (!*revision || strlen(revision)>20 || strspn(revision,"0123456789")!=strlen(revision)))) goto usage;
    cog_project_t *project = NULL;
    cog_project_session_t binding;
    cog_result_t rc = cog_project_open(&project,path,false,NULL,admit,NULL);
    if (rc == COG_OK) rc = cog_project_session_prepare(project,id,NULL,true,&binding);
    int dir = -1, fd = -1;
    char msg[SESSION_SELECTION_BYTES+64];
    if (rc == COG_OK && (dir=cli_selection_dir(binding.store))<0) rc = COG_ERROR_IO;
    if (rc == COG_OK && (fd=socket(AF_UNIX,SOCK_SEQPACKET|SOCK_CLOEXEC,0))<0) rc = COG_ERROR_IO;
    if (rc == COG_OK) {
        struct sockaddr_un addr = {0};
        socket_address(dir,&addr);
        struct timeval timeout = {5,0};
        (void)setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof(timeout));
        if (connect(fd,(struct sockaddr *)&addr,sizeof(addr))<0) {
            if (set || incarnation || (errno != ECONNREFUSED && errno != ENOENT)) rc=COG_ERROR_NOT_FOUND;
            else {
                cli_session_selection_t saved = {0};
                rc = cli_selection_read(dir,project,id,&saved);
                if (rc==COG_OK) rc = cli_selection_json(&saved,msg,sizeof(msg));
            }
        } else if (!own_peer(fd)) rc = COG_ERROR_DENIED;
        else {
            int n = set ? snprintf(msg,sizeof(msg),"%s\n%s\n%s",incarnation ? incarnation : "0",revision,set) :
                snprintf(msg,sizeof(msg),"%s\nget",incarnation ? incarnation : "0");
            if (n<0 || (size_t)n>=sizeof(msg)) rc = COG_ERROR_LIMIT;
            else if (send(fd,msg,(size_t)n,MSG_NOSIGNAL)!=n) rc = COG_ERROR_IO;
            else {
                ssize_t got=recv(fd,msg,sizeof(msg)-1,MSG_TRUNC);
                if (got <= 0 || (size_t)got>=sizeof(msg)) rc = COG_ERROR_IO;
                else {
                    msg[got]=0;
                    if (*msg!='{') { fprintf(stderr,"%s\n",msg); rc=COG_ERROR_ABORTED; }
                }
            }
        }
    }
    if (fd>=0) close(fd);
    if (dir>=0) close(dir);
    cog_project_close(project);
    if (rc == COG_OK) return puts(msg)==EOF ? 1 : 0;
    if (rc != COG_ERROR_ABORTED) fprintf(stderr,"session-config: %s\n",cog_cli_result_name(rc));
    return 1;
usage:
    fputs("Usage: cog session-config [--project ABS] --session ID [--incarnation N] [--if-revision N --set JSON]\n",stderr);
    return 2;
}
