/** @file test_session_store.c @brief Public journal and legacy migration contracts. */
#define _POSIX_C_SOURCE 200809L
#include <cog/session_store.h>
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { (void)fprintf(stderr,"%s:%d: %s\n",__FILE__,__LINE__,#c); exit(1); } } while (0)
static void remove_tree(const char *path)
{
    DIR *d = opendir(path);
    if (d != NULL) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (strcmp(de->d_name,".") == 0 || strcmp(de->d_name,"..") == 0) continue;
            char p[1024]; CHECK(snprintf(p,sizeof(p),"%s/%s",path,de->d_name) > 0);
            struct stat st; CHECK(lstat(p,&st) == 0);
            if (S_ISDIR(st.st_mode)) remove_tree(p); else CHECK(unlink(p) == 0);
        }
        CHECK(closedir(d) == 0); CHECK(rmdir(path) == 0);
    }
}
static void write_text(const char *path, const char *text)
{
    FILE *f = fopen(path,"wb"); CHECK(f != NULL);
    size_t n = strlen(text); CHECK(fwrite(text,1U,n,f) == n); CHECK(fclose(f) == 0);
}
static cog_session_t *new_session(const char *id)
{
    cog_session_t *s = NULL;
    CHECK(cog_session_new(&s,&(cog_session_config_t){.id=id,.max_nodes=32U,.max_payload_bytes=65536U}) == COG_OK);
    return s;
}
static cog_session_node_t *add(cog_session_t *s, const char *text)
{
    cog_session_node_t *n = NULL;
    cog_message_t m = {.role=COG_MESSAGE_ROLE_USER,.content=text,.content_len=strlen(text)};
    CHECK(cog_session_append(s,&m,&n) == COG_OK); return n;
}
static void basics(const char *base)
{
    cog_store_t *st = NULL;
    cog_store_config_t c = {.base_dir=base,.auto_save=true};
    CHECK(cog_store_new(NULL,&c) == COG_ERROR_NULL_PTR);
    CHECK(cog_store_new(&st,&c) == COG_OK);
    CHECK(cog_store_auto_save(st)); CHECK(!cog_store_requires_owner(st));
    CHECK(!cog_store_exists(st,"bad/id"));
    cog_session_t *s = new_session("z"), *loaded = NULL;
    CHECK(cog_store_save(st,NULL) == COG_ERROR_NULL_PTR);
    CHECK(cog_store_save(st,s) == COG_OK);
    CHECK(cog_store_load(st,"z",&loaded) == COG_OK); CHECK(cog_session_is_empty(loaded));
    cog_session_free(loaded);
    cog_session_node_t *first = add(s,"hello"), *second;
    CHECK(cog_store_append(st,s,first) == COG_OK);
    CHECK(cog_session_reset(s) == COG_ERROR_INVALID_STATE);
    CHECK(cog_session_discard_node(s,first) == COG_ERROR_INVALID_STATE);
    CHECK(cog_store_append(st,s,first) == COG_ERROR_INVALID_STATE);
    second = add(s,"second"); CHECK(cog_store_append(st,s,second) == COG_OK);
    cog_store_load_report_t report = {0};
    CHECK(cog_store_load_ex(st,"z",COG_STORE_LOAD_REPLAY,&loaded,&report) == COG_OK);
    CHECK(report.source_version == 2U && report.checkpoint_generation == 3U && report.replay_safe);
    cog_session_snapshot_t v;
    CHECK(cog_session_snapshot_view(loaded,&v) == COG_OK);
    CHECK(v.node_count == 2U && v.node_id_high_water == 2U && strcmp(v.nodes[0].content,"hello") == 0);
    CHECK(cog_store_save(st,loaded) == COG_OK);
    cog_session_free(loaded); loaded = NULL;
    cog_session_t *replacement = new_session("z");
    CHECK(cog_store_save(st,replacement) == COG_ERROR_INVALID_STATE); cog_session_free(replacement);
    cog_session_t *foreign = new_session("foreign");
    CHECK(cog_store_append(st,s,add(foreign,"bad")) == COG_ERROR_INVALID_STATE); cog_session_free(foreign);
    CHECK(cog_store_delete(st,"z") == COG_ERROR_UNSUPPORTED);
    cog_session_t *a = new_session("a"); CHECK(cog_store_save(st,a) == COG_OK); cog_session_free(a);
    char **ids = NULL; size_t count = 0U;
    CHECK(cog_store_list(st,&ids,&count) == COG_OK && count == 2U);
    CHECK(strcmp(ids[0],"a") == 0 && strcmp(ids[1],"z") == 0);
    for (size_t i=0U;i<count;++i) free(ids[i]);
    free(ids);
    ids = NULL;
    CHECK(cog_store_history_list(st, 1U, &ids, &count) == COG_ERROR_LIMIT);
    CHECK(ids == NULL && count == 0U);
    CHECK(cog_store_history_list(st, 2U, &ids, &count) == COG_OK && count == 2U);
    CHECK(strcmp(ids[0], "a") == 0 && strcmp(ids[1], "z") == 0);
    for (size_t i = 0U; i < count; ++i) free(ids[i]);
    free(ids);
    const uint64_t previous_generation = report.checkpoint_generation;
    CHECK(cog_store_history_load(st, "absent", &loaded, &report) == COG_ERROR_NOT_FOUND);
    CHECK(loaded == NULL && report.checkpoint_generation == previous_generation);
    CHECK(cog_store_load(st,"absent",&loaded) == COG_ERROR_NOT_FOUND && loaded == NULL);
    const char *const bad[] = {"", ".", "..", "a/b", "a\\b", "bad\001", ".cog-domain.lock"};
    for (size_t i=0U;i<sizeof(bad)/sizeof(bad[0]);++i) {
        CHECK(cog_store_load(st,bad[i],&loaded) == COG_ERROR_INVALID_ARG);
        CHECK(cog_store_delete(st,bad[i]) == COG_ERROR_INVALID_ARG);
    }
    char long_id[130]; memset(long_id,'x',sizeof(long_id)-1U); long_id[sizeof(long_id)-1U]='\0';
    CHECK(cog_store_load(st,long_id,&loaded) == COG_ERROR_OVERFLOW);
    CHECK(cog_store_load_ex(st,"z",(cog_store_load_mode_t)3,&loaded,&report) == COG_ERROR_INVALID_ARG);
    cog_store_free(st); cog_session_free(s);
}
static void limits(const char *base)
{
    cog_store_t *st = NULL;
    cog_store_config_t c = {.base_dir=base,.max_sessions=1U,.max_record_bytes=8192U};
    CHECK(cog_store_new(&st,&c) == COG_OK);
    cog_session_t *s = new_session("one"), *t = new_session("two");
    CHECK(cog_store_save(st,s) == COG_OK); CHECK(cog_store_save(st,t) == COG_ERROR_LIMIT);
    CHECK(cog_store_exists(st,"one") && !cog_store_exists(st,"two"));
    cog_store_free(st); c.max_record_bytes=80U; CHECK(cog_store_new(&st,&c) == COG_OK);
    CHECK(cog_store_save(st,s) == COG_ERROR_LIMIT); cog_store_free(st);
    c.compress=true; CHECK(cog_store_new(&st,&c) == COG_ERROR_UNSUPPORTED && st == NULL);
    c.compress=false; c.backend=&cog_store_null_backend;
    CHECK(cog_store_new(&st,&c) == COG_OK);
    CHECK(cog_store_save(st,s) == COG_ERROR_UNSUPPORTED);
    CHECK(cog_store_append(st,s,add(s,"text")) == COG_ERROR_UNSUPPORTED);
    cog_session_t *out=NULL; CHECK(cog_store_load(st,"one",&out) == COG_ERROR_NOT_FOUND && out == NULL);
    cog_store_free(st); c.require_owner=true;
    CHECK(cog_store_new(&st,&c) == COG_ERROR_UNSUPPORTED && st == NULL);
    cog_session_free(s); cog_session_free(t);
}
static void journal_growth(const char *base)
{
    const size_t budget = 65536U;
    cog_store_t *store = NULL;
    cog_session_t *s = NULL, *loaded = NULL;
    CHECK(cog_store_new(&store, &(cog_store_config_t){.base_dir=base,.max_record_bytes=budget}) == COG_OK);
    CHECK(cog_session_new(&s, &(cog_session_config_t){.id="journal",.max_nodes=80U,
        .max_payload_bytes=budget}) == COG_OK);
    cog_session_node_t *root = add(s,"root");
    cog_session_node_t *left = add(s,"left");
    const cog_message_t right = {.role=COG_MESSAGE_ROLE_USER,.content="right",.content_len=5U};
    CHECK(cog_session_add_message(s,root,&right,NULL) == COG_OK);
    CHECK(cog_store_save(store,s) == COG_OK);

    char path[1024];
    CHECK(snprintf(path,sizeof(path),"%s/journal/transactions.bin",base) > 0);
    struct stat first, current;
    CHECK(stat(path,&first) == 0);
    char text[256];
    memset(text,'x',sizeof(text)-1U); text[sizeof(text)-1U]='\0';
    const cog_message_t message = {.role=COG_MESSAGE_ROLE_USER,.content=text,.content_len=sizeof(text)-1U};
    cog_session_node_t *new_node = NULL;
    CHECK(cog_session_add_message(s,left,&message,&new_node) == COG_OK);
    CHECK(cog_store_append(store,s,new_node) == COG_OK);
    CHECK(stat(path,&current) == 0);
    const off_t record_size = current.st_size-first.st_size;
    CHECK(record_size > 0 && record_size < 1024);
    for (off_t i=2; i<=64; ++i) {
        CHECK(cog_store_append(store,s,add(s,text)) == COG_OK);
        CHECK(stat(path,&current) == 0 && current.st_size == first.st_size+i*record_size);
    }
    for (size_t i=0U; i<256U; ++i) CHECK(cog_store_save(store,s) == COG_OK);
    CHECK(stat(path,&current) == 0 && current.st_ino == first.st_ino &&
        current.st_size > (off_t)budget);
    cog_store_free(store);
    CHECK(cog_store_new(&store, &(cog_store_config_t){.base_dir=base,.max_record_bytes=budget}) == COG_OK);
    cog_store_load_report_t report;
    CHECK(cog_store_checkpoint_load(store,"journal",(cog_store_checkpoint_t){1U},
        COG_STORE_LOAD_REPLAY,&loaded,&report) == COG_OK);
    cog_session_snapshot_t view;
    CHECK(cog_session_snapshot_view(loaded,&view) == COG_OK && view.node_count == 3U &&
        strcmp(view.nodes[2].content,"right") == 0);
    cog_session_free(loaded);
    CHECK(cog_store_load_ex(store,"journal",COG_STORE_LOAD_REPLAY,&loaded,&report) == COG_OK);
    CHECK(report.checkpoint_generation == 321U);
    CHECK(cog_session_snapshot_view(loaded,&view) == COG_OK && view.node_count == 67U &&
        view.nodes[2].parent_id == cog_node_data(left)->node_id &&
        strcmp(view.nodes[66].content,"right") == 0);
    cog_session_free(loaded); cog_session_free(s); cog_store_free(store);
}
static void structured(const char *base)
{
    cog_store_t *st=NULL; CHECK(cog_store_new(&st,&(cog_store_config_t){.base_dir=base}) == COG_OK);
    cog_session_t *s=new_session("structured"),*out=NULL;
    unsigned char bytes[]={0U,255U,42U};
    cog_message_opaque_t opaque={.namespace_id="example",.format="v1",.data=bytes,.size=sizeof(bytes)};
    cog_message_t message={.role=COG_MESSAGE_ROLE_ASSISTANT,.content="answer",.content_len=6U,
        .opaque=&opaque,.opaque_count=1U,.usage={.tokens_known=true,.input_tokens=4U,.output_tokens=2U,
        .reasoning_tokens_known=true,.reasoning_tokens=1U,.cost_known=true,.cost=0.125,.currency="USD"}};
    CHECK(cog_session_append(s,&message,NULL) == COG_OK);
    CHECK(cog_store_save(st,s) == COG_OK && cog_store_load(st,"structured",&out) == COG_OK);
    cog_session_snapshot_t v; CHECK(cog_session_snapshot_view(out,&v) == COG_OK);
    const cog_message_t *m=v.nodes[0].message;
    CHECK(m!=NULL && m->opaque_count==1U && m->opaque[0].size==sizeof(bytes));
    CHECK(memcmp(m->opaque[0].data,bytes,sizeof(bytes))==0 && m->usage.cost_known && m->usage.cost==0.125);
    cog_session_free(s); cog_session_free(out); cog_store_free(st);
}
static void legacy(const char *base)
{
    char dir[1024],meta[1100],nodes[1100],manifest[1100];
    CHECK(snprintf(dir,sizeof(dir),"%s/legacy",base)>0); CHECK(mkdir(dir,0700)==0);
    CHECK(snprintf(meta,sizeof(meta),"%s/meta.json",dir)>0); CHECK(snprintf(nodes,sizeof(nodes),"%s/nodes.jsonl",dir)>0);
    CHECK(snprintf(manifest,sizeof(manifest),"%s/manifest.bin",dir)>0);
    write_text(meta,"{\"version\":1,\"id\":\"bGVnYWN5\",\"parent_id\":null,\"max_nodes\":8,\"node_count\":0,\"next_node_id\":1,\"active_node_id\":0}");
    write_text(nodes,"");
    cog_store_t *st=NULL; CHECK(cog_store_new(&st,&(cog_store_config_t){.base_dir=base})==COG_OK);
    cog_session_t *s=NULL; cog_store_load_report_t r={0};
    CHECK(cog_store_load_ex(st,"legacy",COG_STORE_LOAD_REPLAY,&s,&r)==COG_OK);
    CHECK(r.source_version==1U && r.migrated_in_memory && access(manifest,F_OK)!=0);
    CHECK(cog_store_append(st,s,add(s,"explicit migration"))==COG_ERROR_UNSUPPORTED);
    CHECK(cog_store_save(st,s)==COG_OK); CHECK(access(manifest,F_OK)==0);
    CHECK(access(meta,F_OK)==0 && access(nodes,F_OK)==0);
    cog_session_free(s); cog_store_free(st);
    /* A distinct unowned legacy identity remains deletable. */
    CHECK(snprintf(dir,sizeof(dir),"%s/deletable",base)>0); CHECK(mkdir(dir,0700)==0);
    CHECK(snprintf(meta,sizeof(meta),"%s/meta.json",dir)>0); write_text(meta,"legacy");
    CHECK(cog_store_new(&st,&(cog_store_config_t){.base_dir=base})==COG_OK);
    CHECK(cog_store_delete(st,"deletable")==COG_OK); CHECK(cog_store_delete(st,"deletable")==COG_ERROR_NOT_FOUND);
    cog_store_free(st);
}
/* Public custom callback contexts are exact, including a stateless NULL context. */
typedef struct custom { const cog_session_t *source; unsigned calls; } custom_t;
static cog_result_t custom_save(void *ctx,const cog_session_t *s)
{ custom_t *c=ctx; CHECK(c!=NULL && c->source==s); ++c->calls; return COG_OK; }
static cog_result_t custom_load(void *ctx,const char *id,cog_session_t **out)
{
    custom_t *c=ctx; CHECK(c!=NULL && strcmp(id,cog_session_id(c->source))==0); ++c->calls;
    cog_session_snapshot_t v; CHECK(cog_session_snapshot_view(c->source,&v)==COG_OK);
    return cog_session_restore(out,NULL,&v);
}
static cog_result_t custom_load_ex(void *ctx,const char *id,cog_store_load_mode_t mode,cog_session_t **out,cog_store_load_report_t *r)
{ CHECK(mode==COG_STORE_LOAD_REPLAY); cog_result_t rc=custom_load(ctx,id,out); if(rc==COG_OK)*r=(cog_store_load_report_t){.source_version=2U,.replay_safe=true}; return rc; }
static cog_result_t custom_append(void *ctx,const cog_session_t *s,const cog_session_node_t *n)
{ CHECK(n!=NULL); return custom_save(ctx,s); }
static cog_result_t custom_delete(void *ctx,const char *id)
{ custom_t *c=ctx; CHECK(c!=NULL && id!=NULL); ++c->calls; return COG_ERROR_UNSUPPORTED; }
static cog_result_t custom_list(void *ctx,char ***ids,size_t *n)
{ custom_t *c=ctx; CHECK(c!=NULL); ++c->calls; *ids=NULL; *n=0U; return COG_OK; }
static bool custom_exists(void *ctx,const char *id)
{ custom_t *c=ctx; CHECK(c!=NULL && id!=NULL); ++c->calls; return true; }
static const cog_store_vtable_t custom_vtable={.name="custom",.save=custom_save,.load=custom_load,.append=custom_append,
    .delete_=custom_delete,.list=custom_list,.exists=custom_exists,.load_ex=custom_load_ex};
