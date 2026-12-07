#define _XOPEN_SOURCE 700
/** @file proposal_tools.c @brief Inspect the active binding and stage operator-reviewed changes. */
#include "runtime_internal.h"
#include "execution_internal.h"
#include <cog/proposal.h>
#include <cog/workspace.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <limits.h>
#include "runtime_prefix.h"
#include "yyjson.h"

enum { INSPECT, STAGE };
enum { INSPECT_GRANT = 1U << 4, STAGE_GRANT = 1U << 5 };

typedef struct proposal_call {
    cog_runtime_t *runtime;
    cog_proposal_scope_t scope;
    bool stage, started, threaded;
    atomic_bool done;
    pthread_t worker;
    const char *kind, *target, *value;
    cog_tool_output_t result;
    size_t capacity;
    char id[33];
    char storage[];
} proposal_call_t;

uint32_t cli_proposal_grant(const char *name)
{
    if (!strcmp(name,"inspect_effective_settings")) return INSPECT_GRANT;
    if (!strcmp(name,"stage_proposal")) return STAGE_GRANT;
    return 0;
}

bool cli_is_proposal_tool(const cog_tool_t *tool)
{
    return tool == &cog_runtime_proposal_tools.tools[INSPECT] || tool == &cog_runtime_proposal_tools.tools[STAGE];
}

typedef struct review_path {
    char path[PATH_MAX];
    struct stat identity;
} review_path_t;

static bool includes(const char *parent, const char *child)
{
    const size_t n = strlen(parent);
    return !strncmp(parent,child,n) && (n==1U || child[n]=='/' || child[n]=='\0');
}

static bool overlaps(const review_path_t *a, const review_path_t *b)
{
    return includes(a->path,b->path) || includes(b->path,a->path) ||
        (a->identity.st_dev==b->identity.st_dev && a->identity.st_ino==b->identity.st_ino);
}

cog_result_t cli_proposal_check_scope(const cog_proposal_scope_t *scope, const char *workspace_root,
    const char *cwd, const char *store, const char *scratch, const char *project)
{
    if (!scope || !scope->session_id || !*scope->session_id || !scope->workspace ||
        !scope->settings_directory || !workspace_root || !cwd || !store) return COG_ERROR_INVALID_ARG;
    enum { WORKSPACE, ROOT, CWD, SETTINGS, STORE, SCRATCH, PROJECT, COUNT };
    const char *const names[COUNT] = {scope->workspace,workspace_root,cwd,scope->settings_directory,store,scratch,project};
    review_path_t paths[COUNT];
    for (size_t i=0;i<COUNT;++i) {
        if (!names[i]) continue;
        if (names[i][0]!='/' || !realpath(names[i],paths[i].path) ||
            !cog_workspace_policy_path_allowed(paths[i].path) ||
            stat(paths[i].path,&paths[i].identity) || !S_ISDIR(paths[i].identity.st_mode)) return COG_ERROR_DENIED;
    }
    if (!includes(paths[WORKSPACE].path,paths[CWD].path) ||
        !includes(paths[ROOT].path,paths[CWD].path)) return COG_ERROR_DENIED;
    for (size_t i=0;i<COUNT;++i) for (size_t j=i+1;j<COUNT;++j) {
        if (!names[i] || !names[j] || j < SETTINGS || (i==STORE && j==PROJECT)) continue;
        if (overlaps(&paths[i],&paths[j])) return COG_ERROR_DENIED;
    }
    return COG_OK;
}

