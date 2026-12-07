/** Test driver for the model-facing staging ABI. Operator commands use cog itself. */
#include <cog/proposal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv)
{
    if (argc != 6) return 2;
    char *value=malloc(65538U);
    if (!value) return 2;
    size_t n=fread(value,1,65537U,stdin);
    if (ferror(stdin) || memchr(value,0,n)) {free(value); return 2;}
    value[n]=0;
    const cog_proposal_scope_t scope={argv[1],argv[2],argv[3]};
    char id[33];
    cog_result_t rc=cog_proposal_stage(&scope,argv[4],argv[5],value,id);
    free(value);
    if (rc==COG_OK) printf("{\"id\":\"%s\"}\n",id);
    else printf("{\"code\":%d}\n",(int)rc);
    return rc==COG_OK ? 0 : 1;
}
