#define _POSIX_C_SOURCE 200809L
#include "terminal_media.h"
#include "app_internal.h"
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct terminal_draft {
    cog_message_part_t parts[CLI_MEDIA_PARTS];
    char ids[CLI_MEDIA_PARTS][COG_STORE_MEDIA_ID_BYTES];
    char types[CLI_MEDIA_PARTS][16];
    size_t count;
    uint32_t outputs;
} terminal_draft_t;

static cog_result_t attach(cog_cli_app_t *app, terminal_draft_t *draft, const char *arguments)
{
    const char *path = strchr(arguments, ' ');
    if (!path || !path[1] || path == arguments) return COG_ERROR_INVALID_ARG;
    size_t n = (size_t)(path - arguments);
    if (n >= sizeof(draft->types[0]) || draft->count >= CLI_MEDIA_PARTS - 1U) return COG_ERROR_LIMIT;
    char *mime = draft->types[draft->count];
    memcpy(mime, arguments, n); mime[n] = 0;
    int fd = open(path + 1, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return errno == ENOENT ? COG_ERROR_NOT_FOUND : COG_ERROR_IO;
    struct stat st;
    cog_result_t rc = COG_OK;
    if (fstat(fd, &st)) rc = COG_ERROR_IO;
    else if (!S_ISREG(st.st_mode) || st.st_size <= 0) rc = COG_ERROR_INVALID_ARG;
    else if ((uintmax_t)st.st_size > COG_STORE_MEDIA_MAX_BYTES) rc = COG_ERROR_LIMIT;
    cog_media_writer_t *writer = NULL;
    if (rc == COG_OK) rc = cog_cli_app_media_begin(app, mime, (size_t)st.st_size, &writer);
    unsigned char buffer[16384];
    size_t total = 0;
    while (rc == COG_OK) {
        ssize_t got = read(fd, buffer, sizeof(buffer));
        if (got < 0 && errno == EINTR) continue;
        if (got < 0) rc = COG_ERROR_IO;
        if (got <= 0) break;
        rc = cog_store_media_write(writer, buffer, (size_t)got);
        total += (size_t)got;
    }
    if (close(fd) && rc == COG_OK) rc = COG_ERROR_IO;
    if (rc == COG_OK && total != (uintmax_t)st.st_size) rc = COG_ERROR_IO;
    char *id = draft->ids[draft->count];
    if (rc == COG_OK) rc = cog_store_media_finish(writer, id, &total);
    cog_store_media_abort(writer);
    if (rc == COG_OK) {
        cog_part_kind_t kind = !strncmp(mime,"image/",6) ? COG_PART_IMAGE :
            !strncmp(mime,"audio/",6) ? COG_PART_AUDIO : COG_PART_VIDEO;
        draft->parts[draft->count++] = (cog_message_part_t){.kind=kind,
            .mime_type=mime, .asset_id=id, .byte_size=total};
        if (fprintf(app->out, "Attached %s (%zu bytes) %s\n", mime, total, id) < 0) rc = COG_ERROR_IO;
    }
    return rc;
}

static cog_result_t export_media(cog_cli_app_t *app, const char *arguments)
{
    const char *path = strchr(arguments, ' ');
    if (!path || (size_t)(path - arguments) != COG_STORE_MEDIA_ID_BYTES - 1U || !path[1])
        return COG_ERROR_INVALID_ARG;
    char id[COG_STORE_MEDIA_ID_BYTES];
    memcpy(id, arguments, sizeof(id)-1U); id[sizeof(id)-1U] = 0;
    size_t got, total;
    cog_result_t rc = cog_cli_app_media_read(app, id, 0, NULL, 0, &got, &total);
    if (rc != COG_OK) return rc;
    FILE *file = fopen(path + 1, "wbx");
    if (!file) return COG_ERROR_IO;
    unsigned char buffer[16384];
    for (size_t at = 0; rc == COG_OK && at < total; at += got) {
        got = 0;
        rc = cog_cli_app_media_read(app, id, at, buffer, sizeof(buffer), &got, &total);
        if (rc == COG_OK && (!got || fwrite(buffer, 1, got, file) != got)) rc = COG_ERROR_IO;
    }
    if (fclose(file) && rc == COG_OK) rc = COG_ERROR_IO;
    if (rc != COG_OK) (void)unlink(path + 1);
    return rc;
}

bool cli_terminal_has_media_draft(const cog_cli_app_t *app)
{
    const terminal_draft_t *draft = app->frontend_media;
    return draft && (draft->count || draft->outputs);
}

cog_result_t cli_terminal_media_submit(cog_cli_app_t *app, const char *text, size_t bytes)
{
    terminal_draft_t *draft = app->frontend_media;
    if (!cli_terminal_has_media_draft(app))
        return bytes ? cog_cli_app_submit(app, text, bytes) : COG_ERROR_INVALID_ARG;
    size_t count = draft->count;
    if (bytes) draft->parts[count++] = (cog_message_part_t){.kind=COG_PART_TEXT, .text=text, .text_len=bytes};
    if (!count) return COG_ERROR_INVALID_ARG;
    cog_result_t rc = cog_cli_app_submit_parts(app, draft->parts, count, draft->outputs, false);
    if (rc == COG_OK) { draft->count = 0; draft->outputs = 0; }
    return rc;
}

cog_result_t cli_terminal_media_command(cog_cli_app_t *app, const char *line, bool *handled)
{
    *handled = true;
    if (!strncmp(line, "/save-media ", 12)) return export_media(app, line + 12);
    if (!strcmp(line, "/send")) return cli_terminal_media_submit(app, NULL, 0);
    if (strncmp(line, "/attach ", 8) && strncmp(line, "/output ", 8) && strcmp(line, "/clear-media")) {
        *handled = false;
        return COG_OK;
    }
    if (!app->frontend_media) {
        app->frontend_media = calloc(1, sizeof(terminal_draft_t));
        if (!app->frontend_media) return COG_ERROR_NOMEM;
    }
    terminal_draft_t *draft = app->frontend_media;
    if (!strncmp(line, "/attach ", 8)) return attach(app, draft, line + 8);
    if (!strcmp(line, "/clear-media")) { draft->count = 0; draft->outputs = 0; return COG_OK; }
    const char *type = line + 8;
    uint32_t flag = cog_model_modality_capability(type, strlen(type), true);
    if (!flag) return COG_ERROR_INVALID_ARG;
    if (!(cog_cli_app_media_capabilities(app) & flag)) return COG_ERROR_UNSUPPORTED;
    draft->outputs = flag;
    return COG_OK;
}

cog_result_t cli_terminal_media_print(cog_cli_app_t *app, const cog_session_node_t *node, bool include_text)
{
    const cog_message_t *m = cog_node_data(node)->message;
    for (size_t i = 0; i < m->part_count; ++i) {
        const cog_message_part_t *part = &m->parts[i];
        if (part->kind == COG_PART_TEXT) {
            if (include_text && fwrite(part->text, 1, part->text_len, app->out) != part->text_len)
                return COG_ERROR_IO;
        } else if (fprintf(app->out, "[%s %" PRIu64 " bytes %s]\n", part->mime_type,
                           part->byte_size, part->asset_id) < 0) return COG_ERROR_IO;
    }
    return fflush(app->out) == 0 ? COG_OK : COG_ERROR_IO;
}
