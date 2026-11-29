#define _POSIX_C_SOURCE 200809L
#include "settings_command.h"
#include <cog/settings.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static void usage(FILE *stream)
{
    fputs("Usage: cog config [--dir PATH] [--editor NAME] COMMAND\n"
          "  set PATH VALUE     Stage a schema field\n"
          "  delete PATH        Stage removal of a field or subtree\n"
          "  get PATH           Print a staged value\n"
          "  show [PATH]        Print staged fields and values\n"
          "  list [PATH]        List collections, instances, fields or reference targets\n"
          "  changes            Show staged assignments and deletions\n"
          "  commit             Validate and save this editor's draft\n"
          "  revert             Discard this editor's draft\n", stream);
}
static int make_directory(char *path)
{
    for (char *at = path + 1; ; ++at) {
        if (*at != '/' && *at) continue;
        char end = *at;
        *at = '\0';
        int rc = mkdir(path, 0700);
        *at = end;
        if (rc && errno != EEXIST) return -1;
        if (!end) return 0;
    }
}
enum operation { SET, DELETE, GET, SHOW, LIST, CHANGES, COMMIT, REVERT };
static const struct command { const char *name; int min, max; enum operation op; } commands[] = {
    {"set",2,2,SET}, {"delete",1,1,DELETE}, {"get",1,1,GET}, {"show",0,1,SHOW},
    {"list",0,1,LIST}, {"changes",0,0,CHANGES}, {"commit",0,0,COMMIT}, {"revert",0,0,REVERT}
};
static cog_result_t print_entry(void *opaque, const char *path, const char *value)
{
    const struct command *cmd = opaque;
    int n;
    if (cmd->op == LIST) n = puts(path);
    else if (!value) n = printf("- %s\n", path);
    else n = printf("%s%s = %s\n", cmd->op == CHANGES ? "+ " : "", path, value);
    return n < 0 ? COG_ERROR_IO : COG_OK;
}
static cog_result_t settings_directory(const char *dir, char directory[4096])
{
    const char *base = getenv("XDG_CONFIG_HOME");
    int n;
    if (dir && *dir) n = snprintf(directory, 4096U, "%s", dir);
    else if (!dir && base && *base == '/') n = snprintf(directory, 4096U, "%s/cog", base);
    else if (!dir && (base = getenv("HOME")) && *base == '/')
        n = snprintf(directory, 4096U, "%s/.config/cog", base);
    else return COG_ERROR_NOT_FOUND;
    return n > 0 && n < 4096 ? COG_OK : COG_ERROR_LIMIT;
}
int cog_cli_settings_command(int argc, char **argv)
{
    const char *dir = NULL, *editor = "default";
    while (argc >= 2) {
        if (!strcmp(argv[0], "--dir")) dir = argv[1];
        else if (!strcmp(argv[0], "--editor")) editor = argv[1];
        else break;
        argc -= 2;
        argv += 2;
    }
    if (!argc || (argc == 1 && (!strcmp(argv[0], "--help") || !strcmp(argv[0], "help")))) {
        usage(stdout);
        return 0;
    }
    const struct command *cmd = NULL;
    for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); ++i)
        if (!strcmp(argv[0], commands[i].name)) cmd = &commands[i];
    if (!cmd || argc-1 < cmd->min || argc-1 > cmd->max) { usage(stderr); return 2; }
    char directory[4096];
    if (settings_directory(dir, directory) != COG_OK || make_directory(directory)) {
        fputs("cog config: cannot open settings directory\n", stderr); return 1;
    }
    cog_settings_t *s = NULL;
    cog_result_t rc = cog_settings_open(&s, directory, editor);
    const char *path = argc >= 2 ? argv[1] : "", *value = NULL;
    if (rc == COG_OK) {
        switch (cmd->op) {
        case SET: rc = cog_settings_set(s, path, argv[2]); break;
        case DELETE: rc = cog_settings_delete(s, path); break;
        case GET:
            rc = cog_settings_get(s, path, &value);
            if (rc == COG_OK && puts(value) < 0) rc = COG_ERROR_IO;
            break;
        case SHOW: rc = cog_settings_show(s, path, print_entry, (void *)cmd); break;
        case LIST: rc = cog_settings_list(s, path, print_entry, (void *)cmd); break;
        case CHANGES: rc = cog_settings_changes(s, print_entry, (void *)cmd); break;
        case COMMIT: rc = cog_settings_commit(s); break;
        case REVERT: rc = cog_settings_revert(s); break;
        }
    }
    if (rc != COG_OK && cmd->op == COMMIT && *cog_settings_invalid_field(s))
        fprintf(stderr, "Check setting %s\n", cog_settings_invalid_field(s));
    cog_settings_close(s);
    if (rc == COG_OK && fflush(stdout)) rc = COG_ERROR_IO;
    if (rc == COG_OK) return 0;
    const char *reason = "settings operation failed";
    switch (rc) {
    case COG_ERROR_INVALID_ARG: reason = "invalid field, value or required reference"; break;
    case COG_ERROR_AGAIN: reason = "stale draft; inspect changes and revert before restaging"; break;
    case COG_ERROR_NOT_FOUND: reason = "path not found"; break;
    case COG_ERROR_INDETERMINATE: reason = "durability uncertain; read current settings before retrying"; break;
    case COG_ERROR_UNSUPPORTED: reason = "unsupported API contract or revision"; break;
    default: break;
    }
    fprintf(stderr, "cog config %s: %s (%d)\n", cmd->name, reason, (int)rc);
    return 1;
}

