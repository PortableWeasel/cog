/** @file video_command.c @brief Durable asynchronous video jobs and MP4 materialization. */
#define _POSIX_C_SOURCE 200809L
#include "settings_command.h"
#include "video_command.h"
#include <cog/session_store.h>
#include <cog/video.h>
#include <curl/curl.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define RESPONSE_CAPACITY 65536U
#define VIDEO_SESSION "video"
typedef struct video_receipt {
    char phase[16], base[COG_VIDEO_URL_BYTES], model[COG_SETTINGS_VALUE_CAPACITY];
    char job[COG_VIDEO_JOB_ID_BYTES], asset[COG_STORE_MEDIA_ID_BYTES];
} video_receipt;

typedef struct video_command {
    int dir;
    video_receipt receipt;
    cog_video_endpoint_t endpoint;
    cog_cli_saved_selection_t selection;
    cog_session_t *session;
    cog_store_t *store;
    cog_net_ctx_t *net;
    char response[RESPONSE_CAPACITY];
    size_t response_bytes;
    int http_status;
    unsigned char scratch[4U * RESPONSE_CAPACITY];
} video_command;

static cog_result_t save_receipt(video_command *ctx, const char *phase)
{
    video_receipt *r = &ctx->receipt;
    int fd = openat(ctx->dir, ".receipt.next", O_NOFOLLOW | O_CLOEXEC | O_CREAT | O_TRUNC | O_WRONLY, 0600);
    if (fd < 0) return COG_ERROR_IO;
    bool ok = dprintf(fd, "COG-VIDEO-1\n%s\n%s\n%s\n%s\n%s\n", phase, r->base, r->model, r->job, r->asset) > 0;
    if (ok) ok = fsync(fd) == 0;
    if (close(fd)) ok = false;
    if (!ok || renameat(ctx->dir, ".receipt.next", ctx->dir, "receipt") || fsync(ctx->dir))
        return COG_ERROR_IO;
    strcpy(r->phase, phase);
    return COG_OK;
}

static bool receipt_field(FILE *file, char *out, size_t cap)
{
    /* Include space for newline even at maximum allowed field size. */
    for (size_t i = 0; i < cap; ++i) {
        int c = fgetc(file);
        if (c == '\n') { out[i] = 0; return true; }
        if (c < 32 || c == 127) return false;
        out[i] = (char)c;
    }
    return false;
}

