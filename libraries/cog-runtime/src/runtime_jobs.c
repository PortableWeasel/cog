/** @file runtime_jobs.c @brief Owner-thread background execution and status queries. */
#include "composition_internal.h"
#include "job_control.h"
#include "runtime_internal.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

cog_result_t cli_runtime_job_primary_new(cog_cli_app_t **out,
    cog_cli_execution_admission_t *admission)
{
    if (admission == NULL) return COG_ERROR_NULL_PTR;
    cog_cli_configuration_t *resolved = admission->configuration;
    admission->configuration = NULL;
    if (out) *out = NULL;
    const cog_cli_options_t *options = cog_cli_configuration_options(resolved);
    cog_result_t rc = COG_ERROR_NULL_PTR;
    if (!options || !out) goto fail;
    size_t context = options->max_context_bytes;
    if (context > (SIZE_MAX - 2097152U) / 32U) { rc = COG_ERROR_LIMIT; goto fail; }
    if (!options->background_job_timeout_ms || !options->workspace_root ||
        options->backend != COG_CLI_BACKEND_REAL || options->store_mode != COG_CLI_STORE_DURABLE) {
        rc = COG_ERROR_INVALID_ARG; goto fail;
    }
    const cog_provider_limits_t provider_limits = {
        .request_bytes = context * 4U, .parser_bytes = context * 16U,
        .writer_bytes = context * 8U, .max_json_depth = 64U, .max_frame_bytes = context,
        .retained_delta_bytes = context + 65536U, .retained_delta_count = 16U,
        .max_text_bytes = context, .max_tool_calls = CLI_CALLS, .max_tool_id_bytes = CLI_ID_BYTES,
        .max_tool_name_bytes = CLI_ID_BYTES, .max_tool_arguments_bytes = CLI_ARGUMENT_BYTES,
        .max_opaque_bytes = context};
    rc = cog_cli_configuration_bind(resolved, &cog_openrouter_provider_vtable, NULL, NULL, &provider_limits);
    if (rc != COG_OK) goto fail;
    cog_prompt_tool_binding_t tools[7];
    if (cog_workspace_tools.count > 4U || cog_runtime_delegation_tools.count == 0U) {
        rc = COG_ERROR_LIMIT; goto fail;
    }
    const cog_prompt_tool_policy_t policy = options->tool_policy == COG_CLI_TOOL_POLICY_ALLOW ?
        COG_PROMPT_TOOL_ALLOW : options->tool_policy == COG_CLI_TOOL_POLICY_ASK ?
        COG_PROMPT_TOOL_ASK : COG_PROMPT_TOOL_DENY;
    size_t tool_count = 0U;
    for (size_t i = 0U; i < cog_workspace_tools.count; ++i)
        tools[tool_count++] = (cog_prompt_tool_binding_t){&cog_workspace_tools.tools[i], policy};
    tools[tool_count++] = (cog_prompt_tool_binding_t){&cog_runtime_delegation_tools.tools[0], policy};
    tools[tool_count++] = (cog_prompt_tool_binding_t){&cog_workspace_start_background_tool, policy};
    tools[tool_count++] = (cog_prompt_tool_binding_t){&cog_runtime_background_status_tool, policy};
    const cog_runtime_scope_binding_t scope = {&cog_workspace_start_background_tool, "cwd", "", false};
    bool fresh = admission->kind == COG_CLI_EXECUTION_ROOT && options->session_action == COG_CLI_SESSION_NEW;
    const cog_runtime_config_t config = {
        .mode = fresh ? COG_RUNTIME_NEW : COG_RUNTIME_RESUME,
        .session_id = admission->session_id ? admission->session_id :
            fresh ? options->session_id : options->source_session_id,
        .previous_processes_fenced = options->previous_processes_fenced,
        .session = {.max_payload_bytes = context * 4U, .working_directory = options->working_directory,
            .max_tool_jobs = options->max_tool_jobs, .max_tool_job_output_bytes = options->max_tool_job_output_bytes},
        .store = {.base_dir = options->store_dir, .require_owner = true,
            .max_record_bytes = context * 32U + 2097152U},
        .limits = {.max_input_bytes = context, .max_queued_inputs = CLI_INPUTS,
            .max_view_bytes = context * 16U, .max_context_bytes = context,
            .max_tool_output_bytes = options->max_tool_output_bytes, .max_instruction_bytes = 1024U,
            .max_events = 64U, .max_dispatch_per_step = 1U,
            .max_output_tokens = options->max_output_tokens, .max_tool_rounds = options->max_tool_rounds,
            .max_turn_ms = options->max_turn_ms, .max_tool_ms = options->max_tool_ms,
            .max_retries = options->max_retries, .max_retry_elapsed_ms = options->max_retry_elapsed_ms},
        .provider = {.endpoint = cog_cli_configuration_endpoint(resolved), .model_id = options->model_id},
        .tools = {.table = &cog_workspace_tools, .bindings = tools, .binding_count = tool_count},
        .scopes = &scope, .scope_count = 1U,
        .background_job_timeout_ms = options->background_job_timeout_ms
    };
    cog_cli_execution_admission_t authorized = *admission;
    authorized.configuration = resolved;
    cog_runtime_t *runtime = NULL;
    rc = cli_runtime_new_admitted(&runtime, &config, &authorized);
    if (rc == COG_OK) *out = runtime->app;
    return rc;
fail:
    cog_cli_configuration_free(resolved);
    return rc;
}

