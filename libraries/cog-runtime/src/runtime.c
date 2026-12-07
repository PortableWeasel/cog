/** @file runtime.c @brief Frontend-neutral facade over the existing executor.
 */
#include "execution_internal.h"
#include "composition_internal.h"
#include "runtime_internal.h"
#include <cog/chat_completions.h>
#include <cog/session_pages.h>
#include <cog/proposal.h>
#include <cog/runtime_instructions.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static cog_result_t clone_snapshot(const cog_instruction_snapshot_t *source,
                                   const cog_runtime_config_t *config,
                                   cog_instruction_snapshot_t **out) {
  cog_instruction_manifest_t manifest;
  cog_result_t rc = cog_instruction_snapshot_view(source, &manifest);
  return rc == COG_OK ? cog_instruction_snapshot_restore(
                            out, &config->instruction_limits, &manifest,
                            COG_INSTRUCTION_EXECUTE, config->tools.bindings,
                            config->tools.binding_count, NULL)
                      : rc;
}
static cog_result_t
install_context(cog_cli_app_t *app,
                const cog_instruction_snapshot_t *snapshot) {
  cog_instruction_manifest_t manifest;
  size_t bytes = 0U;
  cog_result_t rc = cog_instruction_snapshot_view(snapshot, &manifest);
  if (rc != COG_OK)
    return rc;
  rc = cog_instruction_manifest_encode(&manifest, NULL, 0U, &bytes);
  if (rc != COG_ERROR_OVERFLOW && rc != COG_OK)
    return rc;
  if (bytes > app->runtime_config.limits.max_instruction_bytes)
    return COG_ERROR_LIMIT;
  unsigned char *encoded = malloc(bytes == 0U ? 1U : bytes);
  if (encoded == NULL)
    return COG_ERROR_NOMEM;
  rc = cog_instruction_manifest_encode(&manifest, encoded, bytes, &bytes);
  cog_session_snapshot_t state;
  if (rc == COG_OK)
    rc = cog_session_snapshot_view(app->session, &state);
  if (rc == COG_OK && (state.context_high_water == UINT64_MAX ||
                       state.context_binding_high_water == UINT64_MAX))
    rc = COG_ERROR_LIMIT;
  if (rc == COG_OK) {
    cog_session_context_t context = {
        state.context_high_water + 1U, COG_INSTRUCTION_CONTEXT_NAMESPACE,
        COG_INSTRUCTION_CONTEXT_FORMAT, encoded, bytes};
    cog_session_context_binding_t binding = {
        state.context_binding_high_water + 1U,
        state.selected_context_binding_id, state.active_node_id,
        context.context_id};
    rc = cog_session_context_add(app->session, &context);
    if (rc == COG_OK)
      rc = cog_session_context_publish(app->session, &binding);
  }
  if (encoded != NULL) {
    volatile unsigned char *p = encoded;
    for (size_t i = 0U; i < bytes; i++)
      p[i] = 0U;
    free(encoded);
  }
  return rc;
}
/* These model-facing descriptors are request-local copies. Keep the saved
 * descriptor and tool validator authoritative for actual admission. */
static const cog_tool_t *project_enum(const cog_tool_t *tool, const char *key_pattern,
    const char *const *keys, size_t count, cog_tool_t *projected, char *schema, size_t capacity)
{
  if (!count) return tool;
  const char *field = strstr(tool->input_schema, key_pattern);
  if (!field) return tool;
  const char *tail = field + strlen(key_pattern);
  size_t used = (size_t)(tail - tool->input_schema);
  static const char opening[] = ",\"enum\":[";
  if (used >= capacity || sizeof(opening) > capacity - used) return tool;
  memcpy(schema, tool->input_schema, used);
  memcpy(schema + used, opening, sizeof(opening) - 1U);
  used += sizeof(opening) - 1U;
  for (size_t i = 0U; i < count; ++i) {
    /* Config and catalog names use identifier characters. Filter unknown
     * grammar rather than emit malformed or ambiguous JSON. */
    const char *key = keys[i];
    size_t valid = strspn(key, "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_-./");
    if (!valid || key[valid] != '\0') return tool;
    int bytes = snprintf(schema + used, capacity - used, "%s\"%s\"", i ? "," : "", key);
    if (bytes < 0 || (size_t)bytes >= capacity - used) return tool;
    used += (size_t)bytes;
  }
  int bytes = snprintf(schema + used, capacity - used, "]%s", tail);
  if (bytes < 0 || (size_t)bytes >= capacity - used) return tool;
  *projected = *tool;
  projected->input_schema = schema;
  return projected;
}

const cog_tool_t *cli_project_child_profiles(const cog_tool_t *tool, const cog_cli_host_runtime_t *host,
    cog_tool_t *descriptor, char *schema, size_t capacity)
{
  if (!host || !host->fixed.settings_directory || !host->delegation_capabilities.named_profiles)
    return tool;
  cog_config_tree_t *tree = NULL;
  if (cog_settings_load_committed(host->fixed.settings_directory, &tree) != COG_OK) return tool;
  cog_config_txn_t *txn = NULL;
  const char *names[64];
  size_t count = 0U, selected = 0U;
  if (cog_config_begin(tree, &txn) == COG_OK &&
      cog_config_list(txn, "profiles", names, sizeof(names) / sizeof(names[0]), &count) == COG_OK) {
    for (size_t i = 0U; i < count; ++i) {
      /* Legacy settings include the scalar profiles.selected. */
      char path[sizeof("profiles.") + COG_SETTINGS_NAME_CAPACITY];
      int bytes = snprintf(path, sizeof(path), "profiles.%s", names[i]);
      size_t fields = 0U;
      if (bytes > 0 && (size_t)bytes < sizeof(path) &&
          cog_config_list(txn, path, NULL, 0U, &fields) == COG_OK && fields)
        names[selected++] = names[i];
    }
    tool = project_enum(tool, "\"profile\":{\"type\":\"string\"", names, selected,
        descriptor, schema, capacity);
  }
  cog_config_rollback(txn);
  cog_config_tree_free(tree);
  return tool;
}

static const cog_tool_t *project_skill_names(cog_runtime_t *r, const cog_tool_t *tool)
{
  cog_instruction_manifest_t manifest;
  if (!r->instructions || cog_instruction_snapshot_view(r->instructions, &manifest) != COG_OK)
    return tool;
  if (tool == &cog_runtime_read_skill_resource_tool)
    return project_enum(tool, "\"skill\":{\"type\":\"string\"", manifest.active_skills, manifest.active_skill_count,
        &r->prompt_resource, r->resource_schema, sizeof(r->resource_schema));
  const char *names[64];
  if (manifest.available_skill_count > sizeof(names) / sizeof(names[0])) return tool;
  for (size_t i = 0; i < manifest.available_skill_count; ++i) names[i] = manifest.available_skills[i].name;
  return project_enum(tool, "\"name\":{\"type\":\"string\"", names, manifest.available_skill_count,
      &r->prompt_activate, r->activate_schema, sizeof(r->activate_schema));
}

/* Model-facing descriptions leave the authenticated snapshot descriptors intact. */
static const char *const workspace_call_help[CLI_WORKSPACE_PROMPT_TOOLS] = {
  "Read a workspace file with a nonempty relative path, e.g. {\"path\":\"README.md\"}.",
  "Search literal text. Use {\"pattern\":\"text\"} for the current scope, or a nonempty relative path. Omit path for a wide search.",
  "Replace one exact match. Read first, then pass path, old and new as strings.",
  "Run one shell command. Omit cwd for the current directory or pass a nonempty relative directory.",
  "Start one background command. Omit cwd or pass a nonempty relative directory. Keep the returned job_id.",
};

static size_t workspace_call_index(const cog_tool_t *tool)
{
  if (tool == &cog_workspace_start_background_tool) return CLI_WORKSPACE_PROMPT_TOOLS - 1U;
  for (size_t i = 0U; i < cog_workspace_tools.count && i < CLI_WORKSPACE_PROMPT_TOOLS - 1U; i++)
    if (tool == &cog_workspace_tools.tools[i]) return i;
  return CLI_WORKSPACE_PROMPT_TOOLS;
}

const char *cli_runtime_tool_call_help(const cog_tool_t *tool)
{
  if (tool == cli_runtime_delegate_execution.tools)
    return "Use {\"tasks\":[{\"task\":\"Inspect the file\"}]}. When advertised, put profile inside each task and background beside tasks. Omit unused fields, including an empty agent.";
  size_t index = workspace_call_index(tool);
  return index < CLI_WORKSPACE_PROMPT_TOOLS ? workspace_call_help[index] :
      "Use the advertised tool and send one JSON object with the required fields and types.";
}

static void restrict_prompt_tools(cog_runtime_t *r, cog_prompt_bundle_t *prompt,
                                  bool for_model) {
  const bool project = for_model && r->prompt_bindings != NULL;
  if (r->disabled_tool_count == 0U && !project)
    return;
  const cli_execution_state_t *headless = r->app->headless;
  const cli_delegation_capabilities_t caps = headless ? headless->delegation_capabilities :
      (cli_delegation_capabilities_t){0};
  const cog_cli_delegation_context_t *delegation = headless ? headless->delegation : NULL;
  size_t count = 0U;
  cog_prompt_tool_policy_t child_result_policy = COG_PROMPT_TOOL_DENY;
  for (size_t i = 0U; i < prompt->tool_count; i++) {
    const cog_prompt_tool_binding_t binding = prompt->tools[i];
    if (cli_runtime_tool_disabled(r, binding.descriptor)) continue;
    if (project && delegation && !delegation->agent &&
        (binding.descriptor == &cog_runtime_delegation_tools.tools[1] ||
         binding.descriptor == &cog_runtime_delegation_tools.tools[2])) continue;
    r->prompt_bindings[count++] = binding;
    size_t workspace_index = workspace_call_index(binding.descriptor);
    if (project && workspace_index < CLI_WORKSPACE_PROMPT_TOOLS) {
      cog_tool_t *projected = &r->prompt_workspace[workspace_index];
      *projected = *binding.descriptor;
      projected->description = workspace_call_help[workspace_index];
      r->prompt_bindings[count - 1U].descriptor = projected;
    }
    if (project && binding.descriptor == &cog_runtime_delegation_tools.tools[1])
      r->prompt_bindings[count - 1U].descriptor = &cli_runtime_send_tool;
    if (binding.descriptor == &cog_runtime_delegation_tools.tools[0]) {
      child_result_policy = binding.policy;
      if (project)
        r->prompt_bindings[count - 1U].descriptor = cli_project_child_profiles(cli_delegation_declaration(caps),
            delegation ? delegation->coordinator : NULL, &r->prompt_delegate,
            r->delegate_schema, sizeof(r->delegate_schema));
    }
    if (project && (binding.descriptor == &cog_runtime_activate_skill_tool ||
                    binding.descriptor == &cog_runtime_read_skill_resource_tool))
      r->prompt_bindings[count - 1U].descriptor = project_skill_names(r, binding.descriptor);
  }
  if (project && caps.background && delegation && delegation->coordinator &&
      child_result_policy != COG_PROMPT_TOOL_DENY) {
    const char *ids[CLI_HOST_MAX_CHILDREN];
    if (cli_host_has_children(delegation->coordinator,r->app)) {
      for (size_t j = 0; j < cli_runtime_child_management_tools.count; ++j)
        r->prompt_bindings[count++] = (cog_prompt_tool_binding_t){
            &cli_runtime_child_management_tools.tools[j], child_result_policy};
    }
    size_t n = cli_host_waiting_requests(delegation->coordinator, r->app, ids, CLI_HOST_MAX_CHILDREN);
    if (n) {
      const cog_tool_t *reply = project_enum(&cli_runtime_reply_tool,
          "\"request_id\":{\"type\":\"string\"", ids, n, &r->prompt_reply, r->reply_schema, sizeof(r->reply_schema));
      r->prompt_bindings[count++] = (cog_prompt_tool_binding_t){reply, child_result_policy};
    }
  }
  if (project && caps.durable_results && child_result_policy != COG_PROMPT_TOOL_DENY)
    r->prompt_bindings[count++] = (cog_prompt_tool_binding_t){
        &cli_runtime_child_result_tool, child_result_policy};
  prompt->tools = r->prompt_bindings;
  prompt->tool_count = count;
}
static cog_result_t initial_preflight(cog_cli_app_t *app, bool minimal) {
  if(app==NULL)return COG_ERROR_NULL_PTR;
  cog_runtime_t *r=app->runtime_owner;
  if(r==NULL)return COG_OK;
  size_t count=0U,missing=0U;
  cog_result_t rc=COG_OK;
  const cog_session_node_t *selected = NULL;
  if(app->session!=NULL) {
    if(r->config.instruction_mode==COG_RUNTIME_INSTRUCTIONS_ADOPT_LEGACY)
      rc=cog_session_copy_history(app->session,NULL,app->history,CLI_NODES,&count);
    else {
      const cog_session_node_t *leaf=app->fork_parent ? app->fork_parent : cog_session_active(app->session);
      /* Fresh input after an interrupted reply branches from this parent. */
      if(leaf!=NULL && app->continuation_required)leaf=cog_node_parent(leaf);
      selected = leaf;
      for(const cog_session_node_t *node=leaf;node!=NULL;node=cog_node_parent(node))
        if(++count>CLI_NODES){rc=COG_ERROR_LIMIT;break;}
      if(rc==COG_OK) {
        size_t at=count;
        for(const cog_session_node_t *node=leaf;node!=NULL;node=cog_node_parent(node))
          app->history[--at]=*cog_node_data(node)->message;
        for(size_t i=0U;i<count;i++) {
          const cog_message_t *m=&app->history[i];
          if(m->role==COG_MESSAGE_ROLE_ASSISTANT)missing=m->tool_call_count;
          else if(m->role==COG_MESSAGE_ROLE_TOOL && missing!=0U)missing--;
        }
      }
    }
  }
  if(rc==COG_OK && count) rc=cli_summary_for_check(app, selected, &count, minimal);
  cog_provider_prompt_input_t input={0};
  if(rc==COG_OK && r->instructions!=NULL)rc=cog_instruction_prompt_view(r->instructions,&input.prompt);
  else if(rc==COG_OK)input.prompt=(cog_prompt_bundle_t){.catalog_generation=1U,.snapshot_id=1U,
      .model_id=r->config.provider.model_id,
      .template_id=r->config.provider.prompt_template==NULL ? NULL : r->config.provider.prompt_template->id,
      .template_revision=r->config.provider.prompt_template==NULL ? 0U : r->config.provider.prompt_template->revision,
      .max_context_bytes=r->config.limits.max_context_bytes,.max_output_tokens=r->config.limits.max_output_tokens,
      .max_tool_rounds=r->config.limits.max_tool_rounds,.tools=r->bindings,.tool_count=r->config.tools.binding_count};
  if(rc==COG_OK && (input.prompt.max_context_bytes>r->config.limits.max_context_bytes ||
      input.prompt.max_output_tokens>r->config.limits.max_output_tokens ||
      input.prompt.max_tool_rounds>r->config.limits.max_tool_rounds))rc=COG_ERROR_LIMIT;
  input.request=(cog_provider_request_t){.model_id=r->config.provider.model_id,
      .messages=app->history,.message_count=count,.max_tokens=input.prompt.max_output_tokens,
      .configuration_generation=r->config.provider.endpoint->generation,.stream=true};
  if(rc==COG_OK)rc=cli_media_request_for(app,r->config.provider.endpoint,&input.request);
  cog_provider_request_t compiled=input.request;
  if(rc==COG_OK)restrict_prompt_tools(r,&input.prompt,true);
  if(rc==COG_OK && r->compiler!=NULL)rc=cog_provider_prompt_compile(r->compiler,r->config.provider.endpoint->vtable,&input,&compiled);
  else if(rc==COG_OK && app->tools_json_len>2U){compiled.tools_json=app->tools_json;compiled.tools_json_len=app->tools_json_len;}
  if(rc==COG_OK)rc=cog_provider_preflight(app->provider,&compiled,missing!=0U ? COG_PROVIDER_PREFLIGHT_PENDING_TOOLS : COG_PROVIDER_PREFLIGHT_COMPLETE);
  return rc;
}
cog_result_t cli_runtime_initial_preflight(cog_cli_app_t *app)
{
  cog_result_t rc = initial_preflight(app, false);
  return rc == COG_ERROR_LIMIT ? initial_preflight(app, true) : rc;
}
cog_result_t cli_runtime_initial_context(cog_cli_app_t *app) {
  if (!app->runtime_resolved ||
      app->runtime_config.instruction_mode == COG_RUNTIME_INSTRUCTIONS_DISABLED)
    return COG_OK;
  if (app->runtime_config.mode != COG_RUNTIME_NEW)
    return COG_OK;
  return install_context(app, app->runtime_config.instructions);
}
static cog_result_t select_snapshot(cog_runtime_t *r, cog_instruction_snapshot_t *snapshot) {
  cog_instruction_manifest_t m;
  cog_result_t rc = cog_instruction_snapshot_view(snapshot, &m);
  if (rc != COG_OK) return rc;
  r->instructions = snapshot;
  if (m.max_context_bytes > r->config.limits.max_context_bytes ||
      m.max_output_tokens > r->config.limits.max_output_tokens ||
      m.max_tool_rounds > r->config.limits.max_tool_rounds)
    return COG_ERROR_LIMIT;
  r->app->opts.max_context_bytes = m.max_context_bytes;
  r->app->opts.max_output_tokens = m.max_output_tokens;
  r->app->opts.max_tool_rounds = m.max_tool_rounds;
  return COG_OK;
}
/* Reconstruct the selected model only from the validated saved manifest.
 * A failed leaf has no writable branch until explicit continuation. */