static cog_result_t inspect(proposal_call_t *call)
{
    cog_runtime_t *r = call->runtime;
    const cog_cli_options_t *options = &r->app->opts;
    cog_instruction_manifest_t m = {0};
    if (r->instructions) {
        cog_result_t rc = cog_instruction_snapshot_view(r->instructions,&m);
        if (rc != COG_OK) return rc;
    }
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return COG_ERROR_NOMEM;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc,root);
    yyjson_mut_val *tools = yyjson_mut_obj_add_obj(doc,root,"tools");
    yyjson_mut_val *roles = yyjson_mut_obj_add_arr(doc,root,"roles");
    yyjson_mut_val *skills = yyjson_mut_obj_add_arr(doc,root,"active_skills");
    const char *provider = r->config.provider.endpoint->name;
    size_t context = options->max_context_bytes;
    uint32_t output = options->max_output_tokens, rounds = options->max_tool_rounds;
    if (r->instructions) {
        if (m.max_context_bytes < context) context = m.max_context_bytes;
        if (m.max_output_tokens < output) output = m.max_output_tokens;
        if (m.max_tool_rounds < rounds) rounds = m.max_tool_rounds;
    }
    bool ok = root && tools && roles && skills &&
        yyjson_mut_obj_add_str(doc,root,"session",cog_session_id(r->app->session)) &&
        yyjson_mut_obj_add_str(doc,root,"model",options->model_id) &&
        yyjson_mut_obj_add_str(doc,root,"provider",provider ? provider : "") &&
        yyjson_mut_obj_add_uint(doc,root,"configuration_generation",r->app->configuration_generation) &&
        yyjson_mut_obj_add_uint(doc,root,"instruction_snapshot",m.snapshot_id) &&
        yyjson_mut_obj_add_uint(doc,root,"max_context_bytes",context) &&
        yyjson_mut_obj_add_uint(doc,root,"max_output_tokens",output) &&
        yyjson_mut_obj_add_uint(doc,root,"max_tool_rounds",rounds) &&
        yyjson_mut_obj_add_bool(doc,root,"parallel_tool_calls",options->parallel_tool_calls);
    if (m.agent_name) ok = ok && yyjson_mut_arr_add_str(doc,roles,m.agent_name);
    for (size_t i=0; ok && i<m.source_count; ++i) {
        const char *id = m.sources[i].root_id;
        static const char prefix[] = "settings-agent.";
        if (m.sources[i].kind == COG_INSTRUCTION_HOST && !strncmp(id,prefix,sizeof(prefix)-1U))
            ok = yyjson_mut_arr_add_str(doc,roles,id+sizeof(prefix)-1U);
    }
    for (size_t i=0; ok && i<m.active_skill_count; ++i)
        ok = yyjson_mut_arr_add_str(doc,skills,m.active_skills[i]);
    for (size_t i=0; ok && i<r->config.tools.binding_count; ++i) {
        const char *name = r->bindings[i].descriptor->name;
        const cog_tool_table_t *table = NULL;
        if (cli_tools_binding(r->app,name,&table,NULL) == COG_OK)
            ok = yyjson_mut_obj_add_str(doc,tools,name,
                cli_tool_policy(r->app,name) == COG_PROMPT_TOOL_ASK ? "ask" : "allow");
    }
    size_t bytes = 0;
    char *json = ok ? yyjson_mut_write(doc,0,&bytes) : NULL;
    cog_result_t rc = !json ? COG_ERROR_NOMEM : bytes > call->capacity ? COG_ERROR_LIMIT : COG_OK;
    if (rc == COG_OK) {
        memcpy(call->storage,json,bytes+1U);
        call->result.output = call->storage;
        call->result.output_len = bytes;
    }
    free(json);
    yyjson_mut_doc_free(doc);
    return rc;
}

static cog_result_t prepare(bool stage, const char *args, size_t bytes,
    const cog_tool_async_config_t *config, void **out)
{
    *out = NULL;
    if (!config || !config->user || !args) return COG_ERROR_NULL_PTR;
    cog_runtime_t *runtime = config->user;
    if (!runtime->config.proposal_scope) return COG_ERROR_DENIED;
    if (bytes >= CLI_ARGUMENT_BYTES || (stage && config->max_output_bytes < 32U)) return COG_ERROR_LIMIT;
    size_t length = stage ? (bytes+1U)*3U : config->max_output_bytes;
    if (length >= SIZE_MAX-sizeof(proposal_call_t)) return COG_ERROR_LIMIT;
    proposal_call_t *call = calloc(1,sizeof(*call)+length+1U);
    if (!call) return COG_ERROR_NOMEM;
    call->runtime = runtime;
    call->scope = *runtime->config.proposal_scope;
    call->stage = stage;
    call->capacity = config->max_output_bytes;
    call->result.output = "";
    atomic_init(&call->done,false);
    if (stage) {
        cog_result_t rc = cli_runtime_json_field(args,bytes,"kind",call->storage,bytes+1U,&call->kind);
        if (rc == COG_OK)
            rc = cli_runtime_json_field(args,bytes,"target",call->storage+bytes+1U,bytes+1U,&call->target);
        if (rc == COG_OK)
            rc = cli_runtime_json_field(args,bytes,"value",call->storage+2U*(bytes+1U),bytes+1U,&call->value);
        if (rc == COG_OK && (!call->kind || !call->target || !call->value)) rc = COG_ERROR_INVALID_ARG;
        if (rc != COG_OK) { free(call); return rc; }
    } else {
        /* No external effects: collect the effective same-turn binding while
         * reserving tool storage. Only the accepted call publishes its result. */
        call->result.status = inspect(call);
    }
    *out = call;
    return COG_OK;
}
static cog_result_t inspect_new(cog_core_t *core,const char *args,size_t bytes,const cog_tool_async_config_t *c,void **out)
{ (void)core; return prepare(false,args,bytes,c,out); }
static cog_result_t stage_new(cog_core_t *core,const char *args,size_t bytes,const cog_tool_async_config_t *c,void **out)
{ (void)core; return prepare(true,args,bytes,c,out); }

