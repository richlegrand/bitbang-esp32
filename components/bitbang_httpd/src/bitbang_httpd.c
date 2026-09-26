/*
 * SWSP <-> loopback HTTP bridge. See bitbang_httpd.h for why.
 *
 * One SWSP stream becomes one HTTP request. The data-channel task only ever
 * enqueues; a worker does the request, because esp_http_client blocks and a
 * streaming response does not end until the client goes away.
 */

#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_http_client.h"
#include "cJSON.h"
#include "bitbang_httpd.h"
#include "bitbang_verify.h"
#include "bitbang_httpd_direct.h"
#include "bitbang_settings.h"
#include "bitbang_console.h"
#include "esp_ota_ops.h"
#include "esp_app_desc.h"
#include "esp_image_format.h"
#include "esp_system.h"

static const char *TAG = "bitbang_httpd";

#define SWSP_HEADER        8
#define SWSP_FLAG_SYN      0x0001
#define SWSP_FLAG_MORE     0x0002
#define SWSP_FLAG_FIN      0x0004
#define SWSP_FLAG_DAT      0x0000

/* Concurrent bridged requests. Dropped to 1 while chasing what turned out
 * to be the SCTP MTU: four workers produced 2KB frames that fragmented and
 * were discarded, which looked like a concurrency bug and was not. Sends
 * are serialised through the sender task regardless, which is what the
 * shared spa struct in sctpSessionWriteMessage actually requires. */
/* Sized per mode, because a worker is held for very different spans in each.
 *
 * LOOPBACK runs the whole request through esp_http_client on the worker, and
 * a streaming response does not end until the client goes away -- so one
 * worker is occupied for the life of each stream. Four allows three
 * concurrent streams with one still free, which is what the pool was built
 * for.
 *
 * DIRECT hands the request to httpd and returns; the response is written by
 * httpd's own task. A worker is held only while a request body arrives, so
 * the count has to cover concurrent uploads and nothing else. Two, because an
 * OTA POST holds one for the whole image and something else should still be
 * able to reach the settings page while that runs.
 *
 * Four in DIRECT was 32 KB of internal RAM reserved at init, held whether or
 * not anything ever connected, for a requirement that mode does not have --
 * the largest single claim on the scarce pool. Measured peak concurrency in
 * DIRECT was 1. */
#define DEFAULT_WORKERS_DIRECT    2
#define DEFAULT_WORKERS_LOOPBACK  4
#define DEFAULT_STACK      (8 * 1024)
#define MAX_STREAMS        16
/* Bytes read from the local server, and so the SWSP payload size. Each
 * chunk costs a read, a frame and an SCTP message, so a 40KB image is 5
 * frames here and was 40 at 1KB.
 *
 * 8KB was undeliverable before the SCTP write path learned to wait for
 * buffer space: frames left with no error and nothing arrived. Small
 * frames were pacing the sender by accident. */
#define BODY_CHUNK_MAX     8192
#define PEER_ID_MAX        64

/* Cap on a body we have to buffer because its length was not declared.
 * Large enough for the uploads an embedded app is likely to accept, small
 * enough that a runaway request cannot take the heap with it. */
#define BODY_BUFFER_MAX    (512 * 1024)

/* A request the data-channel task has parked for a worker. Request bodies
 * arrive as later frames, so the worker waits on body_q rather than getting
 * everything up front. */
typedef struct {
    bool        in_use;
    uint32_t    stream;
    char        peer_id[PEER_ID_MAX];
    void       *dc;
    char       *method;      /* heap, owned here */
    char       *path;        /* heap, owned here */
    cJSON      *headers;     /* heap, owned here */
    int         content_length;   /* -1 when unknown */
    QueueHandle_t body_q;    /* struct body_chunk *, NULL when there is no body */
    int64_t     t0;          /* when the SYN arrived, for end-to-end timing */
    volatile bool cancelled;
} stream_t;

struct body_chunk {
    uint8_t *data;   /* NULL marks end of body */
    size_t   len;
};

static struct {
    bitbang_httpd_config_t cfg;
    QueueHandle_t   work_q;          /* stream_t * */
    SemaphoreHandle_t lock;
    stream_t        streams[MAX_STREAMS];
    bool            started;
} g;

/* -- stream table -- */

static stream_t *stream_find(const char *peer_id, uint32_t stream)
{
    for (int i = 0; i < MAX_STREAMS; i++) {
        stream_t *s = &g.streams[i];
        if (s->in_use && s->stream == stream &&
            strncmp(s->peer_id, peer_id, PEER_ID_MAX) == 0) {
            return s;
        }
    }
    return NULL;
}

static stream_t *stream_alloc(void)
{
    for (int i = 0; i < MAX_STREAMS; i++) {
        if (!g.streams[i].in_use) {
            memset(&g.streams[i], 0, sizeof(g.streams[i]));
            g.streams[i].in_use = true;
            g.streams[i].content_length = -1;
            return &g.streams[i];
        }
    }
    return NULL;
}

static void stream_free(stream_t *s)
{
    if (s->body_q) {
        struct body_chunk c;
        while (xQueueReceive(s->body_q, &c, 0) == pdTRUE) {
            free(c.data);
        }
        vQueueDelete(s->body_q);
    }
    free(s->method);
    free(s->path);
    cJSON_Delete(s->headers);
    memset(s, 0, sizeof(*s));
}