static cog_result_t select_restored_snapshot(cog_runtime_t *r, cog_instruction_snapshot_t *saved)
{
  if (!r->resume_profile)
    return select_snapshot(r, r->resume_snapshot && r->resume_source == saved ? r->resume_snapshot : saved);
  cog_instruction_manifest_t m;
  cog_result_t rc = cog_instruction_snapshot_view(saved, &m);
  if (rc != COG_OK) return rc;
  const cog_runtime_provider_config_t *provider = &r->config.provider;
  const cog_provider_prompt_template_t *templ = provider->prompt_template;
  if (r->requested_resume) {
    rc = cog_instruction_snapshot_view(r->requested_resume,&m);
    if (rc != COG_OK) return rc;
  }
  if (!m.provider_connection) return select_snapshot(r, saved);
  if (strcmp(m.provider_connection, provider->endpoint->name) ||
      !templ || strcmp(m.template_id, templ->id) || m.template_revision != templ->revision)
    return COG_ERROR_UNSUPPORTED;
  if (!r->requested_resume && !strcmp(m.model_id, provider->model_id) && m.max_output_tokens <= r->config.limits.max_output_tokens &&
      m.max_context_bytes <= r->config.limits.max_context_bytes && m.max_tool_rounds <= r->config.limits.max_tool_rounds)
    return select_snapshot(r, saved);
  if (r->resume_source != saved) {
    if (r->snapshot_high_water == UINT64_MAX || r->snapshot_count >= r->snapshot_capacity) return COG_ERROR_LIMIT;
    m.model_id = provider->model_id;
    m.snapshot_id = r->snapshot_high_water + 1U;
    if (m.max_output_tokens > r->config.limits.max_output_tokens) m.max_output_tokens = r->config.limits.max_output_tokens;
    if (m.max_tool_rounds > r->config.limits.max_tool_rounds) m.max_tool_rounds = r->config.limits.max_tool_rounds;
    if (m.max_context_bytes > r->config.limits.max_context_bytes) m.max_context_bytes = r->config.limits.max_context_bytes;
    cog_instruction_snapshot_t *candidate = NULL;
    rc = cog_instruction_snapshot_restore(&candidate, &r->config.instruction_limits, &m,
        COG_INSTRUCTION_EXECUTE, r->bindings, r->config.tools.binding_count, NULL);
    if (rc != COG_OK) return rc;
    cog_instruction_snapshot_free(r->resume_snapshot);
    r->resume_snapshot = candidate;
    r->resume_source = saved;
    r->snapshot_high_water = m.snapshot_id;
  }
  return select_snapshot(r, r->resume_snapshot);
}