/* Saving must protect a live slot beyond an earlier discarded draft hole. */
static void sparse_committed(const char *base, bool custom)
{
    cog_session_t *s=new_session(custom ? "sparse-custom" : "sparse-file");
    cog_store_t *st=NULL;custom_t context={.source=s};
    cog_store_config_t cfg={.base_dir=base,.backend=custom ? &custom_vtable : NULL,.backend_context=&context};
    CHECK(cog_store_new(&st,&cfg)==COG_OK);
    cog_session_node_t *root=add(s,"root"),*first=add(s,"discarded");
    CHECK(cog_session_fork(s,root,NULL)==COG_OK);
    const cog_message_t m={.role=COG_MESSAGE_ROLE_USER,.content="retained",.content_len=8U};
    cog_session_node_t *second=NULL;CHECK(cog_session_add_message(s,root,&m,&second)==COG_OK);
    CHECK(cog_session_discard_node(s,first)==COG_OK);
    CHECK(cog_store_save(st,s)==COG_OK);
    CHECK(cog_session_discard_node(s,second)==COG_ERROR_INVALID_STATE);
    CHECK(cog_session_reset(s)==COG_ERROR_INVALID_STATE);
    cog_session_snapshot_t v;CHECK(cog_session_snapshot_view(s,&v)==COG_OK && v.node_count==2U);
    CHECK(strcmp(v.nodes[1].content,"retained")==0);
    cog_store_free(st);cog_session_free(s);
}
static void custom_backend(void)
{
    cog_session_t *s=new_session("custom"),*out=NULL; custom_t c={.source=s}; cog_store_t *st=NULL;
    CHECK(cog_store_new(&st,&(cog_store_config_t){.backend=&custom_vtable,.backend_context=&c})==COG_OK);
    CHECK(cog_store_save(st,s)==COG_OK); CHECK(cog_store_append(st,s,add(s,"message"))==COG_OK);
    CHECK(cog_store_load(st,"custom",&out)==COG_OK && out!=NULL); CHECK(cog_store_exists(st,"custom"));
    CHECK(cog_store_delete(st,"custom")==COG_ERROR_UNSUPPORTED);
    char **ids=NULL;size_t n=0U;CHECK(cog_store_list(st,&ids,&n)==COG_OK && ids==NULL && n==0U);
    CHECK(cog_store_history_list(st, 1U, &ids, &n) == COG_ERROR_UNSUPPORTED);
    CHECK(ids == NULL && n == 0U);
    CHECK(c.calls==6U); CHECK(cog_session_reset(s)==COG_ERROR_INVALID_STATE);
    CHECK(cog_session_discard_node(s,cog_session_active(s))==COG_ERROR_INVALID_STATE); cog_store_free(st); cog_session_free(s); cog_session_free(out);
    cog_store_vtable_t bad=custom_vtable;bad.load_ex=NULL;
    CHECK(cog_store_new(&st,&(cog_store_config_t){.backend=&bad})==COG_ERROR_UNSUPPORTED && st==NULL);
    bad.save=NULL; CHECK(cog_store_new(&st,&(cog_store_config_t){.backend=&bad})==COG_ERROR_INVALID_ARG && st==NULL);
}
static void working_directory_roundtrip(const char *base)
{
    cog_store_t *store = NULL;
    cog_session_t *live = NULL, *loaded = NULL;
    cog_store_config_t sc = {.base_dir = base};
    char selected[] = "/workspace/alpha";
    cog_session_config_t config = {.id = "directory", .working_directory = selected};
    CHECK(cog_store_new(&store, &sc) == COG_OK);
    CHECK(cog_session_new(&live, &config) == COG_OK);
    selected[1] = 'X';
    CHECK(cog_store_save(store, live) == COG_OK);
    cog_session_node_t *root = add(live, "one");
    CHECK(cog_store_save(store, live) == COG_OK);
    add(live, "two");
    CHECK(cog_session_fork(live, root, NULL) == COG_OK);
    cog_message_t fork_input = {.role = COG_MESSAGE_ROLE_USER, .content = "three", .content_len = 5U};
    CHECK(cog_session_add_message(live, root, &fork_input, NULL) == COG_OK);
    CHECK(cog_store_save(store, live) == COG_OK);
    cog_session_free(live);
    cog_store_load_report_t report;
    CHECK(cog_store_load_ex(store, "directory", COG_STORE_LOAD_REPLAY, &loaded, &report) == COG_OK);
    cog_session_snapshot_t snapshot;
    CHECK(cog_session_snapshot_view(loaded, &snapshot) == COG_OK);
    CHECK(report.source_version == COG_STORE_FORMAT_V5 && snapshot.node_count == 3U);
    CHECK(snapshot.working_directory != NULL && strcmp(snapshot.working_directory, "/workspace/alpha") == 0);
    CHECK(cog_session_restore(&live, &config, &snapshot) == COG_ERROR_INVALID_ARG);
    config.working_directory = "/workspace/../elsewhere";
    CHECK(cog_session_new(&live, &config) == COG_ERROR_INVALID_ARG);
    cog_session_free(loaded);
    cog_store_free(store);
}