/* -- response side -- */

/* Collected by the event handler while esp_http_client reads the response
 * head, then sent as the SWSP response SYN. */
struct resp_ctx {
    cJSON *headers;
};

static esp_err_t on_client_event(esp_http_client_event_t *evt)
{
    struct resp_ctx *r = (struct resp_ctx *) evt->user_data;
    if (evt->event_id == HTTP_EVENT_ON_HEADER && r != NULL && r->headers != NULL) {
        /* Hop-by-hop headers describe the loopback connection, not the
         * response, and SWSP does its own framing. Passing them through
         * would tell the browser to expect a transfer encoding that is no
         * longer there. */
        if (strcasecmp(evt->header_key, "Transfer-Encoding") != 0 &&
            strcasecmp(evt->header_key, "Connection") != 0 &&
            strcasecmp(evt->header_key, "Keep-Alive") != 0) {
            cJSON_AddStringToObject(r->headers, evt->header_key, evt->header_value);
        }
    }
    return ESP_OK;
}

static int send_response_syn(stream_t *s, int status, cJSON *headers)
{
    cJSON *meta = cJSON_CreateObject();
    if (meta == NULL) {
        return -1;
    }
    cJSON_AddNumberToObject(meta, "status", status);
    cJSON_AddItemToObject(meta, "headers", headers);   /* meta takes ownership */

    char *s_meta = cJSON_PrintUnformatted(meta);
    cJSON_Delete(meta);
    if (s_meta == NULL) {
        return -1;
    }
    int rc = bitbang_swsp_send_frame(s->peer_id, s->dc, s->stream,
                                     SWSP_FLAG_SYN, s_meta, strlen(s_meta));
    cJSON_free(s_meta);
    return rc;
}

static void send_error(stream_t *s, int status, const char *msg)
{
    cJSON *h = cJSON_CreateObject();
    if (h != NULL) {
        cJSON_AddStringToObject(h, "Content-Type", "text/plain; charset=utf-8");
    }
    if (send_response_syn(s, status, h) == 0) {
        bitbang_swsp_send_frame(s->peer_id, s->dc, s->stream,
                                SWSP_FLAG_DAT, msg, strlen(msg));
        bitbang_swsp_send_frame(s->peer_id, s->dc, s->stream,
                                SWSP_FLAG_FIN, "", 0);
    }
}

/* -- the worker -- */

static void copy_request_headers(esp_http_client_handle_t c, stream_t *s)
{
    if (s->headers == NULL) {
        return;
    }
    const cJSON *h = NULL;
    cJSON_ArrayForEach(h, s->headers) {
        if (h->string == NULL || !cJSON_IsString(h)) {
            continue;
        }
        /* Host is set from the URL; letting the browser's Host through would
         * name a machine this request is not going to. */
        if (strcasecmp(h->string, "Host") == 0) {
            continue;
        }
        esp_http_client_set_header(c, h->string, cJSON_GetStringValue(h));
    }
}

/* Read the whole body before contacting the local server.
 *
 * Needed because the browser reports contentLength 0 for an XHR upload, and
 * esp_http_server takes its body length from Content-Length: httpd_parse.c
 * turns the parser's -1 -- what chunked encoding produces -- into 0, so a
 * chunked request body reads as empty. There is nothing to stream into
 * unless the length is known up front, so when it is not, find it out.
 *
 * Returns the buffer and sets *out_len; NULL with *out_len 0 means an empty
 * body, NULL with *out_len non-zero means it failed. */