static cog_result_t field(cog_config_txn_t *s, const char *group, const char *name,
                          const char *leaf, char out[4096])
{
    char path[512];
    int n = snprintf(path, sizeof(path), "%s.%s.%s", group, name, leaf);
    if (n < 0 || (size_t)n >= sizeof(path)) return COG_ERROR_LIMIT;
    const char *value;
    cog_result_t rc = cog_config_get(s, path, &value);
    if (rc == COG_OK) {
        size_t size = strlen(value) + 1U;
        if (size > 4096U) return COG_ERROR_LIMIT;
        memcpy(out, value, size);
    }
    return rc;
}
static cog_result_t optional_field(cog_config_txn_t *s, const char *group, const char *name,
                                   const char *leaf, char out[4096])
{
    out[0] = 0;
    cog_result_t rc = field(s, group, name, leaf, out);
    return rc == COG_ERROR_NOT_FOUND ? COG_OK : rc;
}
cog_result_t cog_cli_load_profile(const char *name, cog_cli_options_t *o, cog_cli_saved_profile_t *p)
{
    if (!name || !*name || strchr(name, '.') || !o || !p) return COG_ERROR_INVALID_ARG;
    memset(p, 0, sizeof(*p));
    char dir[4096], provider[4096], api[4096], model[4096], value[4096];
    cog_result_t rc = settings_directory(NULL, dir);
    cog_config_tree_t *tree = NULL;
    cog_config_txn_t *s = NULL;
    if (rc == COG_OK) rc = cog_settings_load_committed(dir, &tree);
    if (rc == COG_OK) rc = cog_config_begin(tree, &s);
    if (rc == COG_OK) rc = field(s, "profiles", name, "provider", provider);
    if (rc == COG_OK) rc = field(s, "profiles", name, "model", model);
    if (rc == COG_OK) rc = optional_field(s, "profiles", name, "system-prompt", value);
    if (rc == COG_OK && *value) rc = COG_ERROR_UNSUPPORTED;
    if (rc == COG_OK) rc = field(s, "providers", provider, "api", api);
    if (rc == COG_OK) rc = field(s, "providers", provider, "base-url", p->url);
    if (rc == COG_OK) rc = field(s, "providers", provider, "credential-ref", p->credential);
    if (rc == COG_OK) rc = optional_field(s, "providers", provider, "ca-bundle", p->ca_bundle);
    if (rc == COG_OK) rc = field(s, "apis", api, "revision", value);
    if (rc == COG_OK && strcmp(value, "1")) rc = COG_ERROR_UNSUPPORTED;
    if (rc == COG_OK) rc = field(s, "apis", api, "contract", value);
    if (rc == COG_OK) {
        if (!strcmp(value, "openai.chat-completions")) o->endpoint_name = "openai.chat-completions";
        else if (!strcmp(value, "openrouter.chat-completions")) o->endpoint_name = "openrouter";
        else rc = COG_ERROR_UNSUPPORTED;
    }
    const char *selection = (o->explicit_options & COG_CLI_OPT_MODEL) ? o->model_id : model;
    char catalog[96];
    if (rc == COG_OK) {
        int n = snprintf(catalog, sizeof(catalog), "providers.%s.models", provider);
        if (n < 0 || (size_t)n >= sizeof(catalog)) rc = COG_ERROR_LIMIT;
    }
    if (rc == COG_OK) {
        /* A raw service ID may contain dots or slashes. Only a single valid
         * segment can name one of the committed aliases. */
        size_t length = strlen(selection);
        if (length >= sizeof(p->model)) rc = COG_ERROR_LIMIT;
        else if (length <= 64U && !strpbrk(selection, "./"))
            rc = optional_field(s, catalog, selection, "id", p->model);
        if (rc == COG_OK && !p->model[0]) memcpy(p->model, selection, length + 1U);
        else if (rc == COG_OK) {
            char defaults[4096];
            rc = optional_field(s, catalog, selection, "overrides.parallel-tool-calls", value);
            if (rc == COG_OK && !*value) {
                rc = optional_field(s, catalog, selection, "defaults", defaults);
                if (rc == COG_OK && *defaults)
                    rc = optional_field(s, "models.defaults", defaults, "parallel-tool-calls", value);
            }
            if (rc == COG_OK && *value) {
                o->parallel_tool_calls_set = true;
                o->parallel_tool_calls = !strcmp(value, "true");
            }
        }
    }
    cog_config_tree_free(tree);
    if (rc != COG_OK) return rc;
    if (o->explicit_options & (COG_CLI_OPT_BASE_URL | COG_CLI_OPT_ENDPOINT | COG_CLI_OPT_CREDENTIAL))
        return COG_ERROR_INVALID_ARG;
    if (o->parallel_tool_calls_set && !strcmp(o->endpoint_name, "openrouter")) return COG_ERROR_UNSUPPORTED;
    o->model_id = p->model;
    o->base_url = p->url; o->credential_ref = p->credential;
    o->explicit_options |= COG_CLI_OPT_MODEL | COG_CLI_OPT_BASE_URL | COG_CLI_OPT_ENDPOINT | COG_CLI_OPT_CREDENTIAL;
    return COG_OK;
}