static void turn_inbox_roundtrip(const char *base)
{
    cog_store_t *store = NULL;
    cog_session_t *session = NULL;
    const cog_session_config_t config = {.id = "inbox", .max_turn_events = 3U};
    CHECK(cog_store_new(&store, &(cog_store_config_t){.base_dir = base}) == COG_OK);
    CHECK(cog_session_new(&session, &config) == COG_OK);
    add(session, "original");
    CHECK(cog_store_save(store, session) == COG_OK);
    char content[] = "child first";
    cog_turn_event_t event = {.kind=COG_TURN_CHILD_MESSAGE, .source_id=7U, .ordinal=1U, .text=content, .text_bytes=sizeof(content) - 1U};
    uint64_t sequence = 0;
    CHECK(cog_session_reserve_child_result(session, 0, 9, 4) == COG_OK);
    CHECK(cog_session_reserve_child_result(session, 0, 9, 4) == COG_OK);
    CHECK(cog_session_reserve_child_result(session, 0, 9, 5) == COG_ERROR_PROTOCOL);
    cog_turn_event_t oversized = {.kind=COG_TURN_CHILD_RESULT, .source_id=9, .ordinal=1, .text="large", .text_bytes=5};
    CHECK(cog_session_admit_turn_event(session, 0, &oversized, &sequence) == COG_ERROR_LIMIT);
    CHECK(cog_session_admit_turn_event(session, 0, &event, &sequence) == COG_OK && sequence == 1);
    CHECK(cog_store_save(store, session) == COG_OK);
    content[0] = 'X';
    CHECK(cog_session_admit_turn_event(session, 0, &event, &sequence) == COG_ERROR_PROTOCOL);
    CHECK(cog_session_admit_turn_event(session, 9, &event, &sequence) == COG_OK && sequence == 2);
    cog_turn_event_t job = {.kind=COG_TURN_JOB_RESULT, .source_id=2U, .ordinal=1U, .text="done", .text_bytes=4U};
    CHECK(cog_session_admit_turn_event(session, 0, &job, &sequence) == COG_ERROR_AGAIN);
    cog_session_release_child_result(session, 0, 9);
    CHECK(cog_session_admit_turn_event(session, 0, &job, &sequence) == COG_OK && sequence == 3);
    CHECK(cog_store_save(store, session) == COG_OK);
    cog_session_free(session);
    cog_store_load_report_t report;
    CHECK(cog_store_load_ex(store, "inbox", COG_STORE_LOAD_REPLAY, &session, &report) == COG_OK);
    cog_session_snapshot_t snapshot;
    CHECK(cog_session_snapshot_view(session, &snapshot) == COG_OK);
    CHECK(report.source_version == COG_STORE_FORMAT_V6 && snapshot.turn_event_count == 3U);
    CHECK(snapshot.node_count == 1 && snapshot.working_directory == NULL);
    CHECK(strcmp(snapshot.turn_events[0].event.text, "child first") == 0);
    CHECK(cog_session_admit_turn_event(session, 9, &event, &sequence) == COG_OK && sequence == 2);
    size_t committed = 0;
    CHECK(cog_session_commit_ready_turn_events(session, 0, NULL, &committed) == COG_OK && committed == 2);
    CHECK(cog_store_save(store, session) == COG_OK);
    cog_session_free(session);
    CHECK(cog_store_load_ex(store, "inbox", COG_STORE_LOAD_REPLAY, &session, &report) == COG_OK);
    CHECK(cog_session_snapshot_view(session, &snapshot) == COG_OK && snapshot.node_count == 3);
    CHECK(snapshot.turn_events[0].node_id == snapshot.nodes[1].node_id);
    CHECK(snapshot.turn_events[1].node_id == 0);
    CHECK(snapshot.turn_events[2].node_id == snapshot.nodes[2].node_id);
    CHECK(strcmp(snapshot.nodes[2].message->name, "job-0000000000000002") == 0);
    CHECK(cog_session_commit_ready_turn_events(session, 0, NULL, &committed) == COG_OK && committed == 0);
    CHECK(snapshot.turn_request_node_id == snapshot.nodes[2].node_id && !snapshot.turn_request_started);
    CHECK(report.source_version == COG_STORE_FORMAT_V7);
    CHECK(cog_session_start_turn_request(session) == COG_OK);
    CHECK(cog_store_save(store, session) == COG_OK);
    cog_session_free(session);
    CHECK(cog_store_load_ex(store, "inbox", COG_STORE_LOAD_INSPECT, &session, &report) == COG_OK);
    CHECK(cog_session_snapshot_view(session, &snapshot) == COG_OK && snapshot.turn_request_started);
    cog_message_t reply = {.role = COG_MESSAGE_ROLE_ASSISTANT, .content = "answer", .content_len = 6};
    CHECK(cog_session_append(session, &reply, NULL) == COG_OK);
    CHECK(cog_store_save(store, session) == COG_OK);
    cog_session_node_t *fork = NULL;
    CHECK(cog_session_fork(session, cog_session_root(session), &fork) == COG_OK);
    CHECK(cog_session_commit_ready_turn_events(session, 9, fork, &committed) == COG_OK && committed == 1);
    CHECK(cog_store_save(store, session) == COG_OK);
    job.source_id++;
    CHECK(cog_session_admit_turn_event(session, 0, &job, &sequence) == COG_ERROR_AGAIN && sequence == 2);
    cog_session_free(session);
    cog_store_free(store);
}