static uint8_t *collect_body(stream_t *s, size_t *out_len)
{
    uint8_t *buf = NULL;
    size_t len = 0, cap = 0;
    *out_len = 0;

    for (;;) {
        struct body_chunk chunk;
        if (xQueueReceive(s->body_q, &chunk, pdMS_TO_TICKS(30000)) != pdTRUE) {
            ESP_LOGW(TAG, "stream %u: timed out collecting the request body",
                     (unsigned) s->stream);
            free(buf);
            *out_len = 1;
            return NULL;
        }
        if (chunk.data == NULL) {
            break;                      /* end of body */
        }
        if (len + chunk.len > BODY_BUFFER_MAX) {
            ESP_LOGW(TAG, "stream %u: body over %u bytes, refusing",
                     (unsigned) s->stream, (unsigned) BODY_BUFFER_MAX);
            free(chunk.data);
            free(buf);
            *out_len = 1;
            return NULL;
        }
        if (len + chunk.len > cap) {
            size_t want = (cap == 0) ? 4096 : cap * 2;
            while (want < len + chunk.len) {
                want *= 2;
            }
            uint8_t *grown = heap_caps_realloc(buf, want,
                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (grown == NULL) {
                grown = realloc(buf, want);
            }
            if (grown == NULL) {
                free(chunk.data);
                free(buf);
                *out_len = 1;
                return NULL;
            }
            buf = grown;
            cap = want;
        }
        memcpy(buf + len, chunk.data, chunk.len);
        len += chunk.len;
        free(chunk.data);
    }

    *out_len = len;
    return buf;
}

/* Pull the request body off body_q and write it to the local server. */
static int write_request_body(esp_http_client_handle_t c, stream_t *s)
{
    size_t total = 0;
    if (s->body_q == NULL) {
        ESP_LOGW(TAG, "stream %u: no body queue, sending an empty body",
                 (unsigned) s->stream);
        return 0;
    }
    for (;;) {
        struct body_chunk chunk;
        if (xQueueReceive(s->body_q, &chunk, pdMS_TO_TICKS(30000)) != pdTRUE) {
            ESP_LOGW(TAG, "stream %u: timed out waiting for request body",
                     (unsigned) s->stream);
            return -1;
        }
        if (chunk.data == NULL) {
            ESP_LOGI(TAG, "stream %u: wrote %u body bytes",
                     (unsigned) s->stream, (unsigned) total);
            return 0;            /* end of body */
        }
        int written = 0;
        while (written < (int) chunk.len) {
            int n = esp_http_client_write(c, (const char *) chunk.data + written,
                                          chunk.len - written);
            if (n < 0) {
                free(chunk.data);
                return -1;
            }
            written += n;
        }
        total += chunk.len;
        free(chunk.data);
    }
}

/* GET /__bitbang/console[?tail=N] -- the backlog, oldest first.
 *
 * Sent in chunks rather than assembled: the ring can be a megabyte and the
 * whole point of a bounded buffer is not to need a second one the same size.
 * A DAT frame per chunk is what every other body on this bridge does.
 *
 * This is the history only, and it ends. Live output needs a stream that stays
 * open, which is the next piece of work -- a viewer is expected to take this
 * backlog and then follow. */
static void serve_console_backlog(stream_t *s, const char *query)
{
    uint64_t head  = bitbang_console_head();
    uint64_t first = bitbang_console_first();

    /* ?tail=N caps how far back to go. Absent means everything retained. */
    uint64_t tail = head - first;
    if (query != NULL) {
        const char *t = strstr(query, "tail=");
        if (t != NULL && (t == query || t[-1] == '&')) {
            uint64_t n = strtoull(t + 5, NULL, 10);
            if (n < tail) {
                tail = n;
            }
        }
    }
    uint64_t cursor = head - tail;

    cJSON *h = cJSON_CreateObject();
    if (h != NULL) {
        cJSON_AddStringToObject(h, "Content-Type", "text/plain; charset=utf-8");
        /* So a viewer can follow from where this left off rather than guessing
         * or re-reading. */
        char seq[24];
        snprintf(seq, sizeof(seq), "%llu", (unsigned long long) head);
        cJSON_AddStringToObject(h, "X-BitBang-Console-Head", seq);
    }
    if (send_response_syn(s, 200, h) != 0) {
        return;
    }

    char buf[1024];
    size_t total = 0;
    for (;;) {
        size_t n = bitbang_console_read(&cursor, buf, sizeof(buf), NULL);
        if (n == 0) {
            break;
        }
        if (bitbang_swsp_send_frame(s->peer_id, s->dc, s->stream,
                                    SWSP_FLAG_DAT, buf, n) != 0) {
            break;
        }
        total += n;
    }
    bitbang_swsp_send_frame(s->peer_id, s->dc, s->stream, SWSP_FLAG_FIN, "", 0);
    ESP_LOGI(TAG, "stream %u: console backlog, %u bytes to seq %llu",
             (unsigned) s->stream, (unsigned) total, (unsigned long long) head);
}

static const char *ota_state_name(esp_ota_img_states_t st)
{
    switch (st) {
    case ESP_OTA_IMG_NEW:            return "new";
    case ESP_OTA_IMG_PENDING_VERIFY: return "pending-verify";
    case ESP_OTA_IMG_VALID:          return "valid";
    case ESP_OTA_IMG_INVALID:        return "invalid";
    case ESP_OTA_IMG_ABORTED:        return "aborted";
    default:                         return "undefined";
    }
}

/* GET /__bitbang/ota -- what is running, and where an update would go.
 *
 * Worth answering separately from the write, because "pending-verify" is
 * otherwise invisible: the only way to learn whether an image had been
 * accepted was to reset the device and see which slot came back, which
 * destroys the thing it was measuring when the answer is no. */
static void serve_ota_status(stream_t *s)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_partition_t *target = esp_ota_get_next_update_partition(NULL);
    const esp_app_desc_t *app = esp_app_get_description();

    cJSON *o = cJSON_CreateObject();
    if (o == NULL) {
        send_error(s, 500, "bitbang: out of memory\n");
        return;
    }

    if (running != NULL) {
        esp_ota_img_states_t st;
        cJSON_AddStringToObject(o, "running", running->label);
        if (esp_ota_get_state_partition(running, &st) == ESP_OK) {
            cJSON_AddStringToObject(o, "state", ota_state_name(st));
        }
    }

    /* Absent when the table has one app slot. The page reads it as "this
     * build cannot update itself" rather than offering a doomed upload. */
    if (target != NULL) {
        cJSON_AddStringToObject(o, "target", target->label);
        cJSON_AddNumberToObject(o, "target_size", (double) target->size);
    }

    if (app != NULL) {
        char sha[sizeof(app->app_elf_sha256) * 2 + 1];
        for (size_t i = 0; i < sizeof(app->app_elf_sha256); i++) {
            snprintf(sha + i * 2, 3, "%02x", app->app_elf_sha256[i]);
        }
        cJSON_AddStringToObject(o, "version", app->version);
        cJSON_AddStringToObject(o, "project", app->project_name);
        cJSON_AddStringToObject(o, "date", app->date);
        cJSON_AddStringToObject(o, "time", app->time);
        cJSON_AddStringToObject(o, "idf", app->idf_ver);
        cJSON_AddStringToObject(o, "sha256", sha);
    }

    char *body = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);

    cJSON *h = cJSON_CreateObject();
    if (h != NULL) {
        cJSON_AddStringToObject(h, "Content-Type", "application/json");
    }
    if (send_response_syn(s, 200, h) == 0 && body != NULL) {
        bitbang_swsp_send_frame(s->peer_id, s->dc, s->stream, SWSP_FLAG_DAT,
                                body, strlen(body));
    }
    bitbang_swsp_send_frame(s->peer_id, s->dc, s->stream, SWSP_FLAG_FIN, "", 0);
    cJSON_free(body);
}