static cog_result_t current_snapshot(cog_runtime_t *r) {
  cog_session_snapshot_t state;
  cog_result_t rc = cog_session_snapshot_view(r->app->session, &state);
  if (rc != COG_OK)
    return rc;
  uint64_t selected_id = 0U;
  const uint64_t binding = r->app->fork_parent && !state.turn_fork_node_id
      ? cog_node_data(r->app->fork_parent)->context_binding_id : state.selected_context_binding_id;
  for (size_t i = 0U; i < state.context_binding_count; i++)
    if (state.context_bindings[i].binding_id == binding)
      selected_id = state.context_bindings[i].context_id;
  if (!r->snapshots_loaded) {
    cog_instruction_snapshot_t *initial = r->instructions;
    r->instructions = NULL;
    for (size_t i = 0U; i < state.context_count; i++) {
      const cog_session_context_t *c = &state.contexts[i];
      if (strcmp(c->namespace_id, COG_INSTRUCTION_CONTEXT_NAMESPACE) != 0)
        continue;
      if (c->format != COG_INSTRUCTION_CONTEXT_FORMAT) {
        rc = COG_ERROR_UNSUPPORTED;
        break;
      }
      if (r->snapshot_count == r->snapshot_capacity) {
        rc = COG_ERROR_LIMIT;
        break;
      }
      cog_instruction_snapshot_t *decoded = NULL;
      rc = cog_instruction_snapshot_decode(
          &decoded, &r->config.instruction_limits, c->data, c->data_bytes,
          r->offline ? COG_INSTRUCTION_INSPECT : COG_INSTRUCTION_EXECUTE,
          r->offline ? NULL : r->config.tools.bindings,
          r->offline ? 0U : r->config.tools.binding_count);
      if (rc != COG_OK)
        break;
      cog_instruction_manifest_t m;
      rc = cog_instruction_snapshot_view(decoded, &m);
      if (rc != COG_OK) {
        cog_instruction_snapshot_free(decoded);
        break;
      }
      if (m.snapshot_id > r->snapshot_high_water)
        r->snapshot_high_water = m.snapshot_id;
      r->snapshots[r->snapshot_count++] =
          (runtime_snapshot_cache_t){c->context_id, decoded};
    }
    cog_instruction_snapshot_free(initial);
    r->snapshots_loaded = true;
    if (rc != COG_OK)
      return rc;
  }
  for (size_t i = 0U; i < r->snapshot_count; i++)
    if (r->snapshots[i].context_id == selected_id) {
      return select_restored_snapshot(r, r->snapshots[i].snapshot);
    }
  return COG_ERROR_UNSUPPORTED;
}
cog_result_t cli_runtime_cache_publish(cog_runtime_t *r,
                                       cog_instruction_snapshot_t **snapshot) {
  if (r->snapshot_count == r->snapshot_capacity)
    return COG_ERROR_LIMIT;
  cog_session_snapshot_t state;
  cog_result_t rc = cog_session_snapshot_view(r->app->session, &state);
  if (rc != COG_OK)
    return rc;
  r->snapshots[r->snapshot_count++] =
      (runtime_snapshot_cache_t){state.context_high_water, *snapshot};
  rc = select_snapshot(r, *snapshot);
  *snapshot = NULL;
  return rc;
}
cog_result_t cli_runtime_save_profile_selection(cog_cli_app_t *app)
{
  cog_runtime_t *r = app->runtime_owner;
  if (!r || !r->resume_snapshot || r->instructions != r->resume_snapshot) return COG_OK;
  cog_result_t rc = install_context(app, r->resume_snapshot);
  if (rc == COG_OK) rc = cog_cli_save(app);
  if (rc == COG_OK) rc = cli_runtime_cache_publish(r, &r->resume_snapshot);
  if (rc != COG_OK) app->recovery = true;
  else r->resume_source = NULL;
  return rc;
}
static cog_result_t validate_config(const cog_runtime_config_t *c, const cog_cli_configuration_t *host,
                                    bool host_generated_id) {
  if (c == NULL || (c->session_id == NULL && (!host_generated_id || c->mode != COG_RUNTIME_NEW)))
    return COG_ERROR_NULL_PTR;
  if (c->mode < COG_RUNTIME_NEW || c->mode > COG_RUNTIME_INSPECT ||
      c->instruction_mode < COG_RUNTIME_INSTRUCTIONS_DISABLED ||
      c->instruction_mode > COG_RUNTIME_INSTRUCTIONS_ADOPT_LEGACY)
    return COG_ERROR_INVALID_ARG;
  if (c->limits.max_queued_inputs == 0U ||
      c->limits.max_queued_inputs > CLI_INPUTS ||
      c->session.max_nodes > CLI_NODES ||
      c->session.max_tool_calls_per_message > CLI_CALLS ||
      c->limits.max_input_bytes == 0U ||
      c->limits.max_input_bytes > c->limits.max_context_bytes ||
      c->limits.max_events == 0U || c->limits.max_dispatch_per_step == 0U ||
      c->limits.max_view_bytes == 0U || c->limits.max_context_bytes == 0U ||
      c->limits.max_tool_output_bytes == 0U ||
      c->limits.max_instruction_bytes == 0U ||
      c->limits.max_output_tokens == 0U || c->limits.max_tool_rounds == 0U ||
      c->limits.max_turn_ms == 0U || c->limits.max_tool_ms == 0U ||
      c->limits.max_retry_elapsed_ms == 0U)
    return COG_ERROR_LIMIT;
  if (c->proposal_scope && (c->workers || !c->store.require_owner ||
      (c->store.backend && c->store.backend != &cog_store_file_backend))) return COG_ERROR_UNSUPPORTED;
  if(c->workers!=NULL) {
    const cog_runtime_workers_t *w=c->workers;
    if(c->store.backend!=NULL && c->store.backend!=&cog_store_file_backend)return COG_ERROR_UNSUPPORTED;
    if(w->workers==0U || w->workers>8U || w->children==0U || w->children>16U ||
        w->shutdown_ms==0U || w->frame_bytes==0U ||
        (w->tool_mask&~15U)!=0U || w->executable==NULL || w->socket_path==NULL ||
        w->executable[0]!='/' || w->net_config==NULL)
      return COG_ERROR_INVALID_ARG;
    if(w->tool_mask!=0U && w->workspace_root==NULL)return COG_ERROR_INVALID_ARG;
    if(c->limits.max_context_bytes>SIZE_MAX/16U || w->instruction_bytes>SIZE_MAX/16U)
      return COG_ERROR_LIMIT;
    if((c->session.max_nodes!=0U && c->session.max_nodes!=CLI_NODES) ||
       (c->session.max_tool_calls_per_message!=0U && c->session.max_tool_calls_per_message!=CLI_CALLS) ||
       c->session.max_payload_bytes<c->limits.max_context_bytes*16U ||
       (c->instruction_mode!=COG_RUNTIME_INSTRUCTIONS_DISABLED &&
        (c->session.max_contexts<16U || c->session.max_context_bindings<16U ||
         c->session.max_context_bytes<w->instruction_bytes*16U)))return COG_ERROR_UNSUPPORTED;
    if((c->instruction_mode==COG_RUNTIME_INSTRUCTIONS_DISABLED)!=(w->instruction_bytes==0U))
      return COG_ERROR_INVALID_ARG;
    if(c->provider.endpoint==NULL || (c->provider.endpoint->vtable!=&cog_openrouter_provider_vtable &&
        c->provider.endpoint->vtable!=&cog_chat_completions_provider_vtable) ||
        c->tools.user!=NULL)
      return COG_ERROR_UNSUPPORTED;
  }
  if (c->instruction_mode == COG_RUNTIME_INSTRUCTIONS_DISABLED) {
    if (c->instructions != NULL || c->sources != NULL || ((c->scopes != NULL ||
        c->scope_count != 0U) && c->background_job_timeout_ms == 0U) || c->workspace_root_id != NULL)
      return COG_ERROR_INVALID_ARG;
  } else {
    if (c->store.backend == &cog_store_null_backend) {
      if (c->mode != COG_RUNTIME_NEW || c->instruction_mode != COG_RUNTIME_INSTRUCTIONS_PINNED ||
          c->tools.binding_count != 0U) return COG_ERROR_UNSUPPORTED;
    } else if (!c->store.require_owner || (c->store.backend != NULL &&
        (c->store.backend->capabilities & COG_STORE_CAP_CONTEXT_V3) == 0U)) {
      return COG_ERROR_UNSUPPORTED;
    }
    if (c->instruction_mode == COG_RUNTIME_INSTRUCTIONS_ADOPT_LEGACY &&
        c->mode != COG_RUNTIME_RESUME)
      return COG_ERROR_INVALID_ARG;
    bool initial = c->mode == COG_RUNTIME_NEW ||
                   c->instruction_mode == COG_RUNTIME_INSTRUCTIONS_ADOPT_LEGACY;
    if (initial != (c->instructions != NULL))
      return COG_ERROR_INVALID_ARG;
  }
  if ((c->tools.binding_count != 0U && c->tools.bindings == NULL))
    return COG_ERROR_NULL_PTR;
  if(c->tools.table!=NULL && c->tools.table->count!=0U && c->tools.table->tools==NULL)
    return COG_ERROR_INVALID_ARG;
  bool start_bound=false,status_bound=false;
  for (size_t i = 0U; i < c->tools.binding_count; i++) {
    if(c->tools.bindings[i].policy<COG_PROMPT_TOOL_ALLOW ||
        c->tools.bindings[i].policy>COG_PROMPT_TOOL_DENY)return COG_ERROR_INVALID_ARG;
    const cog_tool_t *d = c->tools.bindings[i].descriptor;
    bool found = false;
    if (d == NULL || d->name == NULL || d->async == NULL)
      return COG_ERROR_INVALID_ARG;
    if (cli_is_proposal_tool(d)) {
      if (!c->proposal_scope || c->workers) return COG_ERROR_UNSUPPORTED;
      found=true;
    }
    if (cli_runtime_job_table(d) != NULL) {
      found=true;
      if(c->background_job_timeout_ms==0U || c->workers!=NULL)return COG_ERROR_UNSUPPORTED;
      if(d==&cog_workspace_start_background_tool)start_bound=true;
      else status_bound=true;
    }
    if (cli_runtime_instruction_table(d) != NULL)
      found = true;
    for (size_t j = 0U; c->tools.table != NULL && j < c->tools.table->count;
         j++)
      if (d == &c->tools.table->tools[j])
        found = true;
    for(size_t j=0U;j<cog_runtime_delegation_tools.count;j++)
      if(d==&cog_runtime_delegation_tools.tools[j])found=true;
    if(c->workers!=NULL) {
      bool serializable=cli_runtime_instruction_table(d)!=NULL;
      for(size_t j=0U;j<cog_runtime_delegation_tools.count;j++)
        if(d==&cog_runtime_delegation_tools.tools[j])serializable=true;
      for(size_t j=0U;j<cog_workspace_tools.count;j++)
        if(d==&cog_workspace_tools.tools[j]) {
          serializable=true;
          if(c->tools.bindings[i].policy!=COG_PROMPT_TOOL_DENY && c->workers->workspace_root==NULL)
            return COG_ERROR_INVALID_ARG;
        }
      if(!serializable)return COG_ERROR_UNSUPPORTED;
    }
    if (!found)
      return COG_ERROR_INVALID_ARG;
    for (size_t j = 0U; j < i; j++)
      if (strcmp(d->name, c->tools.bindings[j].descriptor->name) == 0)
        return COG_ERROR_INVALID_ARG;
  }
  if(c->background_job_timeout_ms!=0U) {
    if(!c->store.require_owner || (c->store.backend!=NULL &&
       (c->store.backend->capabilities & COG_STORE_CAP_TOOL_JOBS_V4)==0U))
      return COG_ERROR_UNSUPPORTED;
    const cog_cli_options_t *options = cog_cli_configuration_options(host);
    bool application_workspace = c->tools.user == NULL && options != NULL && options->workspace_root != NULL;
    if(!start_bound || !status_bound || (!application_workspace && c->tools.user==NULL) || c->session.max_tool_jobs==0U ||
       c->session.max_tool_job_output_bytes==0U || c->scopes==NULL)return COG_ERROR_INVALID_ARG;
    if (!application_workspace) {
      bool enabled=false;
      cog_result_t permission=cog_workspace_commands_enabled(c->tools.user,&enabled);
      if(permission!=COG_OK)return permission;
      if(!enabled)return COG_ERROR_UNSUPPORTED;
    }
    size_t cap=c->limits.max_tool_output_bytes;
    if(cap>c->limits.max_context_bytes)cap=c->limits.max_context_bytes;
    if(cap<256U || c->session.max_tool_job_output_bytes>(cap-256U)/6U)return COG_ERROR_LIMIT;
    bool scope=false;
    for(size_t i=0U;i<c->scope_count;i++){
      const cog_runtime_scope_binding_t *b=&c->scopes[i];
      if(b->descriptor==&cog_workspace_start_background_tool && b->path_key!=NULL &&
         strcmp(b->path_key,"cwd")==0 && !b->file_target && b->default_scope!=NULL &&
         b->default_scope[0]=='\0')scope=true;
    }
    if(!scope)return COG_ERROR_INVALID_ARG;
  }
  if(c->workers!=NULL && c->instruction_mode!=COG_RUNTIME_INSTRUCTIONS_DISABLED) {
    if(c->scope_count!=0U && c->scopes==NULL)return COG_ERROR_NULL_PTR;
    for(size_t i=0U;i<c->tools.binding_count;i++) {
      if(c->tools.bindings[i].policy==COG_PROMPT_TOOL_DENY)continue;
      for(size_t j=0U;j<cog_workspace_tools.count;j++) {
        if(c->tools.bindings[i].descriptor!=&cog_workspace_tools.tools[j])continue;
        const char *key=j==3U?"cwd":"path";bool file=j==0U || j==2U,found=false;
        for(size_t k=0U;k<c->scope_count;k++)if(c->scopes[k].descriptor==c->tools.bindings[i].descriptor) {
          const cog_runtime_scope_binding_t *scope=&c->scopes[k];found=true;
          if(scope->path_key==NULL || strcmp(scope->path_key,key)!=0 || scope->file_target!=file ||
             (file ? scope->default_scope!=NULL : scope->default_scope==NULL || scope->default_scope[0]!='\0'))
            return COG_ERROR_UNSUPPORTED;
        }
        if(!found)return COG_ERROR_UNSUPPORTED;
      }
    }
  }
  if (c->mode == COG_RUNTIME_RECOVER || c->mode == COG_RUNTIME_INSPECT)
    return COG_OK;
  if (c->provider.endpoint == NULL || c->provider.model_id == NULL)
    return COG_ERROR_NULL_PTR;
  if (c->provider.endpoint->generation == 0U)
    return COG_ERROR_INVALID_ARG;
  cog_result_t rc = cog_endpoint_model_lookup(c->provider.endpoint,
                                              c->provider.model_id, NULL);
  if (rc != COG_OK)
    return rc;
  if (c->instruction_mode != COG_RUNTIME_INSTRUCTIONS_DISABLED &&
      c->provider.prompt_template == NULL)
    return COG_ERROR_NULL_PTR;
  return COG_OK;
}
static cog_result_t runtime_create(cog_runtime_t **out, const cog_runtime_config_t *config,
    const cog_cli_execution_admission_t *override, const cog_cli_host_runtime_config_t *installed, bool resume_profile) {
  cog_cli_configuration_t *supplied=override==NULL ? NULL : override->configuration;
  if (out == NULL) { cog_cli_configuration_free(supplied); return COG_ERROR_NULL_PTR; }
  *out = NULL;
  cog_result_t rc = validate_config(config, supplied, supplied != NULL || installed != NULL);
  if (rc != COG_OK) { cog_cli_configuration_free(supplied); return rc; }
  cog_runtime_t *r = calloc(1U, sizeof(*r));
  if (r == NULL) { cog_cli_configuration_free(supplied); return COG_ERROR_NOMEM; }
  r->config = *config;
  r->requested_resume = installed ? installed->requested_resume : NULL;
  r->resume_profile = (resume_profile || r->requested_resume) && config->mode == COG_RUNTIME_RESUME &&
      config->instruction_mode == COG_RUNTIME_INSTRUCTIONS_PINNED;
  if (config->session.working_directory != NULL && config->store.backend != &cog_store_null_backend)
    r->config.store.required_capabilities |= COG_STORE_CAP_WORKING_DIRECTORY;
  if (config->session.max_turn_events && config->store.backend != &cog_store_null_backend)
    r->config.store.required_capabilities |= COG_STORE_CAP_TURN_EVENTS;
  if(config->background_job_timeout_ms!=0U)
    r->config.store.required_capabilities |= COG_STORE_CAP_TOOL_JOBS_V4;
  r->snapshot_capacity = config->session.max_contexts;
  if (r->snapshot_capacity != 0U) {
    r->snapshots = calloc(r->snapshot_capacity, sizeof(*r->snapshots));
    if (r->snapshots == NULL) {
      free(r);
      cog_cli_configuration_free(supplied);
      return COG_ERROR_NOMEM;
    }
  }
  r->offline = config->mode == COG_RUNTIME_INSPECT ||
               config->mode == COG_RUNTIME_RECOVER;
  /* Keep the legacy limit on visible text bytes: terminators and session ID
   * use a fixed reservation independent of the configured payload budget. */
  const size_t frame_overhead = CLI_NODES + 2U + 128U;
  if (config->limits.max_view_bytes > SIZE_MAX - frame_overhead) {
    rc = COG_ERROR_LIMIT;
    goto fail;
  }
  const size_t frame_bytes = config->limits.max_view_bytes + frame_overhead;
  r->pending_view.items = calloc(CLI_NODES + 2U, sizeof(cog_runtime_view_item_t));
  r->held_view.items = calloc(CLI_NODES + 2U, sizeof(cog_runtime_view_item_t));
  r->pending_view.storage = malloc(frame_bytes);
  r->held_view.storage = malloc(frame_bytes);
  r->json_storage = calloc(CLI_ARGUMENT_BYTES * 3U, 1U);
  r->policy_storage = calloc(CLI_ARGUMENT_BYTES + CLI_ID_BYTES + CLI_ID_BYTES, 1U);
  rc = cli_runtime_instruction_init(r);
  if (rc != COG_OK || r->json_storage == NULL || r->policy_storage == NULL) {
    if (rc == COG_OK)
      rc = COG_ERROR_NOMEM;
    goto fail;
  }
  if (!r->pending_view.items || !r->held_view.items || !r->pending_view.storage || !r->held_view.storage) {
    rc = COG_ERROR_NOMEM;
    goto fail;
  }
  if (config->tools.binding_count != 0U) {
    cog_tool_async_config_t validation={.max_argument_bytes=CLI_ARGUMENT_BYTES,.max_schema_bytes=CLI_SCHEMA_BYTES,
        .max_json_depth=64U,.codec_workspace_bytes=CLI_CODEC_BYTES};
    rc=cog_toolkit_validator_new(&r->validator,&validation);
    if(rc!=COG_OK)goto fail;
    for(size_t i=0U;i<config->tools.binding_count;i++){
      rc=cog_toolkit_validate_schema(r->validator,config->tools.bindings[i].descriptor);
      if(rc!=COG_OK)goto fail;
    }
    if(config->background_job_timeout_ms!=0U){
      r->background_output=malloc(config->session.max_tool_job_output_bytes+1U);
      if(r->background_output==NULL){rc=COG_ERROR_NOMEM;goto fail;}
    }
    r->bindings = calloc(config->tools.binding_count, sizeof(*r->bindings));
    if (r->bindings == NULL) {
      rc = COG_ERROR_NOMEM;
      goto fail;
    }
    memcpy(r->bindings, config->tools.bindings,
           config->tools.binding_count * sizeof(*r->bindings));
    r->config.tools.bindings = r->bindings;
  }
  if (config->tool_scope_base != NULL && (config->workspace_root_id == NULL || !cli_relative_path_valid(config->tool_scope_base))) {
    rc = COG_ERROR_INVALID_ARG;
    goto fail;
  }
  if (config->scope_count != 0U || config->workspace_root_id != NULL) {
    if (config->scope_count != 0U && config->scopes == NULL) {
      rc = COG_ERROR_NULL_PTR;
      goto fail;
    }
    size_t total = config->workspace_root_id == NULL
                       ? 0U
                       : strlen(config->workspace_root_id) + 1U;
    if (total > config->limits.max_instruction_bytes) { rc = COG_ERROR_LIMIT; goto fail; }
    if (config->tool_scope_base != NULL) {
      size_t n = strlen(config->tool_scope_base) + 1U;
      if (n > config->limits.max_instruction_bytes - total) { rc = COG_ERROR_LIMIT; goto fail; }
      total += n;
    }
    for (size_t i = 0U; i < config->scope_count; i++) {
      const char *strings[2] = {config->scopes[i].path_key,
                                config->scopes[i].default_scope};
      for (size_t j = 0U; j < 2U; j++)
        if (strings[j] != NULL) {
          size_t n = strlen(strings[j]) + 1U;
          if (n > config->limits.max_instruction_bytes - total) {
            rc = COG_ERROR_LIMIT;
            goto fail;
          }
          total += n;
        }
    }
    if (total > config->limits.max_instruction_bytes ||
        (config->instruction_mode!=COG_RUNTIME_INSTRUCTIONS_DISABLED && config->scope_count > config->instruction_limits.max_tools)) {
      rc = COG_ERROR_LIMIT;
      goto fail;
    }
    r->scope_strings = malloc(total == 0U ? 1U : total);
    r->scope_bindings =
        calloc(config->scope_count == 0U ? 1U : config->scope_count,
               sizeof(*r->scope_bindings));
    if (r->scope_strings == NULL || r->scope_bindings == NULL) {
      rc = COG_ERROR_NOMEM;
      goto fail;
    }
    size_t at = 0U;
    if (config->workspace_root_id != NULL) {
      size_t n = strlen(config->workspace_root_id) + 1U;
      memcpy(r->scope_strings, config->workspace_root_id, n);
      r->config.workspace_root_id = r->scope_strings;
      at = n;
    }
    if (config->tool_scope_base != NULL) {
      size_t n = strlen(config->tool_scope_base) + 1U;
      memcpy(r->scope_strings + at, config->tool_scope_base, n);
      r->config.tool_scope_base = r->scope_strings + at;
      at += n;
    }
    for (size_t i = 0U; i < config->scope_count; i++) {
      r->scope_bindings[i] = config->scopes[i];
      const char **targets[2] = {&r->scope_bindings[i].path_key,
                                 &r->scope_bindings[i].default_scope};
      for (size_t j = 0U; j < 2U; j++)
        if (*targets[j] != NULL) {
          size_t n = strlen(*targets[j]) + 1U;
          memcpy(r->scope_strings + at, *targets[j], n);
          *targets[j] = r->scope_strings + at;
          at += n;
        }
    }
    r->config.scopes = r->scope_bindings;
  }
  if (config->instructions != NULL) {
    rc = clone_snapshot(config->instructions, &r->config, &r->instructions);
    if (rc != COG_OK)
      goto fail;
    r->config.instructions = r->instructions;
  }
  if (!r->offline && config->provider.prompt_template != NULL) {
    rc = cog_provider_prompt_compiler_new(&r->compiler,
                                          config->provider.prompt_template,
                                          &config->provider.compiler_limits);
    if (rc != COG_OK)
      goto fail;
  }
  if (config->sources != NULL) {
    rc = cog_instruction_source_reader_new(&r->reader, config->sources, NULL);
    if (rc != COG_OK)
      goto fail;
  }
  bool local_root = override != NULL && override->local_child_net != NULL;
  if (local_root && (override->kind != COG_CLI_EXECUTION_ROOT || supplied == NULL ||
                     config->workers != NULL || r->offline || installed != NULL)) {
    rc = COG_ERROR_INVALID_ARG;
    goto fail;
  }
  bool coordinated = local_root || installed != NULL || (override == NULL && config->workers != NULL);
  bool project_tool_schemas = false;
  for (size_t i = 0; i < config->tools.binding_count; ++i)
    if (config->tools.bindings[i].descriptor == &cog_runtime_delegation_tools.tools[0] ||
        config->tools.bindings[i].descriptor == &cog_runtime_delegation_tools.tools[1] ||
        config->tools.bindings[i].descriptor == &cog_runtime_activate_skill_tool ||
        config->tools.bindings[i].descriptor == &cog_runtime_read_skill_resource_tool) project_tool_schemas = true;
  if (project_tool_schemas || (config->mutable_tool_availability && config->tools.binding_count)) {
    r->prompt_bindings = calloc(config->tools.binding_count + 2U + cli_runtime_child_management_tools.count, sizeof(*r->prompt_bindings));
    if (r->prompt_bindings == NULL) { rc = COG_ERROR_NOMEM; goto fail; }
  }
  for(size_t i=0U;override==NULL && i<config->tools.binding_count;i++)
    for(size_t j=0U;j<cog_runtime_delegation_tools.count;j++)
      if(config->tools.bindings[i].descriptor==&cog_runtime_delegation_tools.tools[j])
        coordinated=true;
  if (config->mutable_tool_availability && (config->workers != NULL || override != NULL || r->offline)) {
    rc = COG_ERROR_UNSUPPORTED;
    goto fail;
  }
  if (config->mutable_tool_availability && config->tools.binding_count != 0U) {
    r->disabled_tools = calloc(config->tools.binding_count, sizeof(*r->disabled_tools));
    r->tools_json_scratch = malloc(config->limits.max_context_bytes);
    if (!r->disabled_tools || !r->tools_json_scratch) {
      rc = COG_ERROR_NOMEM;
      goto fail;
    }
  }
  if(coordinated) {
    r->host_root_owner=true;
    cog_cli_host_runtime_config_t host={.headless=true,.runtime_config=&r->config,.runtime_owner=r,.signal_fd=-1,.projection_bytes=config->limits.max_view_bytes};
    if (installed) {
      host = *installed;
      host.durable_child_results = true;
      host.runtime_config = &r->config;
      host.runtime_owner = r;
    } else if (local_root) {
      r->coordinated_root = supplied;
      supplied = NULL;
      host.durable_child_results = true;
      host.resolved_root = r->coordinated_root;
      host.resolved_observer = override->observer;
      host.net_config = override->local_child_net;
    }
    if(config->workers!=NULL) {
      r->workers=*config->workers;
      r->config.workers=&r->workers;
      host.workers=r->workers.workers;host.children=r->workers.children;
      host.worker_socket=r->workers.socket_path;host.executable=r->workers.executable;
      host.net_config=r->workers.net_config;host.child_requests=r->workers.request_budget;
      host.child_profile.tools=r->workers.tool_mask;host.shutdown_ms=r->workers.shutdown_ms;
    }
    rc=cog_cli_host_runtime_new(&r->host,&host);
    if(rc!=COG_OK)goto fail;
    r->host->instruction_owner=r;
    r->app=r->host->executors[0].app;
    if(config->workers!=NULL) {
      r->workers.socket_path=r->host->fixed.worker_socket;
      r->workers.executable=r->host->fixed.executable;
      r->workers.workspace_root=r->host->canonical_workspace;
    }
  } else {
    cog_cli_configuration_t *resolved=supplied;
    if(resolved==NULL) {
      rc=cli_configuration_runtime_new(&resolved,&r->config);
      if(rc!=COG_OK)goto fail;
    }
    cog_cli_execution_admission_t admission=override==NULL ?
        (cog_cli_execution_admission_t){.kind=COG_CLI_EXECUTION_ROOT} : *override;
    admission.configuration=resolved;
    admission.configuration_generation=config->provider.endpoint==NULL ? 1U : config->provider.endpoint->generation;
    admission.runtime_config=&r->config;admission.runtime_owner=r;
    supplied=NULL; /* execution constructor consumes configuration on failure too */
    rc=cog_cli_execution_new(&r->app,&admission);
    if(rc!=COG_OK)goto fail;
  }
  if (r->config.proposal_scope) {
    if ((!override || override->kind != COG_CLI_EXECUTION_LOCAL_CHILD) &&
        (!r->config.proposal_scope->session_id ||
         strcmp(r->config.proposal_scope->session_id,cog_session_id(r->app->session)))) {
      rc = COG_ERROR_DENIED;
      goto fail;
    }
    const char *cwd = cog_session_working_directory(r->app->session);
    const char *root = r->app->opts.workspace_root ? r->app->opts.workspace_root : cwd;
    rc = cli_proposal_check_scope(r->config.proposal_scope,root,cwd,r->app->opts.store_dir,NULL,NULL);
    if (rc != COG_OK) goto fail;
  }
  r->app->runtime_owner = r;
  if (installed && installed->validate_admission) {
    rc = installed->validate_admission(installed->admission_context);
    if (rc != COG_OK) goto fail;
  }
  r->config.provider.model_id = r->app->opts.model_id;
  r->config.store.base_dir = r->app->opts.store_dir;
  r->config.session_id = cog_session_id(r->app->session);
  r->config.session.working_directory = cog_session_working_directory(r->app->session);
  r->app->runtime_config.session.working_directory = r->config.session.working_directory;
  r->app->runtime_config.session.max_nodes =
      config->session.max_nodes == 0U ? CLI_NODES : config->session.max_nodes;
  if (config->session.max_turn_events) {
    cog_session_snapshot_t state;
    rc = cog_session_snapshot_view(r->app->session, &state);
    if (rc != COG_OK) goto fail;
    r->app->turn_branch = state.turn_branch_id;
    r->app->turn_prepared = state.turn_request_node_id && !state.turn_request_started;
    r->app->turn_uncertain = state.turn_request_started;
    if (state.turn_request_started) r->app->continuation_required = true;
    if (state.turn_fork_node_id)
      r->app->fork_parent = cog_cli_session_node(r->app, state.turn_fork_node_id);
    for (size_t i = 0; i < state.turn_event_count; ++i)
      if (!state.turn_events[i].node_id && state.turn_events[i].branch_id == state.turn_branch_id)
        ++r->app->ready_turn_events;
  }
  if (config->instruction_mode == COG_RUNTIME_INSTRUCTIONS_ADOPT_LEGACY) {
    cog_session_snapshot_t state;
    rc = cog_session_snapshot_view(r->app->session, &state);
    for (size_t i = 0; rc == COG_OK && i < state.context_count; ++i)
      if (strcmp(state.contexts[i].namespace_id, COG_SUMMARY_NAMESPACE) &&
          strcmp(state.contexts[i].namespace_id, COG_PAGE_RECEIPT_NAMESPACE)) rc = COG_ERROR_INVALID_STATE;
    if (rc == COG_OK)
      rc = cli_runtime_initial_preflight(r->app);
    if (rc == COG_OK)
      rc = install_context(r->app, r->instructions);
    if (rc == COG_OK)
      rc = cog_cli_save(r->app);
    if (rc != COG_OK)
      goto fail;
  }
  if (config->instruction_mode != COG_RUNTIME_INSTRUCTIONS_DISABLED) {
    rc = current_snapshot(r);
    r->requested_resume = NULL;
    r->resume_profile = false; /* Subsequent forks select their own pinned route. */
    if (rc == COG_OK && config->mode == COG_RUNTIME_RESUME && r->instructions) {
      cog_instruction_manifest_t saved;
      rc = cog_instruction_snapshot_view(r->instructions, &saved);
      if (rc == COG_OK && saved.provider_connection &&
          (strcmp(saved.provider_connection, r->config.provider.endpoint->name) ||
           strcmp(saved.model_id, r->config.provider.model_id))) rc = COG_ERROR_UNSUPPORTED;
    }
    if (rc == COG_OK && !r->offline) rc=cli_runtime_initial_preflight(r->app);
    if (rc != COG_OK)
      goto fail;
  }
  if(r->host!=NULL && r->config.workers!=NULL && r->instructions!=NULL) {
    rc=cli_host_pin_instructions(r->host,r->instructions);
    if(rc!=COG_OK)goto fail;
  }
  if(r->offline){
    rc=cli_runtime_job_view_reserve(r);
    if(rc!=COG_OK)goto fail;
  }
  *out = r;
  return COG_OK;
fail:
  cog_cli_configuration_free(supplied);
  (void)cog_runtime_close(&r, rc);
  return rc;
}
cog_result_t cli_runtime_new_saved(cog_runtime_t **out, const cog_runtime_config_t *config,
    const cog_cli_execution_admission_t *admission, bool resume_profile, const cog_cli_host_runtime_config_t *host) {
  return runtime_create(out, config, admission, host, resume_profile);
}
cog_result_t cli_runtime_new_admitted(cog_runtime_t **out, const cog_runtime_config_t *config,
    const cog_cli_execution_admission_t *admission) {
  return runtime_create(out, config, admission, NULL, false);
}
cog_result_t cog_runtime_new(cog_runtime_t **out,const cog_runtime_config_t *config) {
  return cli_runtime_new_admitted(out,config,NULL);
}
/* Host root owns its facade externally; children own their private facade. */
cog_result_t cli_runtime_app_close(cog_cli_app_t **app,cog_result_t primary) {
  if(app==NULL)return COG_ERROR_NULL_PTR;
  if(*app==NULL)return primary;
  cog_runtime_t *owner=(*app)->runtime_owner;
  if(owner==NULL)return cog_cli_execution_close(app,primary);
  if(owner->host_root_owner) {
    cog_result_t rc=cog_cli_execution_close(app,primary);
    if(*app==NULL)owner->app=NULL;
    return rc;
  }
  cog_result_t rc=cog_runtime_close(&owner,primary);
  if(owner==NULL)*app=NULL;
  return rc;
}
cog_result_t cli_runtime_compile(cog_cli_app_t *app,
                                 cog_provider_request_t *request) {
  cog_result_t media = cli_media_request(app, request);
  if (media != COG_OK) return media;
  if (app->runtime_owner == NULL)
    return COG_OK;
  cog_runtime_t *r = app->runtime_owner;
  if (r->instructions != NULL) {
    cog_result_t selected = current_snapshot(r);
    if (selected != COG_OK) return selected;
  }
  if (r->compiler == NULL)
    return COG_OK;
  cog_provider_prompt_input_t input = {0};
  if (request->max_tokens > app->opts.max_output_tokens)
    request->max_tokens = app->opts.max_output_tokens;
  input.request = *request;
  input.request.tools_json = NULL;
  input.request.tools_json_len = 0U;
  cog_result_t rc;
  if (r->instructions != NULL)
    rc = cog_instruction_prompt_view(r->instructions, &input.prompt);
  else {
    input.prompt = (cog_prompt_bundle_t){
        .catalog_generation=1U,.snapshot_id=1U,
        .model_id = request->model_id,
        .template_id = r->config.provider.prompt_template->id,
        .template_revision = r->config.provider.prompt_template->revision,
        .max_context_bytes = r->config.limits.max_context_bytes,
        .max_output_tokens = r->config.limits.max_output_tokens,
        .max_tool_rounds = r->config.limits.max_tool_rounds,
        .tools = r->config.tools.bindings,
        .tool_count = r->config.tools.binding_count};
    rc = COG_OK;
  }
  if (rc == COG_OK) {
    restrict_prompt_tools(r, &input.prompt, true);
    rc = cog_provider_prompt_compile(
        r->compiler, r->config.provider.endpoint->vtable, &input, request);
  }
  return rc;
}
cog_result_t cog_runtime_begin(cog_runtime_t *r) {
  if (r == NULL)
    return COG_ERROR_NULL_PTR;
  if (r->begun || r->shutdown || r->offline)
    return COG_ERROR_INVALID_STATE;
  cog_result_t rc = r->host==NULL ? cog_cli_execution_begin(r->app) : cog_cli_host_runtime_begin(r->host);
  if (rc == COG_OK || (r->host!=NULL && r->host->begun))
    r->begun = true;
  if(rc!=COG_OK)r->primary=rc;
  return rc;
}
cog_result_t cog_runtime_step(cog_runtime_t *r, cog_runtime_step_t *step) {
  if (r == NULL || step == NULL)
    return COG_ERROR_NULL_PTR;
  if (!r->begun || r->in_call)
    return COG_ERROR_INVALID_STATE;
  uint64_t job_deadline;
  cog_result_t job_rc=cli_runtime_job_service(r,&job_deadline);
  if(job_rc!=COG_OK){
    if(r->primary==COG_OK)r->primary=job_rc;
    (void)cog_runtime_shutdown(r);
  }
  if(r->foreground_done){
    *step=(cog_runtime_step_t){.done=r->background_execution==NULL,.next_deadline_ms=job_deadline,
      .max_wait_ms=1U,.outcome=r->primary};
    return job_rc;
  }
  cog_result_t activated = cli_runtime_activate(r);
  if (activated != COG_OK && activated != COG_ERROR_AGAIN)
    return activated;
  cog_result_t progressed = cli_runtime_instruction_progress(r);
  if (progressed != COG_OK && progressed != COG_ERROR_AGAIN) {
    r->primary = progressed;
    (void)cog_cli_app_shutdown(r->app);
  }
  r->in_call = true;
  cog_core_step_info_t info = {0};
  cog_result_t rc;
  if(r->host!=NULL) {
    cog_cli_host_runtime_step_t h;
    rc=cog_cli_host_runtime_step(r->host,&h);
    if (r->coordinated_root != NULL &&
        r->host->executors[r->host->primary_slot].local_done && !r->shutdown)
      (void)cog_runtime_shutdown(r);
    info.done=h.done;info.dispatched=h.dispatched;
    info.next_deadline_ms=h.next_deadline_ms;info.max_wait_ms=h.max_wait_ms;
  } else rc=cog_cli_execution_step(r->app,&info);
  r->in_call = false;
  if (rc != COG_OK && rc != COG_ERROR_AGAIN && r->primary == COG_OK)
    r->primary = rc;
  r->foreground_done=info.done;
  if(r->background_execution!=NULL){
    info.done=false;
    if(info.max_wait_ms>1U)info.max_wait_ms=1U;
    if(job_deadline<info.next_deadline_ms)info.next_deadline_ms=job_deadline;
  }
  *step = (cog_runtime_step_t){info.done,
                               !r->app->active && !r->shutdown,
                               r->app->headless->publication_pending,
                               info.dispatched,
                               info.next_deadline_ms,
                               info.max_wait_ms,
                               r->primary};
  return job_rc!=COG_OK?job_rc:rc;
}
cog_result_t cli_runtime_admit_event(cog_runtime_t *r, uint64_t branch,
    const cog_turn_event_t *event, uint64_t *sequence) {
  if (r->app->recovery) return COG_ERROR_INDETERMINATE;
  bool added;
  uint64_t accepted;
  cog_result_t rc = cog_store_admit_page_event(r->app->store,r->app->session,branch,event,&accepted,&added);
  if (rc != COG_OK) return rc;
  if (added) {
    rc = cog_cli_save(r->app);
    if (rc != COG_OK) { r->app->recovery = true; return rc; }
    if (branch == r->app->turn_branch) ++r->app->ready_turn_events;
  }
  *sequence = accepted;
  return COG_OK;
}