static cog_result_t load_receipt(video_command *ctx)
{
    int fd = openat(ctx->dir, "receipt", O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return errno == ENOENT ? COG_ERROR_NOT_FOUND : COG_ERROR_IO;
    struct stat sb;
    if (fstat(fd, &sb) || !S_ISREG(sb.st_mode)) { close(fd); return COG_ERROR_IO; }
    FILE *file = fdopen(fd, "r");
    if (!file) { close(fd); return COG_ERROR_IO; }
    video_receipt *r = &ctx->receipt;
    char version[16];
    bool ok = receipt_field(file, version, sizeof(version)) && !strcmp(version, "COG-VIDEO-1") &&
        receipt_field(file, r->phase, sizeof(r->phase)) && receipt_field(file, r->base, sizeof(r->base)) &&
        receipt_field(file, r->model, sizeof(r->model)) && receipt_field(file, r->job, sizeof(r->job)) &&
        receipt_field(file, r->asset, sizeof(r->asset)) && fgetc(file) == EOF && !ferror(file);
    if (fclose(file)) return COG_ERROR_IO;
    if (!ok || !*r->base || !*r->model) return COG_ERROR_PROTOCOL;
    if (!strcmp(r->phase, "intent") || !strcmp(r->phase, "refused"))
        return !r->job[0] && !r->asset[0] ? COG_OK : COG_ERROR_PROTOCOL;
    if (!r->job[0] || r->job[strspn(r->job,"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-")])
        return COG_ERROR_PROTOCOL;
    if (!strcmp(r->phase, "prepared") || !strcmp(r->phase, "completed"))
        return strlen(r->asset)==32U && strspn(r->asset, "0123456789abcdef")==32U ? COG_OK : COG_ERROR_PROTOCOL;
    if ((!strcmp(r->phase,"accepted") || !strcmp(r->phase,"failed") || !strcmp(r->phase,"expired") ||
         !strcmp(r->phase,"cancelled")) && !r->asset[0]) return COG_OK;
    return COG_ERROR_PROTOCOL;
}

static cog_result_t open_directory(video_command *ctx, const char *path, bool create)
{
    if (!*path || strlen(path) >= COG_VIDEO_URL_BYTES) return COG_ERROR_INVALID_ARG;
    char parent[COG_VIDEO_URL_BYTES];
    strcpy(parent, path);
    char *slash = strrchr(parent, '/');
    const char *name = slash ? strrchr(path, '/') + 1 : path;
    if (!*name || !strcmp(name, ".") || !strcmp(name, "..")) return COG_ERROR_INVALID_ARG;
    if (slash) *slash = 0;
    int anchor = open(slash ? (*parent ? parent : "/") : ".", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    if (anchor < 0) return COG_ERROR_IO;
    cog_result_t rc = COG_OK;
    if (create && mkdirat(anchor, name, 0700)) rc = errno == EEXIST ? COG_ERROR_INVALID_STATE : COG_ERROR_IO;
    if (rc == COG_OK && create && fsync(anchor)) rc = COG_ERROR_IO;
    if (rc == COG_OK) {
        ctx->dir = openat(anchor, name, O_DIRECTORY | O_NOFOLLOW | O_RDONLY | O_CLOEXEC);
        struct stat sb;
        if (ctx->dir < 0 || fstat(ctx->dir, &sb)) rc = COG_ERROR_IO;
        else if (sb.st_uid != geteuid() || (sb.st_mode & 0077)) rc = COG_ERROR_DENIED;
        else if (flock(ctx->dir, LOCK_EX | LOCK_NB)) rc = COG_ERROR_AGAIN;
    }
    close(anchor);
    if (rc == COG_OK) {
        cog_store_config_t cfg = {.base_dir=path,.max_record_bytes=RESPONSE_CAPACITY * 4U};
        rc = cog_store_new(&ctx->store, &cfg);
    }
    return rc;
}

static uint64_t now_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts)) return 0;
    return (uint64_t)ts.tv_sec * 1000U + (uint64_t)ts.tv_nsec / 1000000U;
}

/* Every caller transfers one request ID here, including on HTTP/parse failures.
 * Bodies never enter logs. Only 2xx response bytes reach the bounded writer. */
static cog_result_t collect(video_command *ctx, cog_request_id_t id, cog_media_writer_t *writer)
{
    uint64_t start = now_ms();
    cog_result_t rc = COG_OK;
    ctx->response_bytes = 0;
    ctx->http_status = 0;
    for (;;) {
        uint64_t now = now_ms(), next;
        if (!now || now - start > 120000U) { rc = COG_ERROR_TIMEOUT; break; }
        rc = cog_net_service(ctx->net, now, &next);
        if (rc != COG_OK) break;
        cog_net_response_t response;
        rc = cog_net_peek_request(ctx->net, id, &response);
        if (rc == COG_ERROR_AGAIN) {
            const struct timespec delay = {0,2000000L};
            (void)nanosleep(&delay,NULL);
            continue;
        }
        if (rc != COG_OK) break;
        if (response.http_status) ctx->http_status = response.http_status;
        if (response.outcome != COG_OK) { rc = response.outcome; break; }
        if (response.http_status && (response.http_status < 200 || response.http_status >= 300)) {
            rc = (response.http_status == 403 || response.http_status == 401) ? COG_ERROR_DENIED :
                response.http_status == 410 ? COG_ERROR_NOT_FOUND : COG_ERROR_UNAVAILABLE;
            break;
        }
        if (writer) rc = cog_store_media_write(writer, response.chunk, response.chunk_len);
        else if (response.chunk_len > sizeof(ctx->response) - ctx->response_bytes) rc = COG_ERROR_LIMIT;
        else if (response.chunk_len) {
            memcpy(ctx->response + ctx->response_bytes, response.chunk, response.chunk_len);
            ctx->response_bytes += response.chunk_len;
        }
        if (rc != COG_OK) break;
        rc = cog_net_ack(ctx->net, id, response.sequence);
        if (rc != COG_OK || response.is_complete) break;
    }
    cog_result_t release = cog_net_request_release(ctx->net, id);
    return rc == COG_OK ? release : rc;
}