static void *stage_worker(void *state)
{
    proposal_call_t *call = state;
    call->result.status = cog_proposal_stage(&call->scope,call->kind,
                                              call->target,call->value,call->id);
    if (call->result.status == COG_OK) {
        call->result.output = call->id;
        call->result.output_len = strlen(call->id);
    }
    call->result.side_effects_possible = call->result.status == COG_OK || call->result.status == COG_ERROR_INDETERMINATE;
    atomic_store(&call->done,true);
    return NULL;
}

static cog_result_t start(void *state,uint64_t now)
{
    (void)now;
    proposal_call_t *call = state;
    if (call->started || atomic_load(&call->done)) return COG_ERROR_INVALID_STATE;
    call->started = true;
    if (call->stage && !pthread_create(&call->worker,NULL,stage_worker,call)) call->threaded = true;
    else {
        if (call->stage) call->result.status = COG_ERROR_IO;
        atomic_store(&call->done,true);
    }
    return COG_OK;
}
static cog_result_t poll_call(void *state,uint64_t now,bool *done,uint64_t *deadline)
{
    *done=atomic_load(&((proposal_call_t *)state)->done);
    *deadline=*done || now > UINT64_MAX-5U ? UINT64_MAX : now+5U;
    return COG_OK;
}
static cog_result_t cancel(void *state,uint64_t now)
{
    (void)now;
    proposal_call_t *call=state;
    /* Once filesystem publication starts, drain and report its exact outcome. */
    if (!call->started) {
        call->result=(cog_tool_output_t){.status=COG_ERROR_ABORTED,.output=""};
        atomic_store(&call->done,true);
    }
    return COG_OK;
}
static cog_result_t result(const void *state,cog_tool_output_t *out)
{
    const proposal_call_t *call=state;
    if (!atomic_load(&call->done)) return COG_ERROR_AGAIN;
    *out=call->result;
    return COG_OK;
}
static cog_result_t destroy(void *state)
{
    proposal_call_t *call=state;
    if (call && call->threaded) {
        if (!atomic_load(&call->done)) return COG_ERROR_INVALID_STATE;
        if (pthread_join(call->worker,NULL)) return COG_ERROR_IO;
    }
    free(call);
    return COG_OK;
}

static const cog_tool_async_vtable_t inspect_ops={inspect_new,start,poll_call,cancel,result,destroy};
static const cog_tool_async_vtable_t stage_ops={stage_new,start,poll_call,cancel,result,destroy};
static const cog_tool_t descriptors[] = {
    {.name="inspect_effective_settings",.description="Inspect the current session model, limits, roles, active skills and effective tool policies.",
     .input_schema="{\"type\":\"object\",\"properties\":{},\"additionalProperties\":false}",.async=&inspect_ops},
    {.name="stage_proposal",.description="Stage one change for controller review. Supply a dotted setting key and value, or a canonical skill/role name and complete Markdown. Returns the proposal ID.",
     .input_schema="{\"type\":\"object\",\"properties\":{\"kind\":{\"type\":\"string\",\"enum\":[\"setting\",\"skill\",\"role\"]},"
        "\"target\":{\"type\":\"string\",\"minLength\":1},\"value\":{\"type\":\"string\"}},"
        "\"required\":[\"kind\",\"target\",\"value\"],\"additionalProperties\":false}",
     .async=&stage_ops,.flags=COG_TOOL_SIDE_EFFECTING}
};
const cog_tool_table_t cog_runtime_proposal_tools={descriptors,sizeof(descriptors)/sizeof(descriptors[0])};