/* POST /__bitbang/ota -- write a firmware image to the inactive slot.
 *
 * Streamed into flash, never assembled. collect_body caps at 512 KB and an
 * image is several times that, so buffering is not merely wasteful here, it
 * cannot work.
 *
 * The new image is not trusted yet when this returns. It boots on probation
 * and the bootloader puts the old one back on the next reset unless the app
 * marks itself valid -- which the example does only once signaling registers,
 * so an image that cannot be reached undoes itself. See
 * mark_running_image_valid. */
static volatile bool s_ota_active;

bool bitbang_httpd_ota_active(void)
{
    return s_ota_active;
}

static void serve_ota(stream_t *s)
{
    if (strcasecmp(s->method, "GET") == 0) {
        serve_ota_status(s);
        return;
    }
    if (strcasecmp(s->method, "POST") != 0) {
        send_error(s, 405, "bitbang: GET for status, POST a firmware image\n");
        return;
    }
    if (s->body_q == NULL) {
        send_error(s, 400, "bitbang: no image in the request\n");
        return;
    }

    const esp_partition_t *target = esp_ota_get_next_update_partition(NULL);
    if (target == NULL) {
        /* A single-slot partition table. Worth saying plainly: the fix is a
         * table with two app slots, not a retry. */
        send_error(s, 501, "bitbang: no OTA partition; this build cannot update itself\n");
        return;
    }

    esp_ota_handle_t handle = 0;
    esp_err_t err = ESP_OK;
    size_t written = 0;
    bool began = false;
    char detail[96] = "";

    /* Raised before the first byte is read rather than at the first write, so
     * anything standing down has done so by the time flash is being
     * programmed. Cleared only if the update fails: a successful one restarts
     * the device, and nothing should resume in the window before that. */
    s_ota_active = true;

    for (;;) {
        struct body_chunk chunk;
        if (xQueueReceive(s->body_q, &chunk, pdMS_TO_TICKS(30000)) != pdTRUE) {
            snprintf(detail, sizeof(detail), "timed out after %u bytes",
                     (unsigned) written);
            err = ESP_ERR_TIMEOUT;
            break;
        }
        if (chunk.data == NULL) {
            break;                              /* end of body */
        }

        /* Check the header before erasing anything. esp_ota_begin wipes the
         * inactive slot, so beginning on a stream that turns out to be a JPEG
         * costs the fallback image for no reason. The magic byte is the first
         * thing in an esp_image_header_t. */
        if (!began) {
            if (chunk.len < 1 || chunk.data[0] != ESP_IMAGE_HEADER_MAGIC) {
                free(chunk.data);
                snprintf(detail, sizeof(detail), "not a firmware image");
                err = ESP_ERR_INVALID_ARG;
                break;
            }
            err = esp_ota_begin(target, OTA_WITH_SEQUENTIAL_WRITES, &handle);
            if (err != ESP_OK) {
                free(chunk.data);
                snprintf(detail, sizeof(detail), "could not open %s", target->label);
                break;
            }
            began = true;
            ESP_LOGI(TAG, "ota: writing to %s", target->label);
        }

        err = esp_ota_write(handle, chunk.data, chunk.len);
        free(chunk.data);
        if (err != ESP_OK) {
            snprintf(detail, sizeof(detail), "write failed at %u bytes",
                     (unsigned) written);
            break;
        }
        written += chunk.len;
    }

    if (err == ESP_OK && !began) {
        snprintf(detail, sizeof(detail), "empty image");
        err = ESP_ERR_INVALID_SIZE;
    }
    if (err == ESP_OK) {
        /* Validates the image it just wrote, including its checksum, so a
         * truncated upload is refused here rather than at the next boot. */
        err = esp_ota_end(handle);
        began = false;
        if (err != ESP_OK) {
            snprintf(detail, sizeof(detail), "image is not valid (%s)",
                     esp_err_to_name(err));
        }
    }
    if (began) {
        esp_ota_abort(handle);
    }
    if (err == ESP_OK) {
        err = esp_ota_set_boot_partition(target);
        if (err != ESP_OK) {
            snprintf(detail, sizeof(detail), "could not select %s", target->label);
        }
    }

    cJSON *o = cJSON_CreateObject();
    if (o != NULL) {
        cJSON_AddBoolToObject(o, "ok", err == ESP_OK);
        cJSON_AddNumberToObject(o, "bytes", (double) written);
        cJSON_AddStringToObject(o, "partition", target->label);
        if (err == ESP_OK) {
            cJSON_AddStringToObject(o, "next", "rebooting");
        } else {
            cJSON_AddStringToObject(o, "error", detail[0] ? detail : esp_err_to_name(err));
        }
    }
    char *body = o ? cJSON_PrintUnformatted(o) : NULL;
    cJSON_Delete(o);

    cJSON *h = cJSON_CreateObject();
    if (h != NULL) {
        cJSON_AddStringToObject(h, "Content-Type", "application/json");
    }
    if (send_response_syn(s, err == ESP_OK ? 200 : 400, h) == 0 && body != NULL) {
        bitbang_swsp_send_frame(s->peer_id, s->dc, s->stream, SWSP_FLAG_DAT,
                                body, strlen(body));
    }
    bitbang_swsp_send_frame(s->peer_id, s->dc, s->stream, SWSP_FLAG_FIN, "", 0);
    cJSON_free(body);

    if (err != ESP_OK) {
        /* No restart is coming, so let whatever stood down pick back up. */
        s_ota_active = false;
        ESP_LOGE(TAG, "ota: %s", detail[0] ? detail : esp_err_to_name(err));
        return;
    }

    /* Reboot after the reply, not before it. The response and its FIN have to
     * reach the browser through SCTP first, or the page is left guessing
     * whether the update it just sent was accepted. */
    ESP_LOGW(TAG, "ota: %u bytes accepted, restarting into %s",
             (unsigned) written, target->label);
    vTaskDelay(pdMS_TO_TICKS(1500));
    esp_restart();
}