static cog_result_t connection(video_command *ctx, bool start)
{
    const cog_settings_profile_t *p = &ctx->selection.profile;
    if (strcmp(p->contract, "openrouter.chat-completions")) return COG_ERROR_UNSUPPORTED;
    if (start && (!(p->model_modalities & COG_MODEL_CAPABILITY_VIDEO_OUTPUT) ||
            ((p->model_modalities & COG_MODEL_INPUT_KNOWN) && !(p->model_modalities & COG_MODEL_CAPABILITY_TEXT_INPUT))))
        return COG_ERROR_UNSUPPORTED;
    if (!*p->model || p->model[strcspn(p->model, "\r\n")] || strncmp(p->base_url,"https://",8))
        return COG_ERROR_INVALID_ARG;
    ctx->endpoint.base_url = p->base_url;
    if (*p->credential_ref) {
        if (strncmp(p->credential_ref, "env:", 4)) return COG_ERROR_UNSUPPORTED;
        ctx->endpoint.token = getenv(p->credential_ref+4);
        if (!ctx->endpoint.token || !*ctx->endpoint.token) return COG_ERROR_DENIED;
    }
    cog_net_config_t net = {.max_connections=1U, .host_runtime_initialized=true,
        .dependency_memory=COG_NET_DEPENDENCY_MEMORY_DYNAMIC,.ca_bundle=*p->ca_bundle ? p->ca_bundle : NULL};
    return cog_net_new(&ctx->net, &net);
}

static cog_result_t record_failed_turn(video_command *ctx);

static cog_result_t submit(video_command *ctx, const char *prompt)
{
    size_t bytes = strlen(prompt);
    if (!bytes || bytes > 16384U) return COG_ERROR_INVALID_ARG;
    const cog_session_config_t cfg = {.id=VIDEO_SESSION,.max_nodes=4U,.max_payload_bytes=65536U,.max_turn_events=1U};
    cog_result_t rc = cog_session_new(&ctx->session, &cfg);
    cog_message_part_t text = {.kind=COG_PART_TEXT,.text=prompt,.text_len=bytes};
    cog_message_t msg = {.role=COG_MESSAGE_ROLE_USER,.parts=&text,.part_count=1U,.requested_outputs=COG_OUTPUT_VIDEO};
    if (rc == COG_OK) rc = cog_session_append(ctx->session, &msg, NULL);
    if (rc == COG_OK) rc = cog_session_start_turn_request(ctx->session);
    if (rc == COG_OK) rc = cog_store_save(ctx->store, ctx->session);
    if (rc != COG_OK) return rc;
    strcpy(ctx->receipt.base, ctx->selection.profile.base_url);
    strcpy(ctx->receipt.model, ctx->selection.profile.model);
    rc = save_receipt(ctx,"intent");
    if (rc != COG_OK) return rc;
    cog_request_id_t id;
    rc = cog_video_submit(ctx->net,&ctx->endpoint,ctx->receipt.model,prompt,bytes,ctx->scratch,sizeof(ctx->scratch),&id);
    if (rc != COG_OK) {
        cog_result_t saved = save_receipt(ctx,"refused");
        if (saved == COG_OK) (void)record_failed_turn(ctx);
        return saved == COG_OK ? rc : saved;
    }
    rc = collect(ctx,id,NULL);
    if (rc != COG_OK) {
        /* Explicit client-error HTTP
         * responses cannot have accepted the generation. A lost or malformed
         * success response leaves the original intent untouched. */
        if (ctx->http_status == 400 || ctx->http_status == 401 || ctx->http_status == 403 ||
            ctx->http_status == 404 || ctx->http_status == 422 || ctx->http_status == 429) {
            rc = save_receipt(ctx,"refused");
            return rc == COG_OK ? record_failed_turn(ctx) : rc;
        }
        return COG_ERROR_INDETERMINATE;
    }
    cog_video_job_t job;
    if (rc == COG_OK) rc = cog_video_job_decode(ctx->receipt.base,NULL,ctx->response,ctx->response_bytes,
                                                ctx->scratch,sizeof(ctx->scratch),&job);
    if (rc != COG_OK) return COG_ERROR_INDETERMINATE;
    strcpy(ctx->receipt.job,job.id);
    rc = save_receipt(ctx,"accepted");
    if (rc != COG_OK) return COG_ERROR_INDETERMINATE;
    puts(job.id);
    return COG_OK;
}

