#ifndef COG_PROPOSAL_INTERNAL_H
#define COG_PROPOSAL_INTERNAL_H
#include <cog/proposal.h>
#include <cog/instructions.h>
#include <cog/settings.h>
#include <sys/types.h>
#define PROPOSAL_SOURCE_MAX 65536U
#define PROPOSAL_RECORD_MAX (12U * PROPOSAL_SOURCE_MAX + 8192U)
#define PROPOSAL_PENDING_MAX 128U
typedef struct proposal_scope_files {
    int settings, workspace, private_dir;
    char identity[192], settings_path[64];
} proposal_scope_files_t;
typedef struct proposal_base {
    char *before;
    char identity[192], binding[128];
} proposal_base_t;
bool proposal_name_valid(const char *name);
cog_result_t proposal_digest(const void *bytes, size_t length, char hex[65]);
cog_result_t proposal_open(const cog_proposal_scope_t *scope, bool staging, proposal_scope_files_t *files);
void proposal_close(proposal_scope_files_t *files);
cog_result_t proposal_read_file(int parent, const char *name, size_t max, bool private_file,
    char **bytes, size_t *len, char identity[192]);
cog_result_t proposal_write_file(int parent, const char *name, const char *bytes, size_t len, bool replace);
cog_result_t proposal_source_parent(const proposal_scope_files_t *files, const char *kind,
    const char *name, bool role_flat, bool create, int *parent, char leaf[96]);
cog_result_t proposal_validate_source(const char *kind, const char *name, const char *value);
cog_result_t cli_profile_role_body(cog_instruction_source_t *source);
#endif