static cog_result_t submit_message(cog_runtime_t *r, const cog_message_t *message,
                                   size_t bytes, bool queue) {
  if (!r || !message)
    return COG_ERROR_NULL_PTR;
  if (!r->begun || r->shutdown || r->offline)
    return COG_ERROR_INVALID_STATE;
  if (bytes == 0U || bytes > r->config.limits.max_input_bytes)
    return COG_ERROR_LIMIT;
  if ((!r->config.session.max_turn_events && r->app->headless->publication_pending) ||
      (r->future_provider!=NULL && !r->future_selection) || r->control_change!=NULL)
    return COG_ERROR_AGAIN;
  if(r->background_id!=0U && r->app->continuation_required && !queue)return COG_ERROR_AGAIN;
  if (r->app->fork_route_pending && !r->future_selection) return COG_ERROR_UNSUPPORTED;
  if (r->config.session.max_turn_events) {
    cog_result_t paged = cli_page_idle_history(r->app);
    if (paged != COG_OK) return paged;
    if (r->app->ready_turn_events >= r->config.limits.max_queued_inputs &&
        !(r->app->continuation_required && !queue)) return COG_ERROR_OVERFLOW;
    cog_result_t preflight = cli_preflight_idle_message(r->app, message);
    if (preflight != COG_OK) return preflight;
    if (r->app->continuation_required && !queue) {
      cog_session_node_t *leaf = cog_session_active(r->app->session);
      cog_session_node_t *safe = r->app->turn_uncertain ? leaf : cog_node_parent(leaf);
      if (!safe) return COG_ERROR_INVALID_STATE;
      cog_result_t rc = cog_runtime_fork(r, cog_node_data(safe)->node_id);
      if (rc != COG_OK) return rc;
      if (r->app->fork_route_pending && !r->future_selection) return COG_ERROR_UNSUPPORTED;
    }
    uint64_t high, ordinal;
    cog_result_t rc = cog_session_turn_receipt_limits(r->app->session, &high, &ordinal);
    if (rc != COG_OK) return rc;
    if (high > ordinal) ordinal = high;
    if (ordinal == UINT64_MAX) return COG_ERROR_LIMIT;
    cog_turn_event_t event = {.kind=COG_TURN_USER, .ordinal=ordinal + 1U,
        .text=message->content, .text_bytes=message->content_len,
        .parts=message->parts, .part_count=message->part_count,
        .requested_outputs=message->requested_outputs};
    uint64_t sequence;
    return cli_runtime_admit_event(r, r->app->turn_branch, &event, &sequence);
  }
  if (r->future_selection && !r->app->continuation_required) queue = true;
  size_t used = 0U;
  for (size_t i = 0U; i < CLI_INPUTS; i++)
    if (r->app->inputs[i].used)
      used++;
  if (used >= r->config.limits.max_queued_inputs)
    return COG_ERROR_OVERFLOW;
  if (!r->app->continuation_required && (used != 0U || r->app->active)) queue = true;
  return cli_submit_message(r->app, message, queue);
}
cog_result_t cog_runtime_submit(cog_runtime_t *r, const char *text, size_t bytes, bool queue)
{
    if (!r || !text) return COG_ERROR_NULL_PTR;
    if (bytes > r->config.limits.max_input_bytes) return COG_ERROR_LIMIT;
    cog_message_t message = {.role=COG_MESSAGE_ROLE_USER, .content=text, .content_len=bytes};
    cog_result_t rc = cog_message_validate(&message);
    return rc == COG_OK ? submit_message(r, &message, bytes, queue) : rc;
}
cog_result_t cog_runtime_submit_parts(cog_runtime_t *r, const cog_message_part_t *parts,
    size_t count, uint32_t outputs, bool queue)
{
    if (!r || !parts) return COG_ERROR_NULL_PTR;
    if (!count) return COG_ERROR_INVALID_ARG;
    if (!r->begun || r->offline || r->shutdown || r->app->recovery) return COG_ERROR_INVALID_STATE;
    if (count > CLI_MEDIA_PARTS) return COG_ERROR_LIMIT;
    cog_message_t message = {.role=COG_MESSAGE_ROLE_USER, .parts=parts, .part_count=count,
        .requested_outputs=outputs};
    size_t bytes = count * sizeof(*parts);
    const size_t limit = r->config.limits.max_input_bytes;
    if (bytes > limit) return COG_ERROR_LIMIT;
    for (size_t i = 0; i < count; ++i) {
        if (parts[i].text_len > limit - bytes) return COG_ERROR_LIMIT;
        bytes += parts[i].text_len;
    }
    cog_result_t rc = cog_message_validate(&message);
    if (rc != COG_OK) return rc;
    for (size_t i = 0; i < count; ++i) {
        if (parts[i].kind == COG_PART_TEXT) continue;
        size_t length = strlen(parts[i].asset_id) + strlen(parts[i].mime_type);
        if (length > limit - bytes) return COG_ERROR_LIMIT;
        bytes += length;
    }
    rc = cli_media_check(r->app, &message);
    return rc == COG_OK ? submit_message(r, &message, bytes, queue) : rc;
}
cog_result_t cog_runtime_cancel(cog_runtime_t *r) {
  if (r == NULL)
    return COG_ERROR_NULL_PTR;
  return !r->begun || r->offline ? COG_ERROR_INVALID_STATE
                                 : cog_cli_app_cancel(r->app);
}
cog_result_t cog_runtime_shutdown(cog_runtime_t *r) {
  if (r == NULL)
    return COG_ERROR_NULL_PTR;
  r->shutdown = true;
  if(r->host!=NULL)return cog_cli_host_runtime_request_shutdown(r->host);
  return r->begun ? cog_cli_app_shutdown(r->app) : COG_OK;
}
cog_result_t cog_runtime_view(const cog_runtime_t *owner,
                              cog_runtime_view_t *view) {
  if (owner == NULL || view == NULL)
    return COG_ERROR_NULL_PTR;
  cog_runtime_t *r = (cog_runtime_t *)owner;
  if (r->view.serial != 0U && r->view.serial != r->acknowledged) {
    *view = r->view;
    return COG_OK;
  }
  if(r->offline && r->app->recovery_write_failed)return COG_ERROR_INDETERMINATE;
  cog_cli_display_snapshot_t old;
  uint64_t serial = 0U;
  cog_result_t rc = r->offline
                        ? cog_cli_app_display_snapshot(r->app, &old)
                        : cog_cli_execution_copy_view(r->app, &serial, &old);
  if (rc != COG_OK)
    return rc;
  if (r->offline) cli_media_capture_view(r->app, &old);
  if (r->pending_view.result != COG_OK) return r->pending_view.result;
  cog_instruction_manifest_t manifest = {0};
  if (r->instructions != NULL) {
    rc = cog_instruction_snapshot_view(r->instructions, &manifest);
    if (rc != COG_OK)
      return rc;
  }
  cli_media_view_t previous = r->held_view;
  r->held_view = r->pending_view;
  r->pending_view = previous;
  r->view = (cog_runtime_view_t){
      .serial = r->offline ? r->app->display_sequence + 1U : serial,
      .active_generation = r->app->configuration_generation,
      .published_generation = r->future_provider == NULL
                                  ? r->app->configuration_generation
                                  : r->future.endpoint->generation,
      .instruction_catalog_generation = manifest.catalog_generation,
      .instruction_snapshot_id = manifest.snapshot_id,
      .selection_error = r->selection_error,
      .session_id = r->held_view.session_id,
      .working_directory = r->config.session.working_directory,
      .items = r->held_view.items,
      .item_count = old.item_count,
      .outcome = r->primary,
      .continuation_required = r->app->continuation_required};
  if(r->offline){
    rc=cli_runtime_job_view_copy(r);
    if(rc!=COG_OK){r->view.serial=0U;return rc;}
  }
  if (r->app->headless != NULL && r->app->headless->policy_pending) {
    const cog_message_tool_call_t *call =
        &r->app->call_views[r->app->tool_index];
    size_t id_bytes = strlen(call->id) + 1U;
    size_t name_bytes = strlen(call->name) + 1U;
    if (id_bytes > CLI_ID_BYTES || name_bytes > CLI_ID_BYTES ||
        call->arguments_len > CLI_ARGUMENT_BYTES) return COG_ERROR_LIMIT;
    memcpy(r->policy_storage, call->id, id_bytes);
    memcpy(r->policy_storage + CLI_ID_BYTES, call->name, name_bytes);
    memcpy(r->policy_storage + CLI_ID_BYTES + CLI_ID_BYTES,
           call->arguments, call->arguments_len);
    r->policy =
        (cog_runtime_policy_t){r->app->headless->prompt_serial,
                               cog_node_data(r->app->assistant)->node_id,
                               r->app->configuration_generation,
                               manifest.catalog_generation,
                               manifest.snapshot_id,
                               r->app->headless->policy.deadline_ms,
                               r->policy_storage,
                               r->policy_storage + CLI_ID_BYTES,
                               r->policy_storage + CLI_ID_BYTES + CLI_ID_BYTES,
                               call->arguments_len};
    r->view.policy = &r->policy;
  }
  *view = r->view;
  return COG_OK;
}
cog_result_t cog_runtime_ack(cog_runtime_t *r, uint64_t serial) {
  if (r == NULL)
    return COG_ERROR_NULL_PTR;
  if (serial == 0U)
    return COG_ERROR_INVALID_STATE;
  if (serial == r->acknowledged)
    return COG_OK;
  cog_result_t rc =
      r->offline ? (serial == r->view.serial ? COG_OK : COG_ERROR_INVALID_STATE)
                 : cog_cli_execution_commit_view(r->app, serial,
                                                 r->app->generation, serial);
  if (rc == COG_OK)
    r->acknowledged = serial;
  return rc;
}
cog_result_t cog_runtime_answer(cog_runtime_t *r,
                                const cog_runtime_policy_t *policy,
                                bool allow) {
  if (r == NULL || policy == NULL)
    return COG_ERROR_NULL_PTR;
  const cog_runtime_policy_t *p = &r->policy;
  if (!r->begun || r->view.policy == NULL ||
      r->acknowledged != r->view.serial || p->serial != policy->serial ||
      p->assistant_node_id != policy->assistant_node_id ||
      p->configuration_generation != policy->configuration_generation ||
      p->instruction_catalog_generation !=
          policy->instruction_catalog_generation ||
      p->instruction_snapshot_id != policy->instruction_snapshot_id ||
      p->deadline_ms != policy->deadline_ms || policy->call_id == NULL ||
      policy->tool_name == NULL || policy->arguments == NULL ||
      p->argument_bytes != policy->argument_bytes ||
      strcmp(p->call_id, policy->call_id) != 0 ||
      strcmp(p->tool_name, policy->tool_name) != 0 ||
      memcmp(p->arguments, policy->arguments, p->argument_bytes) != 0)
    return COG_ERROR_INVALID_STATE;
  cog_cli_command_t command = {.kind = COG_CLI_COMMAND_POLICY, .nonce=p->serial,
                               .observed_generation=r->app->generation,
                               .observed_sequence=r->acknowledged,
                               .node_id = p->assistant_node_id,
                               .call_ordinal = (uint16_t)r->app->tool_index,
                               .target_session_id =
                                   cog_session_id(r->app->session),
                               .decision = allow ? 2U : 1U};
  return cog_cli_execution_apply_command(
      r->app, &command, r->app->headless->expected_owner, p->serial);
}
static cog_result_t select_branch(cog_runtime_t *r, uint64_t node_id, bool resume) {
  if (r == NULL)
    return COG_ERROR_NULL_PTR;
  if (r->background_id!=0U || (r->app->headless != NULL && r->app->headless->publication_pending) ||
      r->future_provider!=NULL || r->control_change!=NULL || r->instruction_job!=NULL)
    return COG_ERROR_AGAIN;
  /* Keep the only anchor for an admitted first input until it is committed. */
  if (r->app->fork_parent && r->app->ready_turn_events) return COG_ERROR_AGAIN;
  if (resume) {
    cog_session_snapshot_t state;
    uint64_t branch;
    cog_result_t check = cog_session_snapshot_view(r->app->session, &state);
    if (check == COG_OK) check = cog_session_suspended_branch(&state, node_id, &branch);
    if (check != COG_OK) return check;
  }
  cog_result_t rc = cog_cli_app_fork(r->app, node_id);
  if (rc == COG_OK && r->config.session.max_turn_events) {
    cog_session_snapshot_t branch;
    rc = cog_session_snapshot_view(r->app->session, &branch);
    /* An archived fork installs its new branch in the page transaction. */
    const bool restored = rc == COG_OK && !resume && branch.turn_fork_node_id == node_id &&
        branch.turn_branch_id != r->app->turn_branch;
    if (rc == COG_OK && !restored) {
      rc = resume ? cog_session_resume_turn_branch(r->app->session, r->app->fork_parent) :
          cog_session_select_turn_fork(r->app->session, r->app->fork_parent);
      if (rc == COG_OK) rc = cog_cli_save(r->app);
    }
    if (rc != COG_OK) { r->app->recovery = true; return rc; }
    cog_session_snapshot_t state;
    rc = cog_session_snapshot_view(r->app->session, &state);
    if (rc != COG_OK) return rc;
    r->app->turn_branch = state.turn_branch_id;
    r->app->ready_turn_events = 0;
    for (size_t i = 0; i < state.turn_event_count; ++i)
      if (!state.turn_events[i].node_id && state.turn_events[i].branch_id == state.turn_branch_id)
        ++r->app->ready_turn_events;
    r->app->turn_prepared = r->app->turn_uncertain = false;
    r->app->continuation_required = false;
  }
  if (rc == COG_OK && r->instructions != NULL) {
    /* The new branch may already be durable. Only its validated route can
       authorize input, even if loading its snapshot exceeds a runtime cap. */
    r->app->fork_route_pending = true;
    rc = current_snapshot(r);
    cog_instruction_manifest_t manifest;
    if (rc == COG_OK) rc = cog_instruction_snapshot_view(r->instructions, &manifest);
    if (rc == COG_OK) {
      r->app->fork_route_pending = (manifest.provider_connection &&
          strcmp(manifest.provider_connection, r->config.provider.endpoint->name)) ||
          strcmp(manifest.model_id, r->config.provider.model_id) ||
          !r->config.provider.prompt_template ||
          strcmp(manifest.template_id, r->config.provider.prompt_template->id) ||
          manifest.template_revision != r->config.provider.prompt_template->revision;
    }
  }
  return rc;
}
cog_result_t cog_runtime_fork(cog_runtime_t *r, uint64_t node_id) {
  return select_branch(r, node_id, false);
}
cog_result_t cog_runtime_resume_branch(cog_runtime_t *r, uint64_t node_id) {
  return select_branch(r, node_id, true);
}
cog_result_t cog_runtime_set_disabled_tools(cog_runtime_t *r,
    const cog_tool_t *const *tools, size_t count) {
  if (!r || (count != 0U && !tools))
    return COG_ERROR_NULL_PTR;
  if (r->offline || r->shutdown || r->foreground_done || r->app->recovery)
    return COG_ERROR_INVALID_STATE;
  if (!r->config.mutable_tool_availability || r->config.workers != NULL)
    return COG_ERROR_UNSUPPORTED;
  cog_cli_app_t *app = r->app;
  if (r->in_call || r->future_provider || r->control_change || r->instruction_job)
    return COG_ERROR_AGAIN;
  if (r->begun) {
    if (app->active || app->event_queued || app->resuming_policy || app->execution ||
        app->headless->publication_pending || app->headless->policy_pending)
      return COG_ERROR_AGAIN;
    for (size_t i = 0U; i < CLI_INPUTS; i++) {
      if (app->inputs[i].used)
        return COG_ERROR_AGAIN;
    }
  }
  if (count > r->config.tools.binding_count)
    return COG_ERROR_INVALID_ARG;
  for (size_t i = 0U; i < count; i++) {
    size_t j = 0U;
    while (j < r->config.tools.binding_count && r->bindings[j].descriptor != tools[i])
      j++;
    if (j == r->config.tools.binding_count)
      return COG_ERROR_INVALID_ARG;
    for (j = 0U; j < i; j++) {
      if (tools[j] == tools[i])
        return COG_ERROR_INVALID_ARG;
    }
  }
  if (count == 0U && r->disabled_tool_count == 0U)
    return COG_OK;
  char *previous = app->tools_json;
  app->tools_json = r->tools_json_scratch;
  cog_result_t rc = cli_runtime_tools_json(app, tools, count);
  if (rc != COG_OK) {
    app->tools_json = previous;
    return rc;
  }
  r->tools_json_scratch = previous;
  if (count != 0U)
    memcpy(r->disabled_tools, tools, count * sizeof(*tools));
  r->disabled_tool_count = count;
  return COG_OK;
}
cog_result_t cog_runtime_reconcile(cog_runtime_t *r, uint64_t node_id,
                                   const char *call_id,
                                   cog_tool_execution_state_t outcome,
                                   const char *evidence, size_t bytes) {
  if (r == NULL)
    return COG_ERROR_NULL_PTR;
  return cog_cli_app_reconcile(r->app, node_id, call_id, outcome, evidence,
                               bytes);
}
cog_result_t cog_runtime_close(cog_runtime_t **owner, cog_result_t primary) {
  if (owner == NULL)
    return COG_ERROR_NULL_PTR;
  cog_runtime_t *r = *owner;
  if (r == NULL)
    return primary;
  if(r->background_execution!=NULL)return COG_ERROR_INVALID_STATE;
  if(r->host!=NULL) {
    cog_result_t closed=cog_cli_host_runtime_close(&r->host,primary);
    if(r->host!=NULL)return closed;
    r->app=NULL;
    if(primary==COG_OK)primary=closed;
  }
  if (r->app != NULL) {
    cog_result_t rc = r->app->headless != NULL
                          ? cog_cli_execution_close(&r->app, primary)
                          : cli_app_dispose(&r->app, primary);
    if (r->app != NULL)
      return rc;
    if (primary == COG_OK)
      primary = rc;
  }
  cog_result_t future_cleanup = cog_provider_disconnect(r->future_provider);
  if (primary == COG_OK)
    primary = future_cleanup;
  cog_cli_configuration_free(r->future_configuration);
  cog_cli_configuration_free(r->coordinated_root);
  cog_provider_prompt_compiler_free(r->future_compiler);
  cog_runtime_instruction_change_free(&r->future_instructions);
  for (size_t i = 0U; i < CLI_CALLS; i++)
    cog_instruction_snapshot_free(r->child_snapshots[i]);
  cog_result_t instruction_cleanup = cli_runtime_instruction_dispose(r);
  if (primary == COG_OK)
    primary = instruction_cleanup;
  free(r->json_storage);
  free(r->policy_storage);
  if (!r->snapshots_loaded)
    cog_instruction_snapshot_free(r->instructions);
  cog_instruction_snapshot_free(r->resume_snapshot);
  for (size_t i = 0U; i < r->snapshot_count; i++)
    cog_instruction_snapshot_free(r->snapshots[i].snapshot);
  free(r->snapshots);
  cog_provider_prompt_compiler_free(r->compiler);
  cog_result_t rc = cog_instruction_source_reader_free(r->reader);
  if (primary == COG_OK)
    primary = rc;
  cog_toolkit_validator_free(r->validator);
  free(r->background_output);
  free(r->offline_jobs);
  free(r->offline_outcomes);
  free(r->offline_job_bytes);
  free(r->scope_bindings);
  free(r->scope_strings);
  free(r->bindings);
  free(r->disabled_tools);
  free(r->prompt_bindings);
  free(r->tools_json_scratch);
  free(r->pending_view.items);
  free(r->pending_view.storage);
  free(r->held_view.items);
  free(r->held_view.storage);
  free(r);
  *owner = NULL;
  return primary;
}