static void retained_tool_output(const char *base)
{
    const char raw[] = {'a', 0, 'b'};
    cog_store_t *store = NULL;
    CHECK(cog_store_new(&store, &(cog_store_config_t){.base_dir=base}) == COG_OK);
    cog_session_t *session = new_session("artifacts");
    CHECK(cog_store_save(store, session) == COG_OK);
    CHECK(cog_store_tool_output_save(store, "artifacts", 1U, 0U, raw, sizeof(raw)) == COG_OK);
    CHECK(cog_store_tool_output_save(store, "artifacts", 1U, 0U, raw, sizeof(raw)) == COG_OK);
    CHECK(cog_store_tool_output_save(store, "artifacts", 1U, 0U, "abc", 3U) == COG_ERROR_INVALID_STATE);
    char page[3];
    size_t written, total;
    CHECK(cog_store_tool_output_read(store, "artifacts", 1U, 0U, 1U, page, 2U, &written, &total) == COG_OK);
    CHECK(written == 2U && total == 3U && !memcmp(page, raw+1, 2U));
    CHECK(cog_store_tool_output_read(store, "artifacts", 1U, 0U, 4U, page, 2U, &written, &total) == COG_ERROR_INVALID_ARG);
    CHECK(cog_store_tool_output_read(store, "artifacts", 1U, 0U, 3U, NULL, 0U, &written, &total) == COG_OK);
    CHECK(!written && total == 3U);
    /* Three full sparse fixtures plus one almost-full fill the session's byte
       quota exactly, counting the existing three-byte result. */
    char path[1024];
    for (unsigned i = 0; i < 4U; ++i) {
        CHECK(snprintf(path, sizeof(path), "%s/artifacts/tool-output.2.%u", base, i) > 0);
        int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
        CHECK(fd >= 0 && ftruncate(fd, (off_t)(COG_STORE_TOOL_OUTPUT_BYTES - (i == 0 ? 3U : 0U))) == 0);
        CHECK(close(fd) == 0);
    }
    CHECK(cog_store_tool_output_save(store, "artifacts", 3U, 0U, raw, 3U) == COG_ERROR_LIMIT);
    CHECK(cog_store_tool_output_read(store, "artifacts", 3U, 0U, 0U, page, 2U, &written, &total) == COG_ERROR_NOT_FOUND);
    CHECK(cog_store_tool_output_read(store, "artifacts", 1U, 0U, 0U, page, 3U, &written, &total) == COG_OK);
    CHECK(written == 3U && !memcmp(page, raw, 3U));
    CHECK(snprintf(path, sizeof(path), "%s/artifacts/tool-output.1.0", base) > 0);
    CHECK(unlink(path) == 0);
    CHECK(cog_store_tool_output_read(store, "artifacts", 1U, 0U, 0U, page, 3U, &written, &total) == COG_ERROR_NOT_FOUND);
    CHECK(symlink("/etc/passwd", path) == 0);
    CHECK(cog_store_tool_output_read(store, "artifacts", 1U, 0U, 0U, page, 3U, &written, &total) != COG_OK);
    CHECK(unlink(path) == 0);
    cog_session_free(session);
    cog_store_free(store);
}