typedef struct status_query {
    cog_runtime_t *runtime;
    cog_tool_job_id_t id;
    size_t capacity;
    cog_tool_output_t result;
    bool done;
    char text[];
} status_query_t;

static cog_result_t status_new(cog_core_t *core, const char *arguments, size_t bytes,
    const cog_tool_async_config_t *config, void **out)
{
    (void)core;
    *out = NULL;
    char storage[64];
    const char *token;
    cog_result_t rc = cli_runtime_json_field(arguments, bytes, "job_id", storage, sizeof(storage), &token);
    cog_tool_job_id_t id;
    if (rc != COG_OK || token == NULL || cli_job_token_parse(token, &id) != COG_OK || config->user == NULL)
        return COG_ERROR_INVALID_ARG;
    if (config->max_output_bytes >= SIZE_MAX-sizeof(status_query_t)) return COG_ERROR_LIMIT;
    status_query_t *q = calloc(1U, sizeof(*q)+config->max_output_bytes+1U);
    if (q == NULL) return COG_ERROR_NOMEM;
    q->id = id;
    q->runtime = config->user;
    q->capacity = config->max_output_bytes+1U;
    *out = q;
    return COG_OK;
}

cog_result_t cli_job_status_json(const cog_tool_job_record_t *job,
    char *text, size_t capacity, size_t *bytes)
{
    if (job == NULL || text == NULL || bytes == NULL) return COG_ERROR_NULL_PTR;
    if (job->id == 0U) return COG_ERROR_INVALID_ARG;
    const cog_tool_output_t *o = job->outcome;
    const char *state = job->state == COG_TOOL_JOB_ACKNOWLEDGED ? "unknown_outcome" :
        o == NULL ? "running" : o->status == COG_OK ? "completed" :
        o->status == COG_ERROR_ABORTED ? "cancelled" : "failed";
    int n = snprintf(text,capacity,"{\"job_id\":\"job-%016" PRIx64 "\",\"state\":\"%s\"",job->id,state);
    if (n < 0 || (size_t)n >= capacity) return COG_ERROR_LIMIT;
    size_t used=(size_t)n;
    if (o != NULL) {
        if (o->exit_status_known) {
            n=snprintf(text+used,capacity-used,",\"exit_status\":%d",o->exit_status);
            if (n<0 || (size_t)n>=capacity-used) return COG_ERROR_LIMIT;
            used+=(size_t)n;
        }
        n=snprintf(text+used,capacity-used,",\"status\":%d,\"truncated\":%s,\"side_effects_possible\":%s,\"text\":\"",
            (int)o->status,o->truncated?"true":"false",o->side_effects_possible?"true":"false");
        if (n<0 || (size_t)n>=capacity-used) return COG_ERROR_LIMIT;
        used+=(size_t)n;
        for (size_t i=0U;i<o->output_len;i++) {
            unsigned char c=(unsigned char)o->output[i];
            if (capacity-used<7U) return COG_ERROR_LIMIT;
            if (c<32U || c==127U) { (void)snprintf(text+used,7U,"\\u%04x",(unsigned)c); used+=6U; }
            else {
                if (c=='"' || c=='\\') text[used++]='\\';
                text[used++]=(char)c;
            }
        }
        if (capacity-used<2U) return COG_ERROR_LIMIT;
        text[used++]='"';
    }
    if (capacity-used<2U) return COG_ERROR_LIMIT;
    text[used++]='}';
    text[used]='\0';
    *bytes=used;
    return COG_OK;
}