static cog_result_t encode_owned(const cog_instruction_snapshot_t *snapshot,
                                 size_t limit, unsigned char **out,
                                 size_t *bytes) {
  cog_instruction_manifest_t m;
  cog_result_t rc = cog_instruction_snapshot_view(snapshot, &m);
  if (rc != COG_OK)
    return rc;
  size_t needed = 0U;
  rc = cog_instruction_manifest_encode(&m, NULL, 0U, &needed);
  if (rc != COG_OK && rc != COG_ERROR_OVERFLOW)
    return rc;
  if (needed > limit)
    return COG_ERROR_LIMIT;
  unsigned char *p = malloc(needed == 0U ? 1U : needed);
  if (p == NULL)
    return COG_ERROR_NOMEM;
  rc = cog_instruction_manifest_encode(&m, p, needed, &needed);
  if (rc != COG_OK) {
    free(p);
    return rc;
  }
  *out = p;
  *bytes = needed;
  return COG_OK;
}
static cog_result_t context_capacity(const cog_runtime_t *r,
    const cog_session_snapshot_t *state, size_t count) {
  size_t used = 0U, records = 0U;
  for(size_t i=0U;i<state->context_count;i++) {
    if (!strcmp(state->contexts[i].namespace_id, COG_SUMMARY_NAMESPACE) ||
        !strcmp(state->contexts[i].namespace_id, COG_PAGE_RECEIPT_NAMESPACE)) continue;
    ++records;
    size_t name_bytes=strlen(state->contexts[i].namespace_id)+1U;
    if(name_bytes>SIZE_MAX-used || state->contexts[i].data_bytes>SIZE_MAX-used-name_bytes)
      return COG_ERROR_LIMIT;
    used+=name_bytes+state->contexts[i].data_bytes;
  }
  size_t name_bytes=sizeof(COG_INSTRUCTION_CONTEXT_NAMESPACE);
  if(records>=r->config.session.max_contexts ||
      state->context_binding_count>=r->config.session.max_context_bindings ||
      used>r->config.session.max_context_bytes ||
      name_bytes>r->config.session.max_context_bytes-used ||
      count>r->config.session.max_context_bytes-used-name_bytes)
    return COG_ERROR_LIMIT;
  return COG_OK;
}
static cog_result_t install_encoded(cog_runtime_t *r,
                                    const unsigned char *bytes, size_t count) {
  cog_session_snapshot_t state;
  cog_result_t rc = cog_session_snapshot_view(r->app->session, &state);
  if (rc != COG_OK)
    return rc;
  if (state.context_high_water == UINT64_MAX ||
      state.context_binding_high_water == UINT64_MAX)
    return COG_ERROR_LIMIT;
  rc = context_capacity(r, &state, count);
  if (rc != COG_OK) return rc;
  cog_session_context_t context = {
      state.context_high_water + 1U, COG_INSTRUCTION_CONTEXT_NAMESPACE,
      COG_INSTRUCTION_CONTEXT_FORMAT, bytes, count};
  cog_session_context_binding_t binding = {
      state.context_binding_high_water + 1U, state.selected_context_binding_id,
      state.turn_fork_node_id ? state.turn_fork_node_id : state.active_node_id, context.context_id};
  rc = cog_session_context_add(r->app->session, &context);
  if (rc == COG_OK)
    rc = cog_session_context_publish(r->app->session, &binding);
  if (rc != COG_OK) {
    r->app->recovery = true;
    return rc;
  }
  rc = cog_cli_save(r->app);
  if (rc != COG_OK)
    r->app->recovery = true;
  return rc;
}
static cog_result_t snapshot_restriction(const cog_runtime_t *r,
    const cog_instruction_snapshot_t *candidate, bool resolved_scope) {
  if(r->instructions==NULL)return COG_OK;
  cog_instruction_manifest_t old,next;
  cog_result_t rc=cog_instruction_snapshot_view(r->instructions,&old);
  if(rc==COG_OK)rc=cog_instruction_snapshot_view(candidate,&next);
  if(rc!=COG_OK)return rc;
  if(strcmp(old.workspace_root_id,next.workspace_root_id)!=0 ||
      next.max_context_bytes>old.max_context_bytes || next.max_output_tokens>old.max_output_tokens ||
      next.max_tool_rounds>old.max_tool_rounds)return COG_ERROR_DENIED;
  for(size_t i=0U;i<next.tool_count;i++) {
    bool allowed=false;
    for(size_t j=0U;j<old.tool_count;j++)
      if(strcmp(next.tools[i].name,old.tools[j].name)==0 && next.tools[i].policy>=old.tools[j].policy)allowed=true;
    if(!allowed)return COG_ERROR_DENIED;
  }
  for(size_t i=0U;i<next.source_count;i++) {
    /* A workspace may have its first AGENTS.md below the startup directory.
     * Only a scope resolved through the runtime reader can introduce it. */
    bool allowed=resolved_scope && next.sources[i].kind==COG_INSTRUCTION_AGENTS &&
        strcmp(next.sources[i].root_id,old.workspace_root_id)==0;
    for(size_t j=0U;j<old.source_count;j++)
      if(strcmp(next.sources[i].root_id,old.sources[j].root_id)==0)allowed=true;
    if(!allowed)return COG_ERROR_DENIED;
  }
  return COG_OK;
}
cog_result_t
cog_runtime_instruction_prepare(cog_runtime_instruction_change_t **out,
                                cog_runtime_t *r,
                                const cog_instruction_snapshot_t *snapshot) {
  return cli_runtime_instruction_prepare(out, r, snapshot, false);
}