/* Everything under /__bitbang/ is ours; every other path belongs to the
 * application and goes through untouched.
 *
 * The check is here rather than in either bridge mode because both converge
 * on do_request -- loopback dials the sketch's server below, direct injection
 * hands httpd a session, and neither should ever see a reserved path. A
 * sketch that registers /__bitbang/settings would otherwise shadow this, and
 * the failure would look like the device not supporting config at all.
 *
 * Returns true when it answered. */
static bool serve_reserved(stream_t *s)
{
    const char *path = s->path ? s->path : "/";
    if (strncmp(path, "/__bitbang/", 11) != 0) {
        return false;
    }

    /* Split the query off before matching: /__bitbang/settings?g=Console is the
     * config path with a query, not an unknown path. */
    const char *q = strchr(path, '?');
    size_t plen = q ? (size_t)(q - path) : strlen(path);

    if (plen == strlen(BITBANG_CONSOLE_PATH) &&
        strncmp(path, BITBANG_CONSOLE_PATH, plen) == 0) {
        serve_console_backlog(s, q ? q + 1 : NULL);
        return true;
    }

    if (plen == strlen(BITBANG_OTA_PATH) &&
        strncmp(path, BITBANG_OTA_PATH, plen) == 0) {
        serve_ota(s);
        return true;
    }

    if (plen != strlen(BITBANG_SETTINGS_PATH) ||
        strncmp(path, BITBANG_SETTINGS_PATH, plen) != 0) {
        send_error(s, 404, "bitbang: no such reserved path\n");
        return true;
    }

    uint8_t *body = NULL;
    size_t body_len = 0;
    if (s->body_q != NULL) {
        body = collect_body(s, &body_len);
        if (body == NULL && body_len != 0) {
            send_error(s, 400, "bitbang: could not read the request body\n");
            return true;
        }
    }

    int status = 500;
    char *out = bitbang_settings_handle(s->method, q ? q + 1 : NULL,
                                      (const char *) body, body_len, &status);
    free(body);

    if (out == NULL) {
        send_error(s, status, "bitbang: out of memory\n");
        return true;
    }
    cJSON *h = cJSON_CreateObject();
    if (h != NULL) {
        cJSON_AddStringToObject(h, "Content-Type", "application/json");
    }
    if (send_response_syn(s, status, h) == 0) {
        bitbang_swsp_send_frame(s->peer_id, s->dc, s->stream,
                                SWSP_FLAG_DAT, out, strlen(out));
        bitbang_swsp_send_frame(s->peer_id, s->dc, s->stream,
                                SWSP_FLAG_FIN, "", 0);
    }
    ESP_LOGI(TAG, "stream %u: %s %s -> %d, %u bytes",
             (unsigned) s->stream, s->method, path, status,
             (unsigned) strlen(out));
    free(out);
    return true;
}