static cog_result_t status_start(void *handle, uint64_t now)
{
    (void)now;
    status_query_t *q=handle;
    cog_tool_job_record_t record;
    q->result.status=cog_runtime_job(q->runtime,q->id,&record);
    if (q->result.status==COG_OK)
        q->result.status=cli_job_status_json(&record,q->text,q->capacity,&q->result.output_len);
    q->result.output=q->result.status==COG_OK?q->text:"";
    q->done=true;
    return COG_OK;
}
static cog_result_t status_poll(void *handle,uint64_t now,bool *done,uint64_t *deadline)
{
    (void)now;
    *done=((status_query_t *)handle)->done;
    *deadline=UINT64_MAX;
    return COG_OK;
}
static cog_result_t status_result(const void *handle,cog_tool_output_t *out)
{
    const status_query_t *q=handle;
    if (!q->done) return COG_ERROR_AGAIN;
    *out=q->result;
    return COG_OK;
}
static cog_result_t status_cancel(void *handle,uint64_t now)
{
    (void)now;
    status_query_t *q=handle;
    if (!q->done) { q->result.status=COG_ERROR_ABORTED; q->result.output=""; q->done=true; }
    return COG_OK;
}
static cog_result_t status_free(void *handle) { free(handle); return COG_OK; }
static const cog_tool_async_vtable_t status_ops={
    status_new,status_start,status_poll,status_cancel,status_result,status_free
};
const cog_tool_t cog_runtime_background_status_tool={
    .name="background_status", .description="Read the current state and terminal output of a background job.",
    .input_schema="{\"type\":\"object\",\"properties\":{\"job_id\":{\"type\":\"string\",\"minLength\":20,\"maxLength\":20}},\"required\":[\"job_id\"],\"additionalProperties\":false}",
    .async=&status_ops
};
const cog_tool_table_t *cli_runtime_job_table(const cog_tool_t *tool)
{
    static const cog_tool_table_t start={&cog_workspace_start_background_tool,1U};
    static const cog_tool_table_t status={&cog_runtime_background_status_tool,1U};
    if(tool==start.tools)return &start;
    if(tool==status.tools)return &status;
    return NULL;
}
cog_result_t cog_runtime_job(const cog_runtime_t *r,cog_tool_job_id_t id,cog_tool_job_record_t *record)
{
    if(r==NULL || record==NULL)return COG_ERROR_NULL_PTR;
    if(id==0U)return COG_ERROR_INVALID_ARG;
    if(r->offline || !r->begun || r->foreground_done)return COG_ERROR_INVALID_STATE;
    if(r->job_save_failed || r->app->recovery)return COG_ERROR_INDETERMINATE;
    const cog_tool_table_t *table=NULL;
    if(cli_tools_binding(r->app,"background_status",&table,NULL)!=COG_OK ||
        table!=cli_runtime_job_table(&cog_runtime_background_status_tool))return COG_ERROR_NOT_FOUND;
    cog_tool_job_record_t job;
    cog_result_t rc=cog_session_tool_job(r->app->session,id,&job);
    if(rc!=COG_OK)return rc;
    cog_session_snapshot_t snapshot;
    rc=cog_session_snapshot_view(r->app->session,&snapshot);
    if(rc!=COG_OK)return rc;
    const cog_session_node_t *leaf = r->app->fork_parent ? r->app->fork_parent : cog_session_active(r->app->session);
    const uint64_t binding = r->app->fork_parent ?
        cog_node_data(r->app->fork_parent)->context_binding_id : snapshot.selected_context_binding_id;
    for(const cog_session_node_t *node=leaf;node!=NULL;node=cog_node_parent(node)){
        const cog_node_data_t *data=cog_node_data(node);
        if(data->node_id==job.receipt_node_id && data->context_binding_id==binding){
            *record=job;
            return COG_OK;
        }
    }
    return COG_ERROR_NOT_FOUND;
}
cog_result_t cog_runtime_job_cancel(cog_runtime_t *r,cog_tool_job_id_t id)
{
    cog_tool_job_record_t job;
    cog_result_t rc=cog_runtime_job(r,id,&job);
    if(rc!=COG_OK || r->background_execution==NULL || r->background_id!=id)return rc;
    uint64_t now;
    rc=cog_cli_clock(&now);
    return rc==COG_OK?cog_toolkit_execution_cancel(r->background_execution,now):rc;
}

