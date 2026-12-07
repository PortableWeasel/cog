#include "proposal_internal.h"
#include <string.h>

bool proposal_name_valid(const char *s)
{
    if (!s) return false;
    size_t n = strlen(s);
    return n && n <= 64U && *s != '-' && s[n-1U] != '-' && !strstr(s,"--") &&
        strspn(s,"abcdefghijklmnopqrstuvwxyz0123456789-") == n;
}
static bool setting_match(const char *path, const char *pattern)
{
    while (*pattern) {
        if (*pattern != '*') {
            if (*path++ != *pattern++) return false;
        } else {
            size_t n = strcspn(path,".");
            if (!n || n > 64U || strspn(path,"abcdefghijklmnopqrstuvwxyz0123456789-_") < n) return false;
            path += n; ++pattern;
        }
    }
    return !*path;
}
bool cog_proposal_setting_allowed(const char *path)
{
    static const char *const allowed[] = {
        "defaults.profile","defaults.limits.*","profiles.*.provider","profiles.*.model",
        "profiles.*.system-prompt","profiles.*.agents","profiles.*.limits.*",
        "agents.*.description","agents.*.preferred-models",
#define MODEL(prefix) prefix ".input-modalities", prefix ".output-modalities", prefix ".context-window-tokens", \
        prefix ".max-output-tokens", prefix ".tool-calls"
        MODEL("models.*"), MODEL("providers.*.models.*")
#undef MODEL
    };
    if (!path || strlen(path) >= 256U) return false;
    for (size_t i=0;i<sizeof(allowed)/sizeof(allowed[0]);++i)
        if (setting_match(path,allowed[i])) return true;
    return false;
}
cog_result_t proposal_validate_source(const char *kind, const char *name, const char *value)
{
    if (!proposal_name_valid(name) || !value || !*value) return COG_ERROR_INVALID_ARG;
    size_t n = strlen(value);
    if (n > PROPOSAL_SOURCE_MAX) return COG_ERROR_LIMIT;
    char path[128];
    cog_instruction_source_t source = {.root_id="workspace",.scope="",.path=path,
        .kind=COG_INSTRUCTION_SKILL,.text=value,.text_bytes=n};
    if (!strcmp(kind,"role")) {
        snprintf(path,sizeof(path),"agents/%s.md",name);
        source.root_id = "settings"; source.kind = COG_INSTRUCTION_HOST;
        cog_result_t rc = cli_profile_role_body(&source);
        if (rc != COG_OK || !source.text_bytes) return rc != COG_OK ? rc : COG_ERROR_INVALID_ARG;
    } else if (!strcmp(kind,"skill")) {
        snprintf(path,sizeof(path),".agents/skills/%s/SKILL.md",name);
    } else return COG_ERROR_INVALID_ARG;
    const cog_instruction_limits_t limits = {64U,32U,4096U,65536U,8192U,131072U,128U,16U,16U,16U};
    cog_instruction_catalog_t *catalog = NULL;
    cog_result_t rc = cog_instruction_catalog_new(&catalog,&limits,1U,&source,1U,NULL);
    cog_instruction_catalog_free(catalog);
    return rc;
}
