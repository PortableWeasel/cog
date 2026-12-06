/** Resume captures committed metadata before resolution, then checks it again
 * after acquiring the store guard. Exercise both transitions deterministically. */
#define _POSIX_C_SOURCE 200809L
#include "../src/session_config.h"
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(void)
{
    char path[] = "./selection-guard-XXXXXX";
    assert(mkdtemp(path));
    int dir = open(path,O_DIRECTORY|O_RDONLY);
    assert(dir >= 0);
    cog_project_session_t binding = {0};
    assert(snprintf(binding.store,sizeof(binding.store),"%s/store",path)>0);
    cli_selection_guard_t guard = {.binding=&binding};
    cli_session_selection_t initial = {.revision=1,.preset="main",.provider="local",
        .model="first",.agents="[]"};
    assert(cli_selection_check_guard(&guard)==COG_OK);
    assert(cli_selection_save(dir,&initial)==COG_OK);
    assert(cli_selection_check_guard(&guard)==COG_ERROR_INVALID_STATE);
    guard.expected=initial;
    assert(cli_selection_check_guard(&guard)==COG_OK);
    cli_session_selection_t next=initial;
    ++next.revision;
    assert(cli_selection_save(dir,&next)==COG_OK);
    assert(cli_selection_check_guard(&guard)==COG_ERROR_INVALID_STATE);
    assert(unlinkat(dir,"selection.json",0)==0);
    assert(cli_selection_check_guard(&guard)==COG_ERROR_INVALID_STATE);
    assert(close(dir)==0 && rmdir(path)==0);
    return 0;
}