static cog_result_t publish(video_command *ctx)
{
    const cog_node_data_t *tip = cog_node_data(cog_session_active(ctx->session));
    if (!tip || !tip->message) return COG_ERROR_INVALID_STATE;
    const char *mime;
    size_t bytes;
    cog_result_t rc = cog_store_media_info(ctx->store,VIDEO_SESSION,ctx->receipt.asset,&mime,&bytes);
    if (rc != COG_OK) return rc;
    if (strcmp(mime,"video/mp4")) return COG_ERROR_PROTOCOL;
    if (tip->message->role == COG_MESSAGE_ROLE_USER) {
        cog_message_part_t part = {.kind=COG_PART_VIDEO,.mime_type=mime,.asset_id=ctx->receipt.asset,.byte_size=bytes};
        cog_message_t msg = {.role=COG_MESSAGE_ROLE_ASSISTANT,.parts=&part,.part_count=1U};
        rc = cog_session_append(ctx->session,&msg,NULL);
        if (rc == COG_OK) rc = cog_store_save(ctx->store,ctx->session);
    } else if (tip->message->role != COG_MESSAGE_ROLE_ASSISTANT || tip->message->part_count != 1U ||
               tip->message->parts[0].kind != COG_PART_VIDEO || strcmp(tip->message->parts[0].asset_id,ctx->receipt.asset))
        return COG_ERROR_INVALID_STATE;
    if (rc == COG_OK && strcmp(ctx->receipt.phase,"completed")) rc = save_receipt(ctx,"completed");
    if (rc == COG_OK) puts(ctx->receipt.asset);
    return rc;
}

static cog_result_t download(video_command *ctx, const cog_video_job_t *job)
{
    cog_media_writer_t *writer = NULL;
    cog_result_t rc = cog_store_media_begin(ctx->store,VIDEO_SESSION,"video/mp4",COG_STORE_MEDIA_MAX_BYTES,&writer);
    cog_request_id_t id;
    if (rc == COG_OK) rc = cog_video_download(ctx->net,&ctx->endpoint,job,&id);
    if (rc == COG_OK) rc = collect(ctx,id,writer);
    size_t bytes;
    if (rc == COG_OK) rc = cog_store_media_finish(writer,ctx->receipt.asset,&bytes);
    cog_store_media_abort(writer);
    if (rc == COG_OK) rc = save_receipt(ctx,"prepared");
    return rc == COG_OK ? publish(ctx) : rc;
}

static cog_result_t export_video(video_command *ctx)
{
    if (strcmp(ctx->receipt.phase,"completed")) return COG_ERROR_INVALID_STATE;
    unsigned char page[16384];
    size_t total, n, position = 0;
    do {
        cog_result_t rc = cog_store_media_read(ctx->store,VIDEO_SESSION,ctx->receipt.asset,position,
                                               page,sizeof(page),&n,&total);
        if (rc != COG_OK) return rc;
        if (fwrite(page,1,n,stdout) != n) return COG_ERROR_IO;
        position += n;
    } while (position < total);
    return fflush(stdout) ? COG_ERROR_IO : COG_OK;
}

static cog_result_t record_failed_turn(video_command *ctx)
{
    const char *phase = ctx->receipt.phase;
    cog_message_status_t status = !strcmp(phase, "cancelled") ? COG_MESSAGE_CANCELLED : COG_MESSAGE_FAILED;
    const cog_node_data_t *tip = cog_node_data(cog_session_active(ctx->session));
    if (!tip || !tip->message) return COG_ERROR_PROTOCOL;
    if (tip->message->role == COG_MESSAGE_ROLE_USER) {
        char reason[64];
        int n = snprintf(reason, sizeof(reason), "Video generation %s.", phase);
        if (n < 0 || (size_t)n >= sizeof(reason)) return COG_ERROR_LIMIT;
        cog_message_t message = {.role=COG_MESSAGE_ROLE_ASSISTANT, .status=status, .content=reason, .content_len=(size_t)n};
        cog_result_t rc = cog_session_append(ctx->session, &message, NULL);
        if (rc == COG_OK) rc = cog_store_save(ctx->store, ctx->session);
        if (rc != COG_OK) return rc;
    } else if (tip->message->role != COG_MESSAGE_ROLE_ASSISTANT || tip->message->status != status) {
        return COG_ERROR_INVALID_STATE;
    }
    fprintf(stderr, "Video generation %s.\n", phase);
    return status == COG_MESSAGE_CANCELLED ? COG_ERROR_ABORTED : COG_ERROR_UNAVAILABLE;
}