cog_result_t cli_runtime_instruction_prepare(cog_runtime_instruction_change_t **out,
    cog_runtime_t *r, const cog_instruction_snapshot_t *snapshot, bool resolved_scope) {
  if (out == NULL)
    return COG_ERROR_NULL_PTR;
  *out = NULL;
  if (r == NULL || snapshot == NULL)
    return COG_ERROR_NULL_PTR;
  if (r->offline || r->shutdown || r->app->recovery ||
      r->config.instruction_mode == COG_RUNTIME_INSTRUCTIONS_DISABLED)
    return COG_ERROR_INVALID_STATE;
  cog_instruction_manifest_t m;
  cog_result_t rc = cog_instruction_snapshot_view(snapshot, &m);
  if (rc != COG_OK)
    return rc;
  rc=snapshot_restriction(r,snapshot,resolved_scope);
  if(rc!=COG_OK)return rc;
  if (m.snapshot_id <= r->snapshot_high_water)
    return COG_ERROR_INVALID_ARG;
  if (r->snapshot_count == r->snapshot_capacity ||
      m.max_context_bytes > r->config.limits.max_context_bytes ||
      m.max_output_tokens > r->config.limits.max_output_tokens ||
      m.max_tool_rounds > r->config.limits.max_tool_rounds)
    return COG_ERROR_LIMIT;
  if (strcmp(m.model_id, r->app->opts.model_id) != 0 ||
      strcmp(m.template_id, r->config.provider.prompt_template->id) != 0 ||
      m.template_revision != r->config.provider.prompt_template->revision)
    return COG_ERROR_UNSUPPORTED;
  cog_runtime_instruction_change_t *c = calloc(1U, sizeof(*c));
  if (c == NULL)
    return COG_ERROR_NOMEM;
  rc = clone_snapshot(snapshot, &r->config, &c->snapshot);
  if (rc == COG_OK)
    rc = encode_owned(c->snapshot, r->config.limits.max_instruction_bytes,
                      &c->encoded, &c->encoded_bytes);
  if (rc == COG_OK) {
    size_t count = 0U;
    bool pending=r->app->assistant!=NULL && r->app->call_count!=0U;
    if(pending) {
      for(cog_session_node_t *node=cog_session_active(r->app->session);node!=NULL;node=cog_node_parent(node))
        if(++count>CLI_NODES){rc=COG_ERROR_LIMIT;break;}
      if(rc==COG_OK) {
        size_t at=count;
        for(cog_session_node_t *node=cog_session_active(r->app->session);node!=NULL;node=cog_node_parent(node))
          r->app->history[--at]=*cog_node_data(node)->message;
      }
    } else rc=cog_session_copy_history(r->app->session,NULL,r->app->history,CLI_NODES,&count);
    if (rc == COG_OK) rc = cli_summary_for_check(r->app, NULL, &count, false);
    cog_provider_prompt_input_t input = {0};
    input.request = (cog_provider_request_t){
        .model_id = r->app->opts.model_id, .messages = r->app->history,
        .message_count = count, .stream = true,
        .max_tokens = m.max_output_tokens,
        .configuration_generation = r->app->configuration_generation};
    if (rc == COG_OK) rc = cli_media_request(r->app, &input.request);
    if (rc == COG_OK) rc = cog_instruction_prompt_view(c->snapshot, &input.prompt);
    cog_provider_request_t compiled;
    if (rc == COG_OK) restrict_prompt_tools(r, &input.prompt, true);
    if (rc == COG_OK) rc = cog_provider_prompt_compile(r->compiler,
        r->config.provider.endpoint->vtable, &input, &compiled);
    if (rc == COG_OK) rc = cog_provider_preflight(r->app->provider, &compiled,
        r->app->assistant != NULL && r->app->call_count != 0U
            ? COG_PROVIDER_PREFLIGHT_PENDING_TOOLS : COG_PROVIDER_PREFLIGHT_COMPLETE);
  }
  cog_session_snapshot_t state;
  if (rc == COG_OK)
    rc = cog_session_snapshot_view(r->app->session, &state);
  if (rc == COG_OK) rc = context_capacity(r, &state, c->encoded_bytes);
  if (rc != COG_OK) {
    cog_runtime_instruction_change_free(&c);
    return rc;
  }
  c->runtime = r;
  c->expected_node = state.active_node_id;
  c->expected_binding = state.selected_context_binding_id;
  c->expected_generation = r->app->configuration_generation;
  r->snapshot_high_water = m.snapshot_id;
  *out = c;
  return COG_OK;
}
cog_result_t
cog_runtime_instruction_publish(cog_runtime_t *r,
                                cog_runtime_instruction_change_t **owner) {
  if (r == NULL || owner == NULL || *owner == NULL)
    return COG_ERROR_NULL_PTR;
  cog_runtime_instruction_change_t *c = *owner;
  if (c->runtime != r || r->offline || r->app->recovery || r->shutdown)
    return COG_ERROR_INVALID_STATE;
  if (r->background_id != 0U || r->app->active || r->app->provider_active || r->app->execution != NULL ||
      r->app->headless->publication_pending || r->future_provider!=NULL)
    return COG_ERROR_AGAIN;
  cog_session_snapshot_t state;
  cog_result_t rc = cog_session_snapshot_view(r->app->session, &state);
  if (rc != COG_OK)
    return rc;
  if (state.active_node_id != c->expected_node ||
      state.selected_context_binding_id != c->expected_binding ||
      r->app->configuration_generation != c->expected_generation)
    return COG_ERROR_INVALID_STATE;
  rc = install_encoded(r, c->encoded, c->encoded_bytes);
  if (rc != COG_OK)
    return rc;
  rc = cli_runtime_cache_publish(r, &c->snapshot);
  if (rc != COG_OK) {
    r->app->recovery = true;
    return rc;
  }
  cog_state_t next;
  rc = cli_execution_barrier(r->app, CLI_AFTER_CONTROL, CLI_IDLE, &next);
  if (rc != COG_OK) {
    r->app->recovery = true;
    return rc;
  }
  return cog_runtime_instruction_change_free(owner);
}
cog_result_t
cog_runtime_instruction_change_free(cog_runtime_instruction_change_t **owner) {
  if (owner == NULL)
    return COG_ERROR_NULL_PTR;
  cog_runtime_instruction_change_t *c = *owner;
  if (c == NULL)
    return COG_OK;
  cog_instruction_snapshot_free(c->snapshot);
  if (c->encoded != NULL) {
    volatile unsigned char *p = c->encoded;
    for (size_t i = 0U; i < c->encoded_bytes; i++)
      p[i] = 0U;
    free(c->encoded);
  }
  free(c);
  *owner = NULL;
  return COG_OK;
}
static cog_result_t preflight_selected(cog_runtime_t *r, const cog_runtime_provider_config_t *provider,
    cog_provider_t *connected, cog_provider_prompt_compiler_t *compiler, const cog_instruction_snapshot_t *source, bool minimal) {
    cog_result_t rc = COG_OK;
    size_t count = 0U;
    cog_session_node_t *selected=r->app->fork_parent!=NULL ? r->app->fork_parent : cog_session_active(r->app->session);
    for(cog_session_node_t *node=selected;node!=NULL;node=cog_node_parent(node))
      if(++count>CLI_NODES){rc=COG_ERROR_LIMIT;break;}
    size_t missing=0U;
    if(rc==COG_OK) {
      size_t at=count;
      for(cog_session_node_t *node=selected;node!=NULL;node=cog_node_parent(node))
        r->app->history[--at]=*cog_node_data(node)->message;
      for(size_t i=0U;i<count;i++) {
        const cog_message_t *message=&r->app->history[i];
        if(message->role==COG_MESSAGE_ROLE_ASSISTANT)missing=message->tool_call_count;
        else if(message->role==COG_MESSAGE_ROLE_TOOL && missing!=0U)missing--;
      }
    }
    char (*names)[COG_TURN_EVENT_NAME_BYTES] = NULL;
    if (rc == COG_OK && !missing && r->config.session.max_turn_events) {
      cog_session_snapshot_t state;
      rc = cog_session_snapshot_view(r->app->session, &state);
      size_t ready = 0;
      if (rc == COG_OK && !state.turn_request_node_id) {
        for (size_t i = 0; i < state.turn_event_count; ++i) {
          const cog_turn_admission_t *row = &state.turn_events[i];
          if (row->branch_id == r->app->turn_branch && !row->node_id) ++ready;
        }
        if (ready > CLI_NODES - count) rc = COG_ERROR_LIMIT;
        else if (ready && !(names = calloc(ready, sizeof(*names)))) rc = COG_ERROR_NOMEM;
        for (size_t i = 0, at = 0; rc == COG_OK && i < state.turn_event_count; ++i) {
          const cog_turn_admission_t *row = &state.turn_events[i];
          if (row->branch_id != r->app->turn_branch || row->node_id) continue;
          rc = cog_turn_event_message(&row->event, names[at++], &r->app->history[count++]);
        }
      }
    }
    if (rc == COG_OK) rc = cli_summary_for_check(r->app, selected, &count, minimal);
    cog_provider_request_t request = {
        .model_id = provider->model_id,
        .messages = r->app->history,
        .message_count = count,
        .stream = true,
        .max_tokens = r->config.limits.max_output_tokens,
        .configuration_generation = provider->endpoint->generation};
    if (rc == COG_OK) rc = cli_media_request_for(r->app, provider->endpoint, &request);
    if (rc == COG_OK && compiler != NULL) {
      cog_provider_prompt_input_t input = {0};
      input.request = request;
      if (source != NULL)
        rc = cog_instruction_prompt_view(source, &input.prompt);
      else
        input.prompt = (cog_prompt_bundle_t){
            .catalog_generation=1U,.snapshot_id=1U,
            .model_id = provider->model_id,
            .template_id = provider->prompt_template->id,
            .template_revision = provider->prompt_template->revision,
            .max_context_bytes = r->config.limits.max_context_bytes,
            .max_output_tokens = r->config.limits.max_output_tokens,
            .max_tool_rounds = r->config.limits.max_tool_rounds,
            .tools = r->bindings,
            .tool_count = r->config.tools.binding_count};
      if(rc==COG_OK && input.request.max_tokens>input.prompt.max_output_tokens)
        input.request.max_tokens=input.prompt.max_output_tokens;
      if (rc == COG_OK) restrict_prompt_tools(r, &input.prompt, true);
      if (rc == COG_OK)
        rc = cog_provider_prompt_compile(compiler, provider->endpoint->vtable,
                                         &input, &request);
    }
    if (rc == COG_OK)
      rc = cog_provider_preflight(connected, &request,
                                  missing!=0U ? COG_PROVIDER_PREFLIGHT_PENDING_TOOLS : COG_PROVIDER_PREFLIGHT_COMPLETE);
    free(names);
    return rc;
}

