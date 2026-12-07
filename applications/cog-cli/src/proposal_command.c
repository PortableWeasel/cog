#include "proposal_command.h"
#include <cog/proposal.h>
#include <string.h>

int cog_cli_proposal_command(int argc,char **argv)
{
    cog_result_t rc=COG_ERROR_INVALID_ARG;
    if (argc==1 && !strcmp(argv[0],"--help")) {
        puts("cog proposal --settings-dir DIR --workspace DIR --session ID list|show ID|apply ID TOKEN|reject ID TOKEN");
        return 0;
    }
    if (argc>=7 && argc<=9 && !strcmp(argv[0],"--settings-dir") && !strcmp(argv[2],"--workspace") &&
        !strcmp(argv[4],"--session")) {
        const cog_proposal_scope_t scope={argv[1],argv[3],argv[5]};
        rc=cog_proposal_review(&scope,argv[6],argc>7?argv[7]:NULL,argc>8?argv[8]:NULL,stdout);
    }
    if (rc==COG_OK) return 0;
    const char *error=rc==COG_ERROR_INVALID_STATE?"Proposal or reviewed base changed.":
        rc==COG_ERROR_NOT_FOUND?"Proposal unavailable in this session.":
        rc==COG_ERROR_DENIED?"Proposal is outside the allowed scope.":
        rc==COG_ERROR_LIMIT?"Proposal exceeds the configured limit.":
        rc==COG_ERROR_INDETERMINATE?"Publication outcome requires inspection.":
        rc==COG_ERROR_INVALID_ARG?"Invalid proposal request.":"Proposal operation failed.";
    printf("{\"error\":\"%s\",\"code\":%d}\n",error,(int)rc);
    return 1;
}
