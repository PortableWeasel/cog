/** @file workspace_internal.h @brief Private bounded workspace execution state. */
#ifndef COG_WORKSPACE_INTERNAL_H
#define COG_WORKSPACE_INTERNAL_H
#include <cog/workspace.h>
#include "toolkit_json.h"
#include <sys/types.h>
#define COG_WORKSPACE_PATH_BYTES 4096U
#define COG_WORKSPACE_IO_BYTES 4096U
typedef struct workspace_directory workspace_directory_t;
struct cog_workspace {
    int root_fd;
    int ruleset_fd;
    bool confined;
    char *scratch_env;
    size_t max_file;
    size_t max_entries;
    size_t quantum;
    size_t borrowers;
    size_t temp_serial;
    bool commands;
    char **environment;
    char *strings;
    char *file_workspace;
    char *edit_workspace;
    workspace_directory_t *traversal_workspace;
    bool scratch_borrowed;
};
bool cog_workspace_disjoint_paths(const char *left, const char *right);
cog_result_t cog_workspace_check_scratch(int root, int scratch);
cog_result_t cog_workspace_ruleset(int root, int scratch, int *out);
bool cog_workspace_restrict_shell(int ruleset);

typedef enum workspace_operation { WORKSPACE_READ, WORKSPACE_SEARCH, WORKSPACE_EDIT, WORKSPACE_COMMAND } workspace_operation_t;
struct workspace_directory { int fd; char path[COG_WORKSPACE_PATH_BYTES]; };
typedef struct workspace_report { int status; int shell_status; bool shell_known; } workspace_report_t;
typedef struct workspace_execution {
    cog_workspace_t *workspace;
    cog_toolkit_json_t json;
    workspace_operation_t operation;
    cog_tool_async_config_t config;
    const char *path;
    const char *pattern;
    const char *old_text;
    const char *new_text;
    const char *command;
    char *capture;
    void (*observe_output)(void *, const void *, size_t);
    void *observe_user;
    size_t sanitized_bytes;
    char *file;
    char *replacement;
    size_t file_len;
    size_t write_offset;
    size_t pattern_len;
    size_t old_len;
    size_t new_len;
    size_t replacement_len;
    size_t directory_count;
    size_t directory_index;
    size_t examined;
    workspace_directory_t *directories;
    unsigned char directory_buffer[COG_WORKSPACE_IO_BYTES];
    size_t directory_offset;
    size_t directory_bytes;
    char current_path[COG_WORKSPACE_PATH_BYTES];
    char leaf[COG_WORKSPACE_PATH_BYTES];
    char temporary[96];
    int fd;
    int parent_fd;
    int temporary_fd;
    int control_fd;
    int output_fd;
    int report_fd;
    pid_t helper;
    int helper_pidfd;
    bool background;
    workspace_report_t report;
    size_t report_bytes;
    uint64_t now;
    uint64_t deadline;
    uint64_t kill_deadline;
    bool clock_set;
    bool borrowed_scratch;
    bool started;
    bool done;
    bool cancelling;
    bool terminate_sent;
    bool kill_sent;
    bool helper_reaped;
    bool output_eof;
    bool report_eof;
    unsigned int phase;
    mode_t mode;
    dev_t file_device;
    ino_t file_inode;
    off_t file_size;
    int64_t file_mtime_seconds;
    long file_mtime_nanoseconds;
    int64_t file_ctime_seconds;
    long file_ctime_nanoseconds;
    cog_tool_output_t output;
} workspace_execution_t;
int cog_workspace_open_path(cog_workspace_t *workspace, const char *path, int flags);
int cog_workspace_open_parent(cog_workspace_t *workspace, const char *path, char *leaf, bool edit);
void cog_workspace_finish(workspace_execution_t *execution, cog_result_t status);
void cog_workspace_capture(workspace_execution_t *execution, const char *bytes, size_t length);
cog_result_t cog_workspace_process_start(workspace_execution_t *execution);
cog_result_t cog_workspace_process_poll(workspace_execution_t *execution);
cog_result_t cog_workspace_process_cancel(workspace_execution_t *execution);
#endif