static void do_request(stream_t *s)
{
    char url[512];

    if (serve_reserved(s)) {
        xSemaphoreTake(g.lock, portMAX_DELAY);
        stream_free(s);
        xSemaphoreGive(g.lock);
        return;
    }

    /* DIRECT hands the request to httpd with no socket in between. The body
     * is always collected first there, since the request has to be complete
     * before the session is injected. */
    if (g.cfg.mode == BITBANG_HTTPD_DIRECT) {
        uint8_t *body = NULL;
        size_t body_len = 0;
        if (s->body_q != NULL) {
            body = collect_body(s, &body_len);
            if (body == NULL && body_len != 0) {
                send_error(s, 400, "bridge: could not read the request body\n");
                goto direct_done;
            }
        }
        if (bitbang_httpd_direct_submit(s->peer_id, s->dc, s->stream,
                                        s->method, s->path, s->headers,
                                        body, body_len, s->t0) != 0) {
            send_error(s, 503, "bridge: could not submit the request\n");
        }
        free(body);
    direct_done:
        xSemaphoreTake(g.lock, portMAX_DELAY);
        stream_free(s);
        xSemaphoreGive(g.lock);
        return;
    }

    snprintf(url, sizeof(url), "http://%s:%u%s",
             g.cfg.host, (unsigned) g.cfg.port, s->path ? s->path : "/");

    uint8_t *body = NULL;
    size_t body_len = 0;
    /* Distinct from body != NULL: an empty body collects successfully and
     * returns NULL, and the queue is drained either way. Without this the
     * streaming path runs again and waits for a terminator already taken --
     * which is why a delete, whose body is empty, hung for the full timeout
     * while an upload went through. */
    bool collected = false;
    struct resp_ctx rctx = { .headers = cJSON_CreateObject() };
    esp_http_client_config_t cc = {
        .url = url,
        .event_handler = on_client_event,
        .user_data = &rctx,
        .timeout_ms = 30000,
        .disable_auto_redirect = true,   /* the browser follows its own */
    };

    esp_http_client_handle_t c = esp_http_client_init(&cc);
    if (c == NULL) {
        send_error(s, 500, "bridge: client init failed\n");
        goto done;
    }

    esp_http_client_method_t m = HTTP_METHOD_GET;
    if (s->method != NULL) {
        if      (!strcasecmp(s->method, "POST"))   m = HTTP_METHOD_POST;
        else if (!strcasecmp(s->method, "PUT"))    m = HTTP_METHOD_PUT;
        else if (!strcasecmp(s->method, "DELETE")) m = HTTP_METHOD_DELETE;
        else if (!strcasecmp(s->method, "HEAD"))   m = HTTP_METHOD_HEAD;
        else if (!strcasecmp(s->method, "PATCH"))  m = HTTP_METHOD_PATCH;
    }
    esp_http_client_set_method(c, m);
    copy_request_headers(c, s);

    /* When the length was not declared, read the body first so it can be.
     * Chunked upload is not an option: esp_http_server would see it as an
     * empty body. */
    if (s->body_q != NULL && s->content_length <= 0) {
        body = collect_body(s, &body_len);
        collected = true;
        if (body == NULL && body_len != 0) {
            send_error(s, 400, "bridge: could not read the request body\n");
            goto done;
        }
    }

    int write_len = (s->body_q == NULL) ? 0
                    : (s->content_length > 0 ? s->content_length : (int) body_len);
    ESP_LOGI(TAG, "stream %u: open %s write_len=%d", (unsigned) s->stream, url, write_len);
    esp_err_t err = esp_http_client_open(c, write_len);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "stream %u: open %s: %s", (unsigned) s->stream, url,
                 esp_err_to_name(err));
        send_error(s, 502, "bridge: local server did not answer\n");
        goto done;
    }

    if (collected) {
        int written = 0;
        while (written < (int) body_len) {
            int n = esp_http_client_write(c, (const char *) body + written,
                                          body_len - written);
            if (n < 0) {
                send_error(s, 400, "bridge: request body failed\n");
                goto done;
            }
            written += n;
        }
        if (body_len > 0) {
            ESP_LOGI(TAG, "stream %u: wrote %u buffered body bytes",
                     (unsigned) s->stream, (unsigned) body_len);
        }
    } else if (write_request_body(c, s) != 0) {
        send_error(s, 400, "bridge: request body failed\n");
        goto done;
    }

    if (esp_http_client_fetch_headers(c) < 0) {
        send_error(s, 502, "bridge: no response head\n");
        goto done;
    }

    int status = esp_http_client_get_status_code(c);
    cJSON *headers = rctx.headers;
    rctx.headers = NULL;                       /* ownership moves */
    if (send_response_syn(s, status, headers) != 0) {
        goto done;
    }

    /* Body. esp_http_client has already undone any chunked encoding, so
     * what comes back here is the payload itself. */
    char *buf = malloc(BODY_CHUNK_MAX);
    if (buf == NULL) {
        goto done;
    }
    for (;;) {
        int n = esp_http_client_read(c, buf, BODY_CHUNK_MAX);
        if (n < 0) {
            ESP_LOGW(TAG, "stream %u: read failed", (unsigned) s->stream);
            break;
        }
        if (n == 0) {
            break;
        }
        if (s->cancelled) {
            break;
        }
        if (bitbang_swsp_send_frame(s->peer_id, s->dc, s->stream,
                                    SWSP_FLAG_DAT, buf, (size_t) n) != 0) {
            break;
        }
    }
    free(buf);
    bitbang_swsp_send_frame(s->peer_id, s->dc, s->stream, SWSP_FLAG_FIN, "", 0);
    ESP_LOGI(TAG, "stream %u: %s %s -> %d | loopback %.1f ms end to end",
             (unsigned) s->stream, s->method ? s->method : "GET",
             s->path ? s->path : "/", status,
             (esp_timer_get_time() - s->t0) / 1000.0);

done:
    free(body);
    cJSON_Delete(rctx.headers);
    if (c != NULL) {
        esp_http_client_close(c);
        esp_http_client_cleanup(c);
    }
    xSemaphoreTake(g.lock, portMAX_DELAY);
    stream_free(s);
    xSemaphoreGive(g.lock);
}