static cog_result_t job_app_check(const cog_cli_app_t *app, cog_tool_job_id_t id)
{
    if (app == NULL) return COG_ERROR_NULL_PTR;
    if (id == 0U) return COG_ERROR_INVALID_ARG;
    if (cog_cli_metadata(app) || app->shutdown) return COG_ERROR_INVALID_STATE;
    if (app->runtime_owner == NULL || app->runtime_config.background_job_timeout_ms == 0U)
        return COG_ERROR_UNSUPPORTED;
    return COG_OK;
}

cog_result_t cog_cli_app_job(const cog_cli_app_t *app, cog_tool_job_id_t id,
    cog_tool_job_record_t *job)
{
    if (job == NULL) return COG_ERROR_NULL_PTR;
    cog_result_t rc = job_app_check(app, id);
    return rc == COG_OK ? cog_runtime_job(app->runtime_owner, id, job) : rc;
}

cog_result_t cog_cli_app_job_cancel(cog_cli_app_t *app, cog_tool_job_id_t id)
{
    cog_result_t rc = job_app_check(app, id);
    return rc == COG_OK ? cog_runtime_job_cancel(app->runtime_owner, id) : rc;
}

/* RECOVER can change a job while its previous view is still borrowed.
 * Reserve space once, including the largest future reconciliation for each job. */
cog_result_t cli_runtime_job_view_reserve(cog_runtime_t *r)
{
    cog_session_snapshot_t state;
    cog_result_t rc=cog_session_snapshot_view(r->app->session,&state);
    if(rc!=COG_OK || state.tool_job_count==0U)return rc;
    size_t bytes=0U;
    for(size_t i=0U;i<state.tool_job_count;i++){
        const cog_tool_job_record_t *job=&state.tool_jobs[i];
        size_t output=job->outcome==NULL?0U:job->outcome->output_len;
        if(job->state==COG_TOOL_JOB_INDETERMINATE && output<r->config.session.max_tool_job_output_bytes)
            output=r->config.session.max_tool_job_output_bytes;
        size_t call_len=strlen(job->call_id);
        if(call_len>SIZE_MAX-bytes-1U)return COG_ERROR_LIMIT;
        bytes+=call_len+1U;
        if(bytes>SIZE_MAX-4097U || output>SIZE_MAX-bytes-4097U)return COG_ERROR_LIMIT;
        bytes+=output+4097U;
    }
    r->offline_jobs=calloc(state.tool_job_count,sizeof(*r->offline_jobs));
    r->offline_outcomes=calloc(state.tool_job_count,sizeof(*r->offline_outcomes));
    r->offline_job_bytes=malloc(bytes);
    if(r->offline_jobs==NULL || r->offline_outcomes==NULL || r->offline_job_bytes==NULL)
        return COG_ERROR_NOMEM;
    r->offline_job_capacity=bytes;
    return COG_OK;
}
static cog_result_t copy_job_text(cog_runtime_t *r,const char *source,size_t length,
    size_t *used,const char **target)
{
    if(length>=r->offline_job_capacity-*used)return COG_ERROR_LIMIT;
    char *destination=r->offline_job_bytes+*used;
    memcpy(destination,source,length);
    destination[length]='\0';
    *target=destination;
    *used+=length+1U;
    return COG_OK;
}
cog_result_t cli_runtime_job_view_copy(cog_runtime_t *r)
{
    cog_session_snapshot_t state;
    cog_result_t rc=cog_session_snapshot_view(r->app->session,&state);
    if(rc!=COG_OK)return rc;
    size_t used=0U;
    for(size_t i=0U;i<state.tool_job_count;i++){
        cog_tool_job_record_t *job=&r->offline_jobs[i];
        *job=state.tool_jobs[i];
        rc=copy_job_text(r,job->call_id,strlen(job->call_id),&used,&job->call_id);
        if(rc==COG_OK && job->evidence!=NULL)
            rc=copy_job_text(r,job->evidence,job->evidence_bytes,&used,&job->evidence);
        if(rc==COG_OK && job->outcome!=NULL){
            cog_tool_output_t *out=&r->offline_outcomes[i];
            *out=*job->outcome;
            rc=copy_job_text(r,out->output,out->output_len,&used,&out->output);
            job->outcome=out;
        }
        if(rc!=COG_OK)return rc;
    }
    r->view.offline_jobs=r->offline_jobs;
    r->view.offline_job_count=state.tool_job_count;
    return COG_OK;
}