static cog_result_t preflight_provider(cog_runtime_t *r, const cog_runtime_provider_config_t *provider,
    cog_provider_t *connected, cog_provider_prompt_compiler_t *compiler, const cog_instruction_snapshot_t *source)
{
    cog_result_t rc = preflight_selected(r, provider, connected, compiler, source, false);
    return rc == COG_ERROR_LIMIT ? preflight_selected(r, provider, connected, compiler, source, true) : rc;
}

static cog_result_t
prepare_provider(cog_runtime_t *r,
                   const cog_runtime_provider_config_t *provider,
                   const cog_instruction_snapshot_t *instructions, bool allow_running_job, bool operator_selection) {
  if (r == NULL || provider == NULL || provider->endpoint == NULL ||
      provider->model_id == NULL)
    return COG_ERROR_NULL_PTR;
  if (r->offline || r->shutdown || r->app->recovery)
    return COG_ERROR_INVALID_STATE;
  bool replacing = allow_running_job && r->future_selection && r->future_provider;
  if ((!allow_running_job && r->background_id!=0U) || (r->future_provider && !replacing))
    return COG_ERROR_AGAIN;
  if (provider->endpoint->generation <= (replacing ? r->future.endpoint->generation :
                                            r->app->configuration_generation))
    return COG_ERROR_INVALID_ARG;
  if (r->reload_attempts >= 64U)
    return COG_ERROR_LIMIT;
  r->reload_attempts++;
  cog_runtime_config_t candidate = r->config;
  candidate.provider = *provider;
  cog_instruction_snapshot_t *snapshot = NULL;
  cog_runtime_instruction_change_t *change = NULL;
  cog_cli_configuration_t *configuration = NULL;
  cog_provider_t *connected = NULL;
  cog_provider_prompt_compiler_t *compiler = NULL;
  cog_result_t rc = COG_OK;
  if (r->config.instruction_mode == COG_RUNTIME_INSTRUCTIONS_DISABLED &&
      instructions != NULL)
    return COG_ERROR_INVALID_ARG;
  if (r->instructions != NULL) {
    const cog_instruction_snapshot_t *source =
        instructions == NULL ? r->instructions : instructions;
    rc = clone_snapshot(source, &candidate, &snapshot);
    cog_instruction_manifest_t m;
    if (rc == COG_OK)
      rc = cog_instruction_snapshot_view(snapshot, &m);
    if (rc == COG_OK &&
        (strcmp(m.model_id, provider->model_id) != 0 ||
         provider->prompt_template == NULL ||
         strcmp(m.template_id, provider->prompt_template->id) != 0 ||
         m.template_revision != provider->prompt_template->revision))
      rc = COG_ERROR_UNSUPPORTED;
    if (rc == COG_OK && instructions != NULL) {
      if (m.snapshot_id <= r->snapshot_high_water)
        rc = COG_ERROR_INVALID_ARG;
      else {
        change = calloc(1U, sizeof(*change));
        if (change == NULL)
          rc = COG_ERROR_NOMEM;
        else {
          change->snapshot = snapshot;
          snapshot = NULL;
          change->runtime = r;
          rc = encode_owned(change->snapshot,
                            r->config.limits.max_instruction_bytes,
                            &change->encoded, &change->encoded_bytes);
        }
      }
    }
  }
  if (rc == COG_OK && change != NULL) {
    cog_session_snapshot_t state;
    rc = cog_session_snapshot_view(r->app->session, &state);
    if (rc == COG_OK) rc = context_capacity(r, &state, change->encoded_bytes);
    if (rc == COG_OK && r->snapshot_count >= r->snapshot_capacity) rc = COG_ERROR_LIMIT;
  }
  if(rc==COG_OK && !operator_selection && (change!=NULL || snapshot!=NULL))
    rc=snapshot_restriction(r,change!=NULL ? change->snapshot : snapshot,false);
  if (rc == COG_OK)
    rc = cli_configuration_runtime_new(&configuration, &candidate);
  /* A local coordinator has no worker configuration to supply these paths.
   * Retain the already admitted workspace when replacing its provider. */
  if (rc == COG_OK && r->host && !candidate.workers && r->host->canonical_workspace)
    rc = cli_configuration_runtime_paths(configuration, r->host->canonical_workspace,
                                         r->host->canonical_store);
  if (rc == COG_OK && provider->prompt_template != NULL)
    rc = cog_provider_prompt_compiler_new(&compiler, provider->prompt_template,
                                          &provider->compiler_limits);
  if (rc == COG_OK)
    rc = cli_connect_provider(configuration, provider->endpoint, &connected);
  if (rc == COG_OK)
    rc = preflight_provider(r, provider, connected, compiler, change ? change->snapshot : snapshot);
  if(rc==COG_OK && r->host!=NULL)
    rc=cli_host_prepare_reload(r->host,configuration,
        change!=NULL ? change->snapshot : snapshot,provider->endpoint->generation);
  cog_instruction_snapshot_free(snapshot);
  if (rc != COG_OK) {
    cog_result_t cleanup = cog_provider_disconnect(connected);
    cog_cli_configuration_free(configuration);
    cog_provider_prompt_compiler_free(compiler);
    cog_runtime_instruction_change_free(&change);
    if (cleanup != COG_OK) {
      r->app->recovery = true;
      r->primary = cleanup;
    }
    return rc;
  }
  if (change != NULL) {
    cog_instruction_manifest_t m;
    rc = cog_instruction_snapshot_view(change->snapshot, &m);
    if (rc != COG_OK)
      return rc;
    r->snapshot_high_water = m.snapshot_id;
  }
  if (replacing) {
    cog_result_t closed = cog_provider_disconnect(r->future_provider);
    cog_cli_configuration_free(r->future_configuration);
    cog_provider_prompt_compiler_free(r->future_compiler);
    cog_runtime_instruction_change_free(&r->future_instructions);
    if (closed != COG_OK) { r->app->recovery = true; r->primary = closed; }
  }
  r->future = *provider;
  r->future.model_id = cog_cli_configuration_options(configuration)->model_id;
  r->future_provider = connected;
  r->selection_error = COG_OK;
  r->future_selection = allow_running_job;
  r->selection_base = r->instructions;
  r->future_configuration = configuration;
  r->future_compiler = compiler;
  r->future_instructions = change;
  return COG_OK;
}
cog_result_t cog_runtime_reload(cog_runtime_t *r,
    const cog_runtime_provider_config_t *provider, const cog_instruction_snapshot_t *instructions) {
  return prepare_provider(r, provider, instructions, false, false);
}

/* A local operator chooses new committed sources for the root. The candidate
 * remains subject to the host's policy bindings, durable history preflight,
 * budgets and idle barrier. Child/agent reloads retain source narrowing. */
cog_result_t cli_runtime_operator_selection(cog_runtime_t *r, const cog_runtime_provider_config_t *provider,
    const cog_instruction_snapshot_t *instructions, const cog_runtime_limits_t *limits)
{
  if (!r || !r->host || !r->host->fixed.project || !r->instructions || !instructions)
    return COG_ERROR_UNSUPPORTED;
  if (r->app->active || r->app->provider_active || r->app->execution || r->app->continuation_required ||
      r->app->headless->publication_pending || r->background_id || r->instruction_job ||
      r->source_lease || r->control_change) return COG_ERROR_AGAIN;
  cog_runtime_limits_t old = r->config.limits;
  r->config.limits = *limits;
  cog_result_t rc = prepare_provider(r, provider, instructions, false, true);
  if (rc == COG_OK) rc = cli_runtime_activate(r);
  if (rc != COG_OK && r->config.provider.endpoint != provider->endpoint)
    r->config.limits = old;
  r->app->runtime_config.limits = r->config.limits;
  return rc;
}

static cog_result_t selection_snapshot(cog_runtime_t *r, const cog_runtime_provider_config_t *provider,
    cog_instruction_snapshot_t **updated) {
  *updated = NULL;
  if (r->instructions == NULL) return COG_OK;
  const cog_provider_prompt_template_t *templ = provider->prompt_template;
  if (!templ || !templ->id || !provider->endpoint->name) return COG_ERROR_UNSUPPORTED;
  cog_instruction_manifest_t m;
  cog_result_t rc = cog_instruction_snapshot_view(r->instructions, &m);
  if (rc != COG_OK) return rc;
  if (m.provider_connection && !strcmp(m.provider_connection, provider->endpoint->name) &&
      !strcmp(m.model_id, provider->model_id) && !strcmp(m.template_id, templ->id) &&
      m.template_revision == templ->revision) return COG_OK;
  if (r->snapshot_high_water == UINT64_MAX) return COG_ERROR_LIMIT;
  m.provider_connection = provider->endpoint->name;
  m.model_id = provider->model_id;
  m.template_id = templ->id;
  m.template_revision = templ->revision;
  m.snapshot_id = r->snapshot_high_water + 1U;
  return cog_instruction_snapshot_restore(updated, &r->config.instruction_limits, &m,
      COG_INSTRUCTION_EXECUTE, r->bindings, r->config.tools.binding_count, NULL);
}