static void media_roundtrip(const char *base, bool transient)
{
    cog_store_t *store = NULL;
    cog_store_config_t cfg = {.base_dir=base, .max_record_bytes=65536U,
        .backend=transient ? &cog_store_null_backend : &cog_store_file_backend};
    CHECK(cog_store_new(&store, &cfg) == COG_OK);
    cog_session_t *session = new_session("media");
    if (!transient) CHECK(cog_store_save(store, session) == COG_OK);

    unsigned char audio[33000];
    memcpy(audio, "RIFF", 4U);
    unsigned payload = sizeof(audio) - 8U;
    for (unsigned i=0; i<4U; ++i) audio[4U+i] = (unsigned char)(payload >> (8U*i));
    memcpy(audio + 8U, "WAVE", 4U);
    for (size_t i=12U; i<sizeof(audio); ++i) audio[i] = (unsigned char)i;
    cog_media_writer_t *w = NULL;
    CHECK(cog_store_media_begin(store, "media", "text/html", 128, &w) == COG_ERROR_UNSUPPORTED);
    CHECK(cog_store_media_begin(store, "media", "audio/wav", 0, &w) == COG_ERROR_INVALID_ARG);
    CHECK(cog_store_media_begin(store, "media", "audio/wav", COG_STORE_MEDIA_MAX_BYTES+1U, &w) == COG_ERROR_LIMIT);
    CHECK(cog_store_media_begin(store, "media", "audio/wav", sizeof(audio), &w) == COG_OK);
    CHECK(cog_store_media_write(w, audio, sizeof(audio)+1U) == COG_ERROR_LIMIT);
    CHECK(cog_store_media_write(w, audio, 5U) == COG_OK);
    CHECK(cog_store_media_write(w, audio+5U, sizeof(audio)-5U) == COG_OK);
    size_t total=0, n=0;
    char id[COG_STORE_MEDIA_ID_BYTES], again[COG_STORE_MEDIA_ID_BYTES];
    CHECK(cog_store_media_finish(w, id, &total) == COG_OK && total == sizeof(audio));
    CHECK(strlen(id) == 32U && strspn(id, "0123456789abcdef") == 32U);
    CHECK(cog_store_media_write(w, audio, 1U) == COG_ERROR_INVALID_STATE);
    CHECK(cog_store_media_finish(w, again, &total) == COG_OK && !strcmp(id, again));
    cog_store_media_abort(w);

    if (!transient) {
        cog_store_free(store);
        CHECK(cog_store_new(&store, &cfg) == COG_OK);
    }
    const char *mime = NULL;
    CHECK(cog_store_media_info(store, "media", id, &mime, &total) == COG_OK);
    CHECK(!strcmp(mime, "audio/wav") && total == sizeof(audio));
    unsigned char slice[64];
    CHECK(cog_store_media_read(store, "other", id, 0, slice, 1, &n, &total) == COG_ERROR_NOT_FOUND);
    CHECK(cog_store_media_read(store, "media", "../manifest.bin", 0, slice, 1, &n, &total) == COG_ERROR_INVALID_ARG);
    CHECK(cog_store_media_read(store, "media", id, 16380U, slice, sizeof(slice), &n, &total) == COG_OK);
    CHECK(n == sizeof(slice) && total == sizeof(audio) && !memcmp(slice, audio+16380U, n));
    CHECK(cog_store_media_read(store, "media", id, sizeof(audio)-5U, slice, sizeof(slice), &n, &total) == COG_OK);
    CHECK(n == 5U && !memcmp(slice, audio+sizeof(audio)-5U, n));
    CHECK(cog_store_media_read(store, "media", id, sizeof(audio), NULL, 0, &n, &total) == COG_OK && !n);
    CHECK(cog_store_media_read(store, "media", id, sizeof(audio)+1U, NULL, 0, &n, &total) == COG_ERROR_INVALID_ARG);
    CHECK(cog_store_media_begin(store, "media", "image/png", sizeof(audio), &w) == COG_OK);
    CHECK(cog_store_media_write(w, audio, sizeof(audio)) == COG_OK);
    CHECK(cog_store_media_finish(w, again, &total) == COG_ERROR_PROTOCOL);
    cog_store_media_abort(w);
    if (!transient) {
        char path[1024];
        CHECK(snprintf(path, sizeof(path), "%s/media/media.%s", base, id) > 0);
        cog_message_part_t part = {.kind=COG_PART_AUDIO, .mime_type="audio/wav",
            .asset_id=id, .byte_size=sizeof(audio)};
        cog_message_t message = {.role=COG_MESSAGE_ROLE_USER, .parts=&part, .part_count=1};
        CHECK(cog_session_append(session, &message, NULL) == COG_OK);
        CHECK(cog_store_save(store, session) == COG_OK);
        int fd=open(path, O_WRONLY);
        CHECK(fd >= 0 && pwrite(fd, "!", 1U, 64) == 1 && close(fd) == 0);
        n=99U; total=100U;
        CHECK(cog_store_media_read(store, "media", id, 0, slice, 1, &n, &total) == COG_ERROR_PROTOCOL);
        CHECK(n == 99U && total == 100U);
        CHECK(unlink(path) == 0 && symlink("/dev/null", path) == 0);
        CHECK(cog_store_media_info(store, "media", id, &mime, &total) == COG_ERROR_IO);
        CHECK(unlink(path) == 0);
        CHECK(cog_store_save(store, session) == COG_ERROR_NOT_FOUND);

    }
    cog_store_free(store);
    if (transient) {
        CHECK(cog_store_new(&store, &cfg) == COG_OK);
        CHECK(cog_store_media_info(store, "media", id, &mime, &total) == COG_ERROR_NOT_FOUND);
        cog_store_free(store);
    }
    cog_session_free(session);
}
static void media_recovery(const char *base)
{
    cog_store_t *s = NULL;
    cog_store_config_t cfg = {.base_dir=base, .max_record_bytes=65536};
    CHECK(cog_store_new(&s, &cfg) == COG_OK);
    cog_media_writer_t *stage[4] = {0};
    CHECK(cog_store_media_begin(s, "missing-session", "image/png", 10U, &stage[0]) == COG_ERROR_NOT_FOUND);
    cog_session_t *session = new_session("reserve");
    CHECK(cog_store_save(s, session) == COG_OK);

    pid_t child=fork();
    CHECK(child >= 0);
    if (child == 0) {
        for (size_t i=0; i<3U; ++i)
            if (cog_store_media_begin(s, "reserve", "image/png", COG_STORE_MEDIA_MAX_BYTES, &stage[i]) != COG_OK)
                _exit(2);
        _exit(0); /* crash with private stages consuming most of the session quota */
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    for (size_t i=0; i<3U; ++i)
        CHECK(cog_store_media_begin(s, "reserve", "image/png", COG_STORE_MEDIA_MAX_BYTES, &stage[i]) == COG_OK);
    CHECK(cog_store_media_begin(s, "reserve", "image/png", COG_STORE_MEDIA_MAX_BYTES, &stage[3]) == COG_ERROR_LIMIT);
    for (size_t i=0; i<3U; ++i) cog_store_media_abort(stage[i]);

    cog_store_free(s); cfg.require_owner = true;
    CHECK(cog_store_new(&s, &cfg) == COG_OK);
    cog_store_owner_t owner={0}; cog_store_checkpoint_t cp={0};
    CHECK(cog_store_owner_read(s, "reserve", &owner, &cp) == COG_OK);
    cog_store_owner_t active={.epoch=1,.instance_id=71};
    CHECK(cog_store_owner_compare_exchange(s,"reserve",owner,active,cp)==COG_OK);
    cog_media_writer_t *w = NULL;
    CHECK(cog_store_media_begin(s,"reserve","image/jpeg",64U,&w)==COG_ERROR_DENIED);
    cog_store_owner_guard_t *g=NULL;
    CHECK(cog_store_owner_acquire(s,"reserve",active,&g)==COG_OK);
    CHECK(cog_store_media_begin(s,"reserve","image/jpeg",64U,&w)==COG_OK);
    const unsigned char jpg[]={0xff,0xd8,0xff,0xd9};
    CHECK(cog_store_media_write(w,jpg,sizeof(jpg))==COG_OK);
    CHECK(cog_store_owner_release(g)==COG_OK);
    char id[COG_STORE_MEDIA_ID_BYTES]; size_t total;
    CHECK(cog_store_media_finish(w,id,&total)==COG_ERROR_DENIED);
    cog_store_media_abort(w);
    cog_store_free(s); cog_session_free(session);
}

int main(void)
{
    char a[]="/tmp/cog-store-v2-XXXXXX",b[]="/tmp/cog-store-limit-XXXXXX",c[]="/tmp/cog-store-structured-XXXXXX";
    CHECK(mkdtemp(a)!=NULL && mkdtemp(b)!=NULL && mkdtemp(c)!=NULL);
    basics(a);limits(b);structured(c);legacy(a);journal_growth(c);
    working_directory_roundtrip(a);turn_inbox_roundtrip(a);custom_backend();sparse_committed(a,false);sparse_committed(a,true);
    retained_tool_output(b);
    media_roundtrip(a, false); media_roundtrip(a, true); media_recovery(a);
    remove_tree(a);remove_tree(b);remove_tree(c);(void)puts("test_session_store: ok");return 0;
}