/* What the worker pool actually uses, as opposed to what it reserves.
 *
 * It reserves four tasks of DEFAULT_STACK from internal RAM, created at init
 * and held whether or not anything ever connects. That is the largest single
 * claim on the scarce pool -- ahead of the 16 KB of head[] in direct_t, which
 * is the one that had been noticed.
 *
 * Two numbers decide whether four by eight is right, and neither has ever
 * been measured: the worst stack headroom any worker reached, and how many
 * were ever busy at once.
 *
 * Moving these stacks to PSRAM would be the easy answer and is not available.
 * Workers reach esp_ota_write through serve_ota, and nvs_set_* through the
 * settings handlers; both disable the cache while flash is erased, and a task
 * whose stack is in external RAM faults the moment it touches that stack with
 * the cache off. That is why the video and offer tasks could be moved there
 * and these cannot.
 *
 * Logged only when a number worsens, since each matters once and a line per
 * request would bury everything else. The updates race across four workers,
 * which costs an occasional duplicate line and never a wrong decision. */
static volatile uint32_t s_worker_stack_min = UINT32_MAX;
static volatile uint32_t s_workers_busy, s_workers_busy_peak;

static void worker_task(void *arg)
{
    (void) arg;
    for (;;) {
        stream_t *s = NULL;
        if (xQueueReceive(g.work_q, &s, portMAX_DELAY) == pdTRUE && s != NULL) {
            uint32_t busy = ++s_workers_busy;
            if (busy > s_workers_busy_peak) {
                s_workers_busy_peak = busy;
                ESP_LOGW(TAG, "workers busy at once: %u of %u",
                         (unsigned) busy, (unsigned) g.cfg.workers);
            }

            do_request(s);
            s_workers_busy--;

            uint32_t headroom = uxTaskGetStackHighWaterMark(NULL);
            if (headroom < s_worker_stack_min) {
                s_worker_stack_min = headroom;
                ESP_LOGW(TAG, "worker stack: %u of %u bytes free at worst",
                         (unsigned) headroom, (unsigned) g.cfg.worker_stack);
            }
        }
    }
}

/* -- the data-channel side -- */

static int on_syn(const char *peer_id, void *dc, uint32_t stream,
                  uint16_t flags, const uint8_t *payload, size_t len)
{
    cJSON *req = cJSON_ParseWithLength((const char *) payload, len);
    if (req == NULL) {
        ESP_LOGW(TAG, "stream %u: request metadata is not json",
                 (unsigned) stream);
        return -1;
    }

    /* A SYN names its stream type, and only "http" (or nothing, for a v2
     * browser that predates the field) belongs to this bridge. The console is
     * a long-lived push, not a request with a response, so it never gets a
     * stream_t -- and taking one would hold a bridge slot for the life of a
     * viewer. */
    const cJSON *ty = cJSON_GetObjectItem(req, "type");
    if (cJSON_IsString(ty) &&
        strcmp(cJSON_GetStringValue(ty), "console") == 0) {
        int rc = bitbang_console_stream_open(peer_id, dc, stream, req);
        cJSON_Delete(req);
        return rc;
    }

    xSemaphoreTake(g.lock, portMAX_DELAY);
    stream_t *s = stream_alloc();
    xSemaphoreGive(g.lock);
    if (s == NULL) {
        ESP_LOGW(TAG, "stream %u: no free slot", (unsigned) stream);
        cJSON_Delete(req);
        return -1;
    }

    s->stream = stream;
    s->t0 = esp_timer_get_time();
    s->dc = dc;
    strncpy(s->peer_id, peer_id ? peer_id : "", PEER_ID_MAX - 1);

    const cJSON *m  = cJSON_GetObjectItem(req, "method");
    const cJSON *pa = cJSON_GetObjectItem(req, "pathname");
    const cJSON *cl = cJSON_GetObjectItem(req, "contentLength");
    const cJSON *ct = cJSON_GetObjectItem(req, "contentType");
    s->method = strdup(cJSON_IsString(m) ? cJSON_GetStringValue(m) : "GET");
    s->path   = strdup(cJSON_IsString(pa) ? cJSON_GetStringValue(pa) : "/");
    if (cJSON_IsNumber(cl)) {
        s->content_length = cl->valueint;
    }

    cJSON *hdrs = cJSON_GetObjectItem(req, "headers");
    if (cJSON_IsObject(hdrs)) {
        s->headers = cJSON_Duplicate(hdrs, true);
    } else {
        s->headers = cJSON_CreateObject();
    }
    if (cJSON_IsString(ct) && s->headers != NULL) {
        cJSON_AddStringToObject(s->headers, "Content-Type",
                                cJSON_GetStringValue(ct));
    }
    cJSON_Delete(req);

    ESP_LOGI(TAG, "stream %u: %s %s contentLength=%d body=%s",
             (unsigned) stream, s->method, s->path, s->content_length,
             (flags & SWSP_FLAG_FIN) ? "none" : "expected");

    /* SYN|FIN means the whole request arrived in one frame and there is no
     * body to wait for. Anything else, and DAT frames are still coming. */
    if (!(flags & SWSP_FLAG_FIN)) {
        s->body_q = xQueueCreate(8, sizeof(struct body_chunk));
        if (s->body_q == NULL) {
            xSemaphoreTake(g.lock, portMAX_DELAY);
            stream_free(s);
            xSemaphoreGive(g.lock);
            return -1;
        }
    }

    if (xQueueSend(g.work_q, &s, 0) != pdTRUE) {
        ESP_LOGW(TAG, "stream %u: work queue full", (unsigned) stream);
        send_error(s, 503, "bridge: too many requests in flight\n");
        xSemaphoreTake(g.lock, portMAX_DELAY);
        stream_free(s);
        xSemaphoreGive(g.lock);
        return -1;
    }
    return 0;
}