cog_result_t cog_runtime_job_reconcile(cog_runtime_t *r,cog_tool_job_id_t id,
    const cog_tool_output_t *outcome,const char *evidence,size_t bytes)
{
    if(r==NULL || evidence==NULL)return COG_ERROR_NULL_PTR;
    if(r->config.mode!=COG_RUNTIME_RECOVER || !r->config.previous_processes_fenced ||
       r->app->guard==NULL || r->app->recovery_write_failed)return COG_ERROR_INVALID_STATE;

    cog_result_t rc=cog_session_tool_job_reconcile(r->app->session,id,outcome,evidence,bytes);
    if(rc!=COG_OK)return rc;
    rc=cog_cli_save(r->app);
    if(rc==COG_OK)r->app->display_sequence++;
    else r->app->recovery_write_failed=true;
    return rc;
}
cog_result_t cli_runtime_job_service(cog_runtime_t *r,uint64_t *deadline)
{
    *deadline=UINT64_MAX;
    cog_toolkit_execution_t *execution=r->background_execution;
    if(execution==NULL)return COG_OK;
    uint64_t now;
    cog_result_t rc=cog_cli_clock(&now);
    if(rc!=COG_OK)return rc;
    if(r->shutdown || r->app->shutdown || r->primary!=COG_OK || r->app->recovery){
        rc=cog_toolkit_execution_cancel(execution,now);
        if(rc!=COG_OK)return rc;
    }
    bool done=false;
    rc=cog_toolkit_execution_poll(execution,now,&done,deadline);
    if(rc!=COG_OK || !done)return rc;
    cog_toolkit_result_t result={0};
    size_t required=0U;
    rc=cog_toolkit_execution_result(execution,&result,r->background_output,
        r->config.session.max_tool_job_output_bytes+1U,&required);
    if(rc==COG_OK && !r->job_save_failed && !r->app->recovery){
        cog_tool_output_t out={.status=result.status,.output=r->background_output,.output_len=result.output_len,
            .truncated=result.truncated,.side_effects_possible=result.side_effects_possible,
            .exit_status=result.exit_status,.exit_status_known=result.exit_status_known};
        rc=out.status==COG_ERROR_INDETERMINATE?
            cog_session_tool_job_mark_uncertain(r->app->session,r->background_id):
            cog_session_tool_job_finish(r->app->session,r->background_id,&out,NULL);
        if(rc==COG_OK)rc=cog_cli_save(r->app);
        if(rc==COG_OK && out.status!=COG_ERROR_INDETERMINATE && r->config.session.max_turn_events)
            ++r->app->ready_turn_events;
        if(rc==COG_OK && out.status==COG_ERROR_INDETERMINATE)rc=out.status;
    }
    cog_result_t released=cog_toolkit_execution_free(execution);
    if(released==COG_OK){r->background_execution=NULL;r->background_id=0U;}
    if(rc!=COG_OK){r->job_save_failed=true;r->app->recovery=true;}
    return rc==COG_OK?released:rc;
}