static cog_result_t resume(video_command *ctx, bool single_poll)
{
    video_receipt *r = &ctx->receipt;
    if (!strcmp(r->phase,"intent")) return COG_ERROR_INDETERMINATE;
    if (strcmp(r->base,ctx->selection.profile.base_url) || strcmp(r->model,ctx->selection.profile.model))
        return COG_ERROR_INVALID_STATE;
    cog_result_t rc = cog_store_load(ctx->store,VIDEO_SESSION,&ctx->session);
    if (rc != COG_OK) return rc;
    if (!strcmp(r->phase,"prepared") || !strcmp(r->phase,"completed")) return publish(ctx);
    if (strcmp(r->phase,"accepted")) return record_failed_turn(ctx);
    uint64_t start = now_ms();
    for (;;) {
        cog_video_job_t job;
        cog_request_id_t id;
        rc = cog_video_poll(ctx->net,&ctx->endpoint,r->job,&id);
        if (rc == COG_OK) rc = collect(ctx,id,NULL);
        if (rc == COG_OK) rc = cog_video_job_decode(r->base,r->job,ctx->response,ctx->response_bytes,
                                                    ctx->scratch,sizeof(ctx->scratch),&job);
        if (rc != COG_OK) return rc;
        if (job.status == COG_VIDEO_COMPLETED) return download(ctx,&job);
        if (job.status >= COG_VIDEO_FAILED) {
            static const char *const terminal[] = {"failed","cancelled","expired"};
            const char *status = terminal[(size_t)(job.status - COG_VIDEO_FAILED)];
            rc = save_receipt(ctx,status);
            return rc == COG_OK ? record_failed_turn(ctx) : rc;
        }
        if (single_poll) { puts(job.status == COG_VIDEO_PENDING ? "pending" : "in_progress"); return COG_OK; }
        if (now_ms() - start >= 1800000U) return COG_ERROR_TIMEOUT;
        const struct timespec wait = {10,0};
        (void)nanosleep(&wait,NULL);
    }
}

int cog_cli_video_command(int argc, char **argv)
{
    bool start = argc == 4 && !strcmp(argv[0],"start");
    bool poll = (argc == 3 || (argc == 4 && !strcmp(argv[3],"--once"))) && !strcmp(argv[0],"resume");
    bool export = argc == 2 && !strcmp(argv[0],"export");
    bool help = argc == 1 && !strcmp(argv[0],"--help");
    if (!start && !poll && !export) {
        fputs("Usage: cog video start PROFILE NEW_JOB_DIRECTORY PROMPT\n"
              "       cog video resume PROFILE JOB_DIRECTORY [--once]\n"
              "       cog video export JOB_DIRECTORY > output.mp4\n",help ? stdout : stderr);
        return help ? 0 : 2;
    }
    video_command *ctx = calloc(1,sizeof(*ctx));
    if (!ctx) return 1;
    ctx->dir = -1;
    const char *path = export ? argv[1] : argv[2];
    cog_result_t rc = COG_OK;
    bool initialized = false;
    if (!export) {
        cog_cli_options_t options = {0};
        rc = cog_cli_load_selection(argv[1],NULL,&options,&ctx->selection);
        if (rc == COG_OK) {
            initialized = curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK;
            rc = initialized ? connection(ctx,start) : COG_ERROR_UNAVAILABLE;
        }
    }
    if (rc == COG_OK) rc = open_directory(ctx,path,start);
    if (rc == COG_OK && !start) rc = load_receipt(ctx);
    if (rc == COG_OK) rc = start ? submit(ctx,argv[3]) : poll ? resume(ctx,argc == 4) : export_video(ctx);
    if (rc != COG_OK) {
        if (rc == COG_ERROR_INDETERMINATE)
            fputs("Video submission outcome is uncertain. Check the provider's job history before starting another job.\n",stderr);
        else fprintf(stderr,"Video operation failed with %s.\n",cog_cli_result_name(rc));
    }
    cog_session_free(ctx->session);
    cog_store_free(ctx->store);
    cog_net_free(ctx->net);
    if (ctx->dir >= 0) close(ctx->dir);
    free(ctx);
    if (initialized) curl_global_cleanup();
    return rc == COG_OK ? 0 : 1;
}