int bitbang_httpd_on_frame(const char *peer_id, void *dc, uint32_t stream,
                           uint16_t flags, const uint8_t *payload, size_t len)
{
    if (!g.started) {
        return -1;
    }
    if (flags & SWSP_FLAG_SYN) {
        return on_syn(peer_id, dc, stream, flags, payload, len);
    }

    /* Console streams have no stream_t, so ask before concluding this frame
     * belongs to a request that has gone away. A viewer's FIN has to reach the
     * console or its slot leaks -- the same mistake the camera's viewer table
     * made when frames stopped flowing through the path that reclaimed it. */
    if (bitbang_console_stream_frame(peer_id, stream, flags)) {
        return 0;
    }

    xSemaphoreTake(g.lock, portMAX_DELAY);
    stream_t *s = stream_find(peer_id ? peer_id : "", stream);
    QueueHandle_t q = (s != NULL) ? s->body_q : NULL;
    xSemaphoreGive(g.lock);
    if (q == NULL) {
        return -1;
    }

    struct body_chunk chunk = { .data = NULL, .len = 0 };
    if (len > 0) {
        chunk.data = malloc(len);
        if (chunk.data == NULL) {
            return -1;
        }
        memcpy(chunk.data, payload, len);
        chunk.len = len;
        if (xQueueSend(q, &chunk, pdMS_TO_TICKS(5000)) != pdTRUE) {
            free(chunk.data);
            return -1;
        }
    }
    if (flags & SWSP_FLAG_FIN) {
        struct body_chunk end = { .data = NULL, .len = 0 };
        xQueueSend(q, &end, pdMS_TO_TICKS(5000));
    }
    return 0;
}

void bitbang_httpd_forget_peer(const char *peer_id)
{
    if (!g.started || peer_id == NULL) {
        return;
    }
    xSemaphoreTake(g.lock, portMAX_DELAY);
    for (int i = 0; i < MAX_STREAMS; i++) {
        stream_t *s = &g.streams[i];
        if (s->in_use && strncmp(s->peer_id, peer_id, PEER_ID_MAX) == 0) {
            /* The worker owns the slot; ask it to stop rather than freeing
             * underneath it. */
            s->cancelled = true;
            if (s->body_q != NULL) {
                struct body_chunk end = { .data = NULL, .len = 0 };
                xQueueSend(s->body_q, &end, 0);
            }
        }
    }
    xSemaphoreGive(g.lock);
}

esp_err_t bitbang_httpd_bridge_start(const bitbang_httpd_config_t *cfg)
{
    if (g.started) {
        return ESP_OK;
    }
    g.cfg = cfg ? *cfg : (bitbang_httpd_config_t){ 0 };
    if (g.cfg.host == NULL)    g.cfg.host = "127.0.0.1";
    if (g.cfg.port == 0)       g.cfg.port = 80;
    if (g.cfg.workers == 0) {
        g.cfg.workers = (g.cfg.mode == BITBANG_HTTPD_DIRECT)
                        ? DEFAULT_WORKERS_DIRECT : DEFAULT_WORKERS_LOOPBACK;
    }
    if (g.cfg.mode == BITBANG_HTTPD_DIRECT) {
        if (g.cfg.server == NULL) {
            ESP_LOGE(TAG, "DIRECT mode needs the httpd handle");
            return ESP_ERR_INVALID_ARG;
        }
        esp_err_t derr = bitbang_httpd_direct_init((httpd_handle_t) g.cfg.server);
        if (derr != ESP_OK) {
            return derr;
        }
    }
    if (g.cfg.worker_stack == 0) g.cfg.worker_stack = DEFAULT_STACK;

    g.lock = xSemaphoreCreateMutex();
    g.work_q = xQueueCreate(MAX_STREAMS, sizeof(stream_t *));
    if (g.lock == NULL || g.work_q == NULL) {
        return ESP_ERR_NO_MEM;
    }

    for (int i = 0; i < g.cfg.workers; i++) {
        char name[16];
        snprintf(name, sizeof(name), "bb_http%d", i);
        if (xTaskCreate(worker_task, name, g.cfg.worker_stack, NULL, 5, NULL)
                != pdPASS) {
            return ESP_ERR_NO_MEM;
        }
    }
    g.started = true;
    bitbang_swsp_set_stream_handler(bitbang_httpd_on_frame);
    if (g.cfg.mode == BITBANG_HTTPD_DIRECT) {
        ESP_LOGI(TAG, "bridging by direct injection, %u workers",
                 (unsigned) g.cfg.workers);
    } else {
        ESP_LOGI(TAG, "bridging to http://%s:%u with %u workers",
                 g.cfg.host, (unsigned) g.cfg.port, (unsigned) g.cfg.workers);
    }
    return ESP_OK;
}