cog_result_t cog_runtime_select_provider(cog_runtime_t *r,
    const cog_runtime_provider_config_t *provider) {
  if (r == NULL || provider == NULL || provider->endpoint == NULL || provider->model_id == NULL)
    return COG_ERROR_NULL_PTR;
  const cog_model_t *model = NULL;
  cog_result_t rc = cog_endpoint_model_lookup(provider->endpoint, provider->model_id, &model);
  if (rc != COG_OK) return rc;
  cog_instruction_snapshot_t *updated = NULL;
  rc = selection_snapshot(r, provider, &updated);
  if (rc == COG_OK) rc = prepare_provider(r, provider, updated, true, false);
  cog_instruction_snapshot_free(updated);
  return rc;
}
static cog_result_t recheck_selection(cog_runtime_t *r) {
  cog_runtime_instruction_change_t *change = r->future_instructions;
  if (r->instructions != r->selection_base) {
    cog_instruction_snapshot_t *snapshot = NULL;
    cog_result_t rc = selection_snapshot(r, &r->future, &snapshot);
    if (rc != COG_OK) return rc;
    cog_runtime_instruction_change_free(&r->future_instructions);
    change = NULL;
    if (snapshot) {
      change = calloc(1U, sizeof(*change));
      if (!change) { cog_instruction_snapshot_free(snapshot); return COG_ERROR_NOMEM; }
      change->snapshot = snapshot;
      change->runtime = r;
      r->future_instructions = change;
      rc = encode_owned(snapshot,r->config.limits.max_instruction_bytes,&change->encoded,&change->encoded_bytes);
      if (rc != COG_OK) return rc;
      ++r->snapshot_high_water;
    }
    if (r->host && r->host->bounds.workers) {
      rc = cli_host_attach_instructions(r->host->future_mirror, snapshot ? snapshot : r->instructions,
          r->host->bounds.instruction_bytes);
      if (rc != COG_OK) return rc;
    }
    r->selection_base = r->instructions;
  }
  if (change) {
    cog_session_snapshot_t state;
    cog_result_t rc = cog_session_snapshot_view(r->app->session,&state);
    if (rc == COG_OK) rc = context_capacity(r,&state,change->encoded_bytes);
    if (rc != COG_OK) return rc;
  }
  return preflight_provider(r,&r->future,r->future_provider,r->future_compiler,
      change ? change->snapshot : r->instructions);
}

static cog_result_t activate_provider(cog_runtime_t *r, bool continuation) {
  if (r->future_provider == NULL)
    return COG_OK;
  bool wait_job = r->background_id && !(r->future_selection && r->config.session.max_turn_events &&
      r->background_execution);
  if (wait_job || (!continuation && r->app->active) || r->app->provider_active || r->app->execution != NULL ||
      r->app->headless->publication_pending || r->app->recovery)
    return COG_ERROR_AGAIN;
  if (r->future_selection) {
    cog_result_t rc = recheck_selection(r);
    if (rc != COG_OK) {
      cog_result_t closed = cog_provider_disconnect(r->future_provider);
      r->future_provider = NULL;
      r->future_selection = false;
      cog_cli_configuration_free(r->future_configuration);
      r->future_configuration = NULL;
      cog_provider_prompt_compiler_free(r->future_compiler);
      r->future_compiler = NULL;
      cog_runtime_instruction_change_free(&r->future_instructions);
      if (r->host) {
        cog_cli_configuration_free(r->host->future_mirror);
        r->host->future_mirror = NULL;
        r->host->published_configuration = r->host->active_configuration;
      }
      r->selection_error = rc;
      if (closed != COG_OK) { r->app->recovery = true; return closed; }
      if (continuation) return COG_OK;
      cog_state_t next;
      return cli_execution_barrier(r->app, CLI_AFTER_CONTROL, CLI_IDLE, &next);
    }
  }
  if (r->future_instructions != NULL) {
    cog_result_t rc = install_encoded(r, r->future_instructions->encoded,
                                      r->future_instructions->encoded_bytes);
    if (rc != COG_OK)
      return rc;
  }
  cog_provider_t *old = r->app->provider;
  cog_cli_configuration_t *old_config = r->app->configuration;
  r->app->fork_route_pending = false;
  r->app->provider = r->future_provider;
  r->future_provider = NULL;
  r->future_selection = false;
  r->app->configuration = r->future_configuration;
  r->future_configuration = NULL;
  r->app->opts = *cog_cli_configuration_options(r->app->configuration);
  r->app->configuration_generation = r->future.endpoint->generation;
  cog_core_set_provider(r->app->core, r->app->provider);
  r->config.provider = r->future;
  /* The options strings belong to the active configuration. Children inherit
   * the runtime copy after the previous configuration has been released. */
  r->config.store.base_dir = r->app->opts.store_dir;
  r->config.provider.model_id = r->app->opts.model_id;
  r->app->runtime_config.store.base_dir = r->config.store.base_dir;
  r->app->runtime_config.provider = r->config.provider;
  if(r->host!=NULL) {
    r->host->active_configuration=r->future.endpoint->generation;
    r->host->executors[r->host->primary_slot].configuration_generation=r->future.endpoint->generation;
  }
  cog_provider_prompt_compiler_free(r->compiler);
  r->compiler = r->future_compiler;
  r->future_compiler = NULL;
  if (r->future_instructions != NULL) {
    cog_result_t cached =
        cli_runtime_cache_publish(r, &r->future_instructions->snapshot);
    if (cached != COG_OK) {
      r->app->recovery = true;
      return cached;
    }
    cog_runtime_instruction_change_free(&r->future_instructions);
  }
  if(r->instructions!=NULL) {
    cog_result_t selected=select_snapshot(r,r->instructions);
    if(selected!=COG_OK){r->app->recovery=true;return selected;}
  }
  cog_result_t rc = cog_provider_disconnect(old);
  cog_cli_configuration_free(old_config);
  if (rc != COG_OK) {
    r->app->recovery = true;
    r->primary = rc;
    return rc;
  }
  if (continuation) return COG_OK;
  cog_state_t next;
  return cli_execution_barrier(r->app, CLI_AFTER_CONTROL, CLI_IDLE, &next);
}
cog_result_t cli_runtime_activate(cog_runtime_t *r) { return activate_provider(r, false); }

cog_result_t cli_runtime_select_for_continuation(cog_runtime_t *r) {
  if (!r->future_selection || (r->background_id && (!r->config.session.max_turn_events || !r->background_execution)))
    return COG_OK;
  return activate_provider(r, true);
}
cog_prompt_tool_policy_t cli_runtime_child_policy(const cog_runtime_t *r,
    const cog_prompt_tool_binding_t *binding) {
  const cog_tool_t *tool = binding->descriptor;
  if (binding->policy != COG_PROMPT_TOOL_ALLOW || tool == &cog_runtime_delegation_tools.tools[0] ||
      cli_runtime_job_table(tool) || cli_runtime_tool_disabled(r, tool))
    return COG_PROMPT_TOOL_DENY;
  if (cli_is_proposal_tool(tool) && (cli_tool_policy(r->app,tool->name) != COG_PROMPT_TOOL_ALLOW ||
      (r->host && r->host->fixed.child_profile.policy != COG_CLI_CHILD_POLICY_INHERIT)))
    return COG_PROMPT_TOOL_DENY;
  if (r->host && (!r->host->fixed.headless || r->config.workers)) {
    const cog_cli_child_profile_t *profile = &r->host->fixed.child_profile;
    if (profile->policy != COG_CLI_CHILD_POLICY_INHERIT) return COG_PROMPT_TOOL_DENY;
    for (size_t i = 0; i < cog_workspace_tools.count; ++i)
      if (tool == &cog_workspace_tools.tools[i] && !(profile->tools & (1U << i)))
        return COG_PROMPT_TOOL_DENY;
  }
  return binding->policy;
}

cog_result_t cog_runtime_child_select(cog_runtime_t *r, uint64_t node_id,
                                      const char *call_id, size_t ordinal,
                                      const char *agent,
                                      const char *const *skills, size_t count) {
  if (r == NULL || call_id == NULL || (count != 0U && skills == NULL))
    return COG_ERROR_NULL_PTR;
  if (r->instructions == NULL || r->offline || r->app->assistant == NULL ||
      cog_node_data(r->app->assistant)->node_id != node_id ||
      ordinal >= CLI_CALLS)
    return COG_ERROR_INVALID_STATE;
  const cog_message_tool_call_t *call = NULL;
  for (size_t i = 0U; i < r->app->call_count; i++)
    if (strcmp(r->app->call_views[i].id, call_id) == 0)
      call = &r->app->call_views[i];
  if (call == NULL)
    return COG_ERROR_NOT_FOUND;
  if (strcmp(call->name, "delegate") != 0)
    return COG_ERROR_INVALID_STATE;
  bool original=false;
  for(size_t i=0U;i<r->config.tools.binding_count;i++)
    if(r->bindings[i].descriptor==&cog_runtime_delegation_tools.tools[0])original=true;
  if(!original)return COG_ERROR_INVALID_STATE;
  size_t task_count=0U;
  cog_result_t rc=cli_delegation_arguments(call->arguments,call->arguments_len,&task_count,NULL);
  if(rc!=COG_OK)return rc;
  if(ordinal>=task_count)return COG_ERROR_INVALID_ARG;
  cog_tool_execution_state_t state;
  rc = cog_session_tool_state(r->app->session, r->app->assistant,
                                           call_id, &state);
  if (rc != COG_OK)
    return rc;
  if (state != COG_TOOL_EXECUTION_PROPOSED)
    return COG_ERROR_INVALID_STATE;
  cog_instruction_manifest_t m;
  rc = cog_instruction_snapshot_view(r->instructions, &m);
  if (rc != COG_OK)
    return rc;
  if (r->child_node != node_id || strcmp(r->child_call,call_id)!=0) {
    for(size_t i=0U;i<CLI_CALLS;i++) {
      cog_instruction_snapshot_free(r->child_snapshots[i]);
      r->child_snapshots[i]=NULL;
    }
  }

  cog_prompt_bundle_t parent_prompt;
  rc=cog_instruction_prompt_view(r->instructions,&parent_prompt);
  if(rc!=COG_OK)return rc;
  restrict_prompt_tools(r, &parent_prompt, false);
  bool enabled=false;
  for(size_t i=0U;i<parent_prompt.tool_count;i++)
    if(parent_prompt.tools[i].descriptor==&cog_runtime_delegation_tools.tools[0] &&
       parent_prompt.tools[i].policy!=COG_PROMPT_TOOL_DENY)enabled=true;
  if(!enabled)return COG_ERROR_DENIED;
  cog_instruction_source_t *sources = calloc(m.source_count, sizeof(*sources));
  if (sources == NULL)
    return COG_ERROR_NOMEM;
  size_t n = 0U;
  for (size_t i = 0U; i < m.source_count; i++)
    if (m.sources[i].kind == COG_INSTRUCTION_HOST ||
        m.sources[i].kind == COG_INSTRUCTION_AGENT ||
        m.sources[i].kind == COG_INSTRUCTION_SKILL)
      sources[n++] = m.sources[i];
  cog_instruction_catalog_t *catalog = NULL;
  rc = cog_instruction_catalog_new(&catalog, &r->config.instruction_limits,
                                   m.catalog_generation, sources, n, NULL);
  free(sources);
  size_t selected_count=m.active_skill_count;
  if(count>r->config.instruction_limits.max_active_skills ||
      selected_count>r->config.instruction_limits.max_active_skills-count) {
    cog_instruction_catalog_free(catalog);return COG_ERROR_LIMIT;
  }
  const char **selected_skills=calloc(selected_count+count+1U,sizeof(*selected_skills));
  if(selected_skills==NULL){cog_instruction_catalog_free(catalog);return COG_ERROR_NOMEM;}
  for(size_t i=0U;i<m.active_skill_count;i++)selected_skills[i]=m.active_skills[i];
  for(size_t i=0U;i<count;i++) {
    if(skills[i]==NULL){free(selected_skills);cog_instruction_catalog_free(catalog);return COG_ERROR_NULL_PTR;}
    for(size_t j=0U;j<i;j++)if(strcmp(skills[i],skills[j])==0){free(selected_skills);cog_instruction_catalog_free(catalog);return COG_ERROR_INVALID_ARG;}
    bool present=false;
    for(size_t j=0U;j<selected_count;j++)if(strcmp(skills[i],selected_skills[j])==0)present=true;
    if(!present)selected_skills[selected_count++]=skills[i];
  }
  cog_prompt_tool_binding_t *child_bindings=calloc(parent_prompt.tool_count+1U,sizeof(*child_bindings));
  if(child_bindings==NULL){free(selected_skills);cog_instruction_catalog_free(catalog);return COG_ERROR_NOMEM;}
  for(size_t i=0U;i<parent_prompt.tool_count;i++) {
    child_bindings[i]=parent_prompt.tools[i];
    child_bindings[i].policy = cli_runtime_child_policy(r, &child_bindings[i]);
  }
  cog_instruction_selection_t selected = {
      .snapshot_id = 1U,
      .workspace_root_id = m.workspace_root_id,
      .provider_connection = m.provider_connection,
      .scope = m.scope,
      .agent_name = agent == NULL ? m.agent_name : agent,
      .skill_names = selected_skills,
      .skill_count = selected_count,
      .model_id = m.model_id,
      .template_id = m.template_id,
      .template_revision = m.template_revision,
      .max_context_bytes = m.max_context_bytes,
      .max_output_tokens = m.max_output_tokens,
      .max_tool_rounds = m.max_tool_rounds,
      .bindings = child_bindings,
      .binding_count = parent_prompt.tool_count};
  sources = calloc(m.source_count, sizeof(*sources));
  if (sources == NULL) {
    free(child_bindings);
    free(selected_skills);
    cog_instruction_catalog_free(catalog);
    return COG_ERROR_NOMEM;
  }
  n = 0U;
  for (size_t i = 0U; i < m.source_count; i++)
    if (m.sources[i].kind == COG_INSTRUCTION_AGENTS ||
        m.sources[i].kind == COG_INSTRUCTION_RESOURCE)
      sources[n++] = m.sources[i];
  cog_instruction_snapshot_t *candidate=NULL;
  if (rc == COG_OK)
    rc = cog_instruction_snapshot_new(&candidate, catalog,
                                      &r->config.instruction_limits, &selected,
                                      sources, n, NULL);
  free(sources);
  free(selected_skills);
  free(child_bindings);
  cog_instruction_catalog_free(catalog);
  if(rc==COG_OK && r->child_snapshots[ordinal]!=NULL) {
    unsigned char prior[32],next[32];
    rc=cog_instruction_snapshot_fingerprint(r->child_snapshots[ordinal],prior);
    if(rc==COG_OK)rc=cog_instruction_snapshot_fingerprint(candidate,next);
    if(rc==COG_OK && memcmp(prior,next,sizeof(prior))!=0)rc=COG_ERROR_PROTOCOL;
    cog_instruction_snapshot_free(candidate);
    candidate=NULL;
  } else if(rc==COG_OK)r->child_snapshots[ordinal]=candidate;
  if (rc == COG_OK) {
    size_t len = strlen(call_id);
    if (len >= sizeof(r->child_call)) {
      cog_instruction_snapshot_free(r->child_snapshots[ordinal]);
      r->child_snapshots[ordinal] = NULL;
      return COG_ERROR_LIMIT;
    }
    memcpy(r->child_call, call_id, len + 1U);
    r->child_node = node_id;
  }
  return rc;
}
