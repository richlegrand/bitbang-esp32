/*
 * The SWSP side of the bridge, and everything under /__bitbang/. See
 * bitbang_httpd.h for the modes.
 *
 * One SWSP stream becomes one HTTP request. The data-channel task only ever
 * enqueues; a worker takes it from there. Reserved paths are answered on the
 * worker in every mode. Anything else goes to bitbang_httpd_direct.c (DIRECT),
 * through esp_http_client to the local server (LOOPBACK), or nowhere
 * (RESERVED_ONLY).
 */

#include <string.h>
#include <stdlib.h>
#include <stdatomic.h>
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
#include "bitbang_ota.h"
#include "bitbang_console.h"
#include "esp_system.h"

static const char *TAG = "bitbang_httpd";

/* Concurrent bridged requests, sized per mode, because a worker is held for
 * very different spans in each. Sends are serialised through the sender task
 * whatever the count, which is what the shared spa struct in
 * sctpSessionWriteMessage requires.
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
 * able to reach the settings page while that runs. More would each hold
 * DEFAULT_STACK of internal RAM from init on, whether or not anything ever
 * connects, for concurrency that mode does not have: measured, its peak was 1.
 *
 * RESERVED_ONLY runs the reserved handlers on the worker and nothing else, so
 * it wants what DIRECT wants and for the same reason: an OTA POST holds one for
 * the whole image, and the settings page should still answer while it does. */
#define DEFAULT_WORKERS_DIRECT    2
#define DEFAULT_WORKERS_LOOPBACK  4
#define DEFAULT_WORKERS_RESERVED  2
#define DEFAULT_STACK      (8 * 1024)
#define MAX_STREAMS        16
/* Bytes read from the local server at a time. It was the SWSP payload size
 * too, until a frame that size could not get into a send buffer that video
 * keeps full; send_body splits each read into BITBANG_SWSP_BODY_MAX frames.
 * The read stays large, since a read costs a round trip to the local server
 * and a frame does not.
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
    /* Set by forget_peer when the browser has gone. Distinct from the end of
     * the body: a body cut short by a departure is not a complete one. */
    volatile bool cancelled;
    /* Lifetime, both under g.lock. The worker is done with the slot when it
     * has answered, but the data-channel task may still be inside
     * xQueueSend on body_q -- a worker that answers a 403 or a 404 never
     * reads the body. So the slot, and the queue with it, is freed by
     * whichever of the two lets go last. */
    bool        done;        /* the worker has answered and let go */
    int         users;       /* on_frame calls between lookup and send */
} stream_t;

struct body_chunk {
    uint8_t *data;   /* NULL marks end of body */
    size_t   len;
};

/* What next_chunk found. */
typedef enum {
    CHUNK_OK,          /* *chunk holds data; the caller frees it */
    CHUNK_END,         /* the body is complete */
    CHUNK_TIMEOUT,     /* nothing for 30 s */
    CHUNK_CANCELLED,   /* the peer went away mid-body */
} chunk_rc_t;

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

/* Under g.lock. Only once no on_frame holds the queue -- see stream_t. */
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

/* The worker is finished with s. Frees it now, or leaves it for the on_frame
 * still sending into its queue, after emptying the queue so that send stops
 * waiting for room a worker will never make. */
static void stream_release(stream_t *s)
{
    xSemaphoreTake(g.lock, portMAX_DELAY);
    s->done = true;
    if (s->users == 0) {
        stream_free(s);
    } else if (s->body_q != NULL) {
        struct body_chunk c;
        while (xQueueReceive(s->body_q, &c, 0) == pdTRUE) {
            free(c.data);
        }
    }
    xSemaphoreGive(g.lock);
}

/* The next piece of the request body. Every reader of body_q goes through
 * here, so none can take a departure for the end of the body: forget_peer
 * only wakes the queue, and cancelled is what says why. */
static chunk_rc_t next_chunk(stream_t *s, struct body_chunk *chunk)
{
    if (s->cancelled) {
        return CHUNK_CANCELLED;
    }
    if (xQueueReceive(s->body_q, chunk, pdMS_TO_TICKS(30000)) != pdTRUE) {
        return s->cancelled ? CHUNK_CANCELLED : CHUNK_TIMEOUT;
    }
    if (s->cancelled) {
        free(chunk->data);
        chunk->data = NULL;
        return CHUNK_CANCELLED;
    }
    return chunk->data != NULL ? CHUNK_OK : CHUNK_END;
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
    if (evt->event_id == HTTP_EVENT_ON_HEADER && r != NULL && r->headers != NULL &&
        !bitbang_httpd_hop_by_hop(evt->header_key)) {
        bitbang_httpd_add_header(r->headers, evt->header_key, evt->header_value);
    }
    return ESP_OK;
}

/* The response head. Takes `headers`, NULL or not. */
static int send_response_syn(stream_t *s, int status, cJSON *headers)
{
    return bitbang_httpd_send_head(s->peer_id, s->dc, s->stream, status, headers);
}

static void send_fin(stream_t *s)
{
    bitbang_swsp_send_frame(s->peer_id, s->dc, s->stream, BB_SWSP_FIN, "", 0);
}

/* A response body, as DAT frames of at most BITBANG_SWSP_BODY_MAX. */
static int send_body(stream_t *s, const char *body, size_t len)
{
    while (len > 0) {
        size_t n = len < BITBANG_SWSP_BODY_MAX ? len : BITBANG_SWSP_BODY_MAX;
        int rc = bitbang_swsp_send_frame(s->peer_id, s->dc, s->stream,
                                         BB_SWSP_DAT, body, n);
        if (rc != 0) {
            return rc;
        }
        body += n;
        len -= n;
    }
    return 0;
}

/* A whole response: head, body, end. The body and the FIN follow only a head
 * that went out, since a stream that never started has nothing to end. */
static void reply(stream_t *s, int status, const char *type,
                  const char *body, size_t len)
{
    cJSON *h = cJSON_CreateObject();
    if (h != NULL) {
        cJSON_AddStringToObject(h, "Content-Type", type);
    }
    if (send_response_syn(s, status, h) == 0) {
        send_body(s, body, len);
        send_fin(s);
    }
}

static void send_error(stream_t *s, int status, const char *msg)
{
    reply(s, status, "text/plain; charset=utf-8", msg, strlen(msg));
}

/* `body` as JSON, or a 500 when it is NULL or will not print. The caller
 * still owns it. */
static void reply_json(stream_t *s, int status, const cJSON *body)
{
    char *out = body ? cJSON_PrintUnformatted(body) : NULL;
    if (out == NULL) {
        send_error(s, 500, "bitbang: out of memory\n");
        return;
    }
    /* In frames of BITBANG_SWSP_BODY_MAX: a crash excerpt is up to 16 KB. */
    reply(s, status, "application/json", out, strlen(out));
    cJSON_free(out);
}

/* -- the worker -- */

static void copy_request_headers(esp_http_client_handle_t c, stream_t *s)
{
    if (s->headers == NULL) {
        return;
    }
    const cJSON *h = NULL;
    cJSON_ArrayForEach(h, s->headers) {
        if (h->string == NULL || !cJSON_IsString(h) ||
            bitbang_httpd_skip_request_header(h->string)) {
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
        chunk_rc_t rc = next_chunk(s, &chunk);
        if (rc == CHUNK_END) {
            break;
        }
        if (rc != CHUNK_OK) {
            ESP_LOGW(TAG, "stream %u: %s collecting the request body",
                     (unsigned) s->stream,
                     rc == CHUNK_TIMEOUT ? "timed out" : "peer left");
            free(buf);
            *out_len = 1;
            return NULL;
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
        chunk_rc_t rc = next_chunk(s, &chunk);
        if (rc == CHUNK_END) {
            ESP_LOGD(TAG, "stream %u: wrote %u body bytes",
                     (unsigned) s->stream, (unsigned) total);
            return 0;
        }
        if (rc != CHUNK_OK) {
            ESP_LOGW(TAG, "stream %u: %s waiting for the request body",
                     (unsigned) s->stream,
                     rc == CHUNK_TIMEOUT ? "timed out" : "peer left");
            return -1;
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

/* -- who may -- (bitbang-docs device-access.md, *Enforcement*)
 *
 * Each door asks the session's mask for the bit it needs; none asks which
 * code it came in on. True, with the 403 sent, when the session may not. */
static bool refused(stream_t *s, uint64_t need, const char *what)
{
    if (bitbang_access_peer_has(s->peer_id, need)) {
        return false;
    }
    ESP_LOGW(TAG, "stream %u: %s %s refused: not on this link",
             (unsigned) s->stream, s->method, what);
    send_error(s, 403, "bitbang: the owner link can do that, this one can't\n");
    return true;
}

/* GET /__bitbang/access -- what this session may do, as names:
 * {"access":"app,settings.read,camera,io"}. For a page deciding what to offer:
 * the console's drawer, Export and Import. Anyone verified may ask, and the
 * answer is only about themselves. */
#define BITBANG_ACCESS_PATH "/__bitbang/access"

static void serve_access(stream_t *s)
{
    if (strcasecmp(s->method, "GET") != 0) {
        send_error(s, 405, "bitbang: GET only\n");
        return;
    }
    char names[200];
    bb_access_names(bitbang_access_mask(s->peer_id), names, sizeof(names));
    cJSON *o = cJSON_CreateObject();
    if (o != NULL) {
        cJSON_AddStringToObject(o, "access", names);
    }
    reply_json(s, 200, o);
    cJSON_Delete(o);
}

#if CONFIG_BITBANG_CONSOLE
/* GET /__bitbang/console[?tail=N] -- the backlog, oldest first.
 *
 * Sent in chunks rather than assembled: the ring can be a megabyte and the
 * whole point of a bounded buffer is not to need a second one the same size.
 * A DAT frame per chunk is what every other body on this bridge does.
 *
 * This is the history only, and it ends. Live output is the console stream's
 * (console_stream.c), a SYN of type "console" that on_syn hands over. */
static void serve_console_backlog(stream_t *s, const char *query)
{
    if (strcasecmp(s->method, "GET") != 0) {
        send_error(s, 405, "bitbang: GET only\n");
        return;
    }
    /* ?tail=N caps how far back to go. Absent means everything retained. */
    uint64_t tail = UINT64_MAX;
    const char *t;
    size_t tlen;
    if (bitbang_query_param(query, "tail", &t, &tlen) && tlen > 0) {
        tail = strtoull(t, NULL, 10);
    }
    uint64_t head;
    uint64_t cursor = bitbang_console_tail_cursor(tail, &head, NULL);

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
                                    BB_SWSP_DAT, buf, n) != 0) {
            break;
        }
        total += n;
    }
    send_fin(s);
    ESP_LOGI(TAG, "stream %u: console backlog, %u bytes to seq %llu",
             (unsigned) s->stream, (unsigned) total, (unsigned long long) head);
}

/* GET or POST /__bitbang/console/crash -- the saved crash, for a session with
 * BB_ACCESS_CONSOLE (the caller checks).
 *
 * GET: its description and the excerpt, as JSON, or 404 when none is saved.
 * POST {"seen":true}: someone has looked, so the boot-time notice stops. */
static void serve_console_crash(stream_t *s)
{
    if (!bitbang_console_crash(NULL)) {
        send_error(s, 404, "bitbang: no crash saved\n");
        return;
    }
    if (strcasecmp(s->method, "POST") == 0) {
        size_t len = 0;
        uint8_t *body = s->body_q ? collect_body(s, &len) : NULL;
        cJSON *in = body ? cJSON_ParseWithLength((const char *) body, len) : NULL;
        free(body);
        bool seen = cJSON_IsTrue(cJSON_GetObjectItem(in, "seen"));
        cJSON_Delete(in);
        if (!seen) {
            send_error(s, 400, "bitbang: expected {\"seen\":true}\n");
            return;
        }
        esp_err_t err = bitbang_console_crash_seen();
        cJSON *out = cJSON_CreateObject();
        cJSON_AddBoolToObject(out, "seen", err == ESP_OK);
        reply_json(s, err == ESP_OK ? 200 : 500, out);
        cJSON_Delete(out);
        return;
    }
    if (strcasecmp(s->method, "GET") != 0) {
        send_error(s, 405, "bitbang: GET or POST\n");
        return;
    }
    cJSON *out = bitbang_console_crash_json(true);
    reply_json(s, 200, out);
    cJSON_Delete(out);
}
#endif /* CONFIG_BITBANG_CONSOLE */

/* GET /__bitbang/ota -- what is running, and where an update would go.
 *
 * Worth answering separately from the write, because "pending-verify" is
 * otherwise invisible: the only way to learn whether an image had been
 * accepted was to reset the device and see which slot came back, which
 * destroys the thing it was measuring when the answer is no. */
static void serve_ota_status(stream_t *s)
{
    char *body = bitbang_ota_status_json();
    if (body == NULL) {
        send_error(s, 500, "bitbang: out of memory\n");
        return;
    }
    reply(s, 200, "application/json", body, strlen(body));
    cJSON_free(body);
}

/* POST /__bitbang/ota -- take a firmware image off the wire and hand it to
 * bitbang_ota a chunk at a time.
 *
 * The new image is not trusted yet when this returns. It boots on probation
 * and the bootloader puts the old one back on the next reset unless it's
 * accepted -- which bitBang does only once signaling registers, so an image
 * that cannot be reached undoes itself. See bitbang_ota_accept. */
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

    char detail[96] = "";
    esp_err_t err = bitbang_ota_begin(detail, sizeof(detail));
    if (err != ESP_OK) {
        char msg[128];
        snprintf(msg, sizeof(msg), "bitbang: %s\n", detail);
        send_error(s, err == ESP_ERR_NOT_SUPPORTED ? 501 :
                      err == ESP_ERR_INVALID_STATE ? 409 : 500, msg);
        return;
    }

    /* Streamed into flash a chunk at a time, never assembled: the partition
     * and the image are both several times what collect_body would cap at.
     * What each chunk means is bitbang_ota's business; getting them off the
     * queue is this one's. */
    /* Only CHUNK_END may lead to a commit. A departure or a stall leaves a
     * partial image, and a partial image must never be made bootable. */
    for (;;) {
        struct body_chunk chunk;
        chunk_rc_t rc = next_chunk(s, &chunk);
        if (rc == CHUNK_END) {
            break;
        }
        if (rc != CHUNK_OK) {
            snprintf(detail, sizeof(detail), "%s after %u bytes",
                     rc == CHUNK_TIMEOUT ? "timed out" : "uploader left",
                     (unsigned) bitbang_ota_written());
            err = rc == CHUNK_TIMEOUT ? ESP_ERR_TIMEOUT : ESP_ERR_INVALID_STATE;
            break;
        }
        err = bitbang_ota_feed(chunk.data, chunk.len, detail, sizeof(detail));
        free(chunk.data);
        if (err != ESP_OK) {
            break;
        }
    }

    if (err == ESP_OK) {
        err = bitbang_ota_commit(detail, sizeof(detail));
    } else {
        bitbang_ota_cancel();
    }

    size_t written = bitbang_ota_written();

    cJSON *o = cJSON_CreateObject();
    if (o != NULL) {
        cJSON_AddBoolToObject(o, "ok", err == ESP_OK);
        cJSON_AddNumberToObject(o, "bytes", (double) written);
        cJSON_AddStringToObject(o, "partition", bitbang_ota_partition());
        if (err == ESP_OK) {
            cJSON_AddStringToObject(o, "next", "rebooting");
        } else {
            cJSON_AddStringToObject(o, "error", detail[0] ? detail : esp_err_to_name(err));
        }
    }
    reply_json(s, err == ESP_OK ? 200 : 400, o);
    cJSON_Delete(o);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ota: %s", detail[0] ? detail : esp_err_to_name(err));
        return;
    }

    /* Reboot after the reply, not before it. The response and its FIN have to
     * reach the browser through SCTP first, or the page is left guessing
     * whether the update it just sent was accepted. That timing is why
     * bitbang_ota_commit does not restart on its own -- only this side knows
     * there is still something to deliver. */
    ESP_LOGW(TAG, "ota: %u bytes accepted, restarting into %s",
             (unsigned) written, bitbang_ota_partition());
    vTaskDelay(pdMS_TO_TICKS(1500));
    esp_restart();
}

/* -- the device's browser files --
 *
 * bitbang.js, the panels, the renderers and the meta-pages: the browser code
 * that speaks this device's API, built with this firmware so the two always
 * match (local_access.md, "Where the device's UI comes from"). Each component
 * brings its own, compiled in gzipped by web_embed.py, and bitbang_start adds
 * them here. They leave gzipped and are never decompressed on the device. */

#define MAX_WEB 8

static struct {
    bitbang_web_fn find[MAX_WEB];
    int            count;
    char           build[17];   /* 16 hex digits over every table's */
} s_web;

esp_err_t bitbang_httpd_add_web(bitbang_web_fn find, const char *build)
{
    if (find == NULL || build == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_web.count == MAX_WEB) {
        ESP_LOGE(TAG, "cannot add web files: all %d slots are taken", MAX_WEB);
        return ESP_ERR_NO_MEM;
    }
    s_web.find[s_web.count++] = find;

    /* The device's UI build, folded from every table's in the order added:
     * FNV-1a, 64 bits. Not a security property -- it only has to change when
     * any file does, so that browsers holding the old files fetch the new. */
    static uint64_t h = 0xcbf29ce484222325ULL;
    for (const char *p = build; *p; p++) {
        h = (h ^ (uint8_t) *p) * 0x100000001b3ULL;
    }
    h = (h ^ 0xff) * 0x100000001b3ULL;   /* a separator between tables */
    snprintf(s_web.build, sizeof(s_web.build), "%016llx", (unsigned long long) h);
    bitbang_swsp_set_ui(s_web.build);
    return ESP_OK;
}

/* One of bitBang's own browser files: what is stored, and how. */
typedef struct {
    const uint8_t *data;
    size_t         len;
    const char    *type;
    bool           gzipped;
} web_file_t;

static bool web_find(const char *name, size_t name_len, web_file_t *f)
{
    for (int i = 0; i < s_web.count; i++) {
        if (s_web.find[i](name, name_len, &f->data, &f->len, &f->type, &f->gzipped)) {
            return true;
        }
    }
    return false;
}

static void serve_web(stream_t *s, const char *name, size_t name_len, const web_file_t *f)
{
    if (strcasecmp(s->method, "GET") != 0 && strcasecmp(s->method, "HEAD") != 0) {
        send_error(s, 405, "bitbang: GET only\n");
        return;
    }
    /* An ETag of the UI build: a browser fetching directly (local access, one
     * day) can ask whether what it holds is current. The label worker never
     * asks; it keeps the files per build itself. */
    char etag[sizeof(s_web.build) + 2];
    snprintf(etag, sizeof(etag), "\"%s\"", s_web.build);
    const cJSON *inm = cJSON_GetObjectItem(s->headers, "If-None-Match");
    bool fresh = cJSON_IsString(inm) && strcmp(inm->valuestring, etag) == 0;

    cJSON *h = cJSON_CreateObject();
    if (h != NULL) {
        cJSON_AddStringToObject(h, "Content-Type", f->type);
        cJSON_AddStringToObject(h, "ETag", etag);
        cJSON_AddStringToObject(h, "Cache-Control", "no-cache");
        if (!fresh) {
            if (f->gzipped) {
                cJSON_AddStringToObject(h, "Content-Encoding", "gzip");
            }
            char n[16];
            snprintf(n, sizeof(n), "%u", (unsigned) f->len);
            cJSON_AddStringToObject(h, "Content-Length", n);
        }
    }
    if (send_response_syn(s, fresh ? 304 : 200, h) != 0) {
        return;
    }
    if (!fresh && strcasecmp(s->method, "GET") == 0) {
        send_body(s, (const char *) f->data, f->len);
    }
    send_fin(s);
    ESP_LOGD(TAG, "stream %u: %s %.*s -> %d, %u bytes%s",
             (unsigned) s->stream, s->method, (int) name_len, name,
             fresh ? 304 : 200, fresh ? 0u : (unsigned) f->len,
             f->gzipped ? " gzipped" : "");
}

/* GET /__bitbang__/<name>: one of the files above, or a 404. Returns false
 * for anything else. */
static bool serve_web_file(stream_t *s, const char *path, size_t plen)
{
    static const char prefix[] = "/__bitbang__/";
    const size_t n = sizeof(prefix) - 1;
    if (plen <= n || strncmp(path, prefix, n) != 0) {
        return false;
    }
    web_file_t f;
    if (!web_find(path + n, plen - n, &f)) {
        send_error(s, 404, "bitbang: no such file in this build\n");
        return true;
    }
    serve_web(s, path + n, plen - n, &f);
    return true;
}

/* The meta-pages: a slash, a star and a name -- the settings page, the
 * console, updates -- served as <name>.html. A name with no page falls
 * through to the application, whose path it may be. */
static bool serve_meta_page(stream_t *s, const char *path, size_t plen)
{
    if (plen < 3 || path[0] != '/' || path[1] != '*') {
        return false;
    }
    char name[40];
    size_t len = plen - 2;
    if (len + 5 >= sizeof(name)) {
        return false;
    }
    memcpy(name, path + 2, len);
    memcpy(name + len, ".html", 5);
    len += 5;
    web_file_t f;
    if (!web_find(name, len, &f)) {
        return false;
    }
    serve_web(s, name, len, &f);
    return true;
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

    /* Split the query off before matching: /__bitbang/settings?g=Console is the
     * config path with a query, not an unknown path. */
    const char *q = strchr(path, '?');
    size_t plen = q ? (size_t)(q - path) : strlen(path);

    /* The browser files, then the meta-pages. Before the app, for the reason
     * above: a sketch's own handler must not shadow them. */
    if (serve_web_file(s, path, plen) || serve_meta_page(s, path, plen)) {
        return true;
    }

    if (strncmp(path, "/__bitbang/", 11) != 0) {
        return false;
    }

    if (plen == strlen(BITBANG_ACCESS_PATH) &&
        strncmp(path, BITBANG_ACCESS_PATH, plen) == 0) {
        serve_access(s);
        return true;
    }

#if CONFIG_BITBANG_CONSOLE
    /* The crash is the log's, so it is the console's to show. */
    if (plen == strlen(BITBANG_CONSOLE_CRASH_PATH) &&
        strncmp(path, BITBANG_CONSOLE_CRASH_PATH, plen) == 0) {
        if (!refused(s, BB_ACCESS_CONSOLE, "console/crash")) {
            serve_console_crash(s);
        }
        return true;
    }

    if (plen == strlen(BITBANG_CONSOLE_PATH) &&
        strncmp(path, BITBANG_CONSOLE_PATH, plen) == 0) {
        if (!refused(s, BB_ACCESS_CONSOLE, "console")) {
            serve_console_backlog(s, q ? q + 1 : NULL);
        }
        return true;
    }
#endif

    /* The status too: which slot, what version, is the owner's business. */
    if (plen == strlen(BITBANG_OTA_PATH) &&
        strncmp(path, BITBANG_OTA_PATH, plen) == 0) {
        if (!refused(s, BB_ACCESS_OTA, "ota")) {
            serve_ota(s);
        }
        return true;
    }

    if (plen != strlen(BITBANG_SETTINGS_PATH) ||
        strncmp(path, BITBANG_SETTINGS_PATH, plen) != 0) {
        send_error(s, 404, "bitbang: no such reserved path\n");
        return true;
    }

    /* Without settings.read there is no settings page at all. What each row
     * and each write needs past that is the settings module's to decide,
     * row by row, from the mask. */
    if (refused(s, BB_ACCESS_SETTINGS_READ, "settings")) {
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
                                      (const char *) body, body_len,
                                      bitbang_access_mask(s->peer_id), &status);
    free(body);

    if (out == NULL) {
        send_error(s, status, "bitbang: out of memory\n");
        return true;
    }
    reply(s, status, "application/json", out, strlen(out));
    ESP_LOGD(TAG, "stream %u: %s %s -> %d, %u bytes",
             (unsigned) s->stream, s->method, path, status,
             (unsigned) strlen(out));
    free(out);
    return true;
}

/* DIRECT hands the request to httpd with no socket in between. The body is
 * always collected first, since the request has to be complete before the
 * session is injected. */
static void do_direct(stream_t *s)
{
    uint8_t *body = NULL;
    size_t body_len = 0;
    if (s->body_q != NULL) {
        body = collect_body(s, &body_len);
        if (body == NULL && body_len != 0) {
            send_error(s, 400, "bridge: could not read the request body\n");
            return;
        }
    }
    if (bitbang_httpd_direct_submit(s->peer_id, s->dc, s->stream,
                                    s->method, s->path, s->headers,
                                    body, body_len, s->t0) != 0) {
        send_error(s, 503, "bridge: could not submit the request\n");
    }
    free(body);
}

/* LOOPBACK makes the request to the local server over TCP with
 * esp_http_client, on this worker, and relays the response as it reads it. */
static void do_loopback(stream_t *s)
{
    char *url = NULL;
    uint8_t *body = NULL;
    size_t body_len = 0;
    /* Distinct from body != NULL: an empty body collects successfully and
     * returns NULL, and the queue is drained either way. Without this the
     * streaming path runs again and waits for a terminator already taken --
     * which is why a delete, whose body is empty, hung for the full timeout
     * while an upload went through. */
    bool collected = false;
    struct resp_ctx rctx = { .headers = cJSON_CreateObject() };
    esp_http_client_handle_t c = NULL;

    /* Sized to the path, which carries the query string and has no limit of
     * its own: a fixed buffer would cut a long query off silently, and the app
     * would answer a request nobody sent. */
    const char *path = s->path ? s->path : "/";
    int url_len = snprintf(NULL, 0, "http://%s:%u%s",
                           g.cfg.host, (unsigned) g.cfg.port, path);
    url = (url_len > 0) ? malloc((size_t) url_len + 1) : NULL;
    if (url == NULL) {
        send_error(s, 500, "bridge: out of memory\n");
        goto done;
    }
    snprintf(url, (size_t) url_len + 1, "http://%s:%u%s",
             g.cfg.host, (unsigned) g.cfg.port, path);

    esp_http_client_config_t cc = {
        .url = url,
        .event_handler = on_client_event,
        .user_data = &rctx,
        .timeout_ms = 30000,
        .disable_auto_redirect = true,   /* the browser follows its own */
    };

    c = esp_http_client_init(&cc);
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
    ESP_LOGD(TAG, "stream %u: open %s write_len=%d", (unsigned) s->stream, url, write_len);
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
            ESP_LOGD(TAG, "stream %u: wrote %u buffered body bytes",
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
        /* The head is already out, so the browser is waiting on a body. The
         * FIN ends it short rather than leaving it open; do_request releases
         * the stream once this returns. */
        ESP_LOGE(TAG, "stream %u: no memory for the response body",
                 (unsigned) s->stream);
        send_fin(s);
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
        if (send_body(s, buf, (size_t) n) != 0) {
            break;
        }
    }
    free(buf);
    send_fin(s);
    ESP_LOGD(TAG, "stream %u: %s %s -> %d | loopback %.1f ms end to end",
             (unsigned) s->stream, s->method ? s->method : "GET",
             s->path ? s->path : "/", status,
             (esp_timer_get_time() - s->t0) / 1000.0);

done:
    free(body);
    free(url);
    cJSON_Delete(rctx.headers);
    if (c != NULL) {
        esp_http_client_close(c);
        esp_http_client_cleanup(c);
    }
}

static void do_request(stream_t *s)
{
    /* Reserved paths first, then everything else, which is the app's. */
    if (!serve_reserved(s) && !refused(s, BB_ACCESS_APP, s->path ? s->path : "/")) {
        switch (g.cfg.mode) {
        case BITBANG_HTTPD_DIRECT:
            do_direct(s);
            break;
        case BITBANG_HTTPD_LOOPBACK:
        default:
            do_loopback(s);
            break;
        case BITBANG_HTTPD_RESERVED_ONLY:
            /* Nothing behind us, so this is as far as the request goes. A 404
             * rather than a 502: there is no server that failed, there is no
             * server. */
            send_error(s, 404, "bitbang: this device serves no pages of its own\n");
            break;
        }
    }
    stream_release(s);
}

/* What the worker pool actually uses, as opposed to what it reserves.
 *
 * It reserves g.cfg.workers tasks of worker_stack from internal RAM, created
 * at init and held whether or not anything ever connects. Two numbers decide
 * whether that is right, and these are where they come from: the worst stack
 * headroom any worker reached, and how many were ever busy at once.
 *
 * Moving these stacks to PSRAM would be the easy answer and is not available.
 * Workers reach flash on the reserved paths -- bitbang_ota_feed writes an
 * image, and a settings setter writes NVS -- and both disable the cache while
 * they erase. A task whose stack is in external RAM faults the moment it
 * touches that stack with the cache off. Moving the write out to bitbang_ota
 * did not change that: the call is indirect now, but it still runs here, on
 * this stack. That is why the video and offer tasks could go to PSRAM and
 * these cannot.
 *
 * Logged only when a number worsens, since each matters once and a line per
 * request would bury everything else. The busy count is atomic, since a lost
 * update there would drift for good. The stack minimum still races across
 * workers, which costs an occasional duplicate line and never a wrong
 * decision. */
static volatile uint32_t s_worker_stack_min = UINT32_MAX;
static atomic_uint s_workers_busy, s_workers_busy_peak;

static void worker_task(void *arg)
{
    (void) arg;
    for (;;) {
        stream_t *s = NULL;
        if (xQueueReceive(g.work_q, &s, portMAX_DELAY) == pdTRUE && s != NULL) {
            unsigned busy = atomic_fetch_add(&s_workers_busy, 1) + 1;
            unsigned peak = atomic_load(&s_workers_busy_peak);
            while (busy > peak &&
                   !atomic_compare_exchange_weak(&s_workers_busy_peak, &peak, busy)) {
            }
            if (busy > peak) {
                ESP_LOGD(TAG, "workers busy at once: %u of %u",
                         (unsigned) busy, (unsigned) g.cfg.workers);
            }

            do_request(s);
            atomic_fetch_sub(&s_workers_busy, 1);

            uint32_t headroom = uxTaskGetStackHighWaterMark(NULL);
            if (headroom < s_worker_stack_min) {
                s_worker_stack_min = headroom;
                /* A warning only when it's close to overflowing. */
                if (headroom < 1024) {
                    ESP_LOGW(TAG, "worker stack: %u of %u bytes free at worst",
                             (unsigned) headroom, (unsigned) g.cfg.worker_stack);
                } else {
                    ESP_LOGD(TAG, "worker stack: %u of %u bytes free at worst",
                             (unsigned) headroom, (unsigned) g.cfg.worker_stack);
                }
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
#if CONFIG_BITBANG_CONSOLE
        int rc = bitbang_console_stream_open(peer_id, dc, stream, req);
#else
        int rc = 1;     /* declined, as the console declines one it can't take */
#endif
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

    ESP_LOGD(TAG, "stream %u: %s %s contentLength=%d body=%s",
             (unsigned) stream, s->method, s->path, s->content_length,
             (flags & BB_SWSP_FIN) ? "none" : "expected");

    /* SYN|FIN means the whole request arrived in one frame and there is no
     * body to wait for. Anything else, and DAT frames are still coming. */
    if (!(flags & BB_SWSP_FIN)) {
        s->body_q = xQueueCreate(8, sizeof(struct body_chunk));
        if (s->body_q == NULL) {
            stream_release(s);
            return -1;
        }
    }

    if (xQueueSend(g.work_q, &s, 0) != pdTRUE) {
        ESP_LOGW(TAG, "stream %u: work queue full", (unsigned) stream);
        send_error(s, 503, "bridge: too many requests in flight\n");
        stream_release(s);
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
    if (flags & BB_SWSP_SYN) {
        return on_syn(peer_id, dc, stream, flags, payload, len);
    }

    /* Console streams have no stream_t, so ask before concluding this frame
     * belongs to a request that has gone away. A viewer's FIN has to reach the
     * console or its slot leaks. */
#if CONFIG_BITBANG_CONSOLE
    if (bitbang_console_stream_frame(peer_id, stream, flags, payload, len)) {
        return 0;
    }
#endif

    xSemaphoreTake(g.lock, portMAX_DELAY);
    stream_t *s = stream_find(peer_id ? peer_id : "", stream);
    if (s == NULL || s->body_q == NULL) {
        xSemaphoreGive(g.lock);
        return -1;
    }
    if (s->done) {
        /* Answered already, without reading the rest of the body: a 403, a
         * 404. What is left of it has nowhere to go. */
        xSemaphoreGive(g.lock);
        return 0;
    }
    /* Held, so the worker cannot free the queue while this sends into it.
     * The wait below is backpressure from a worker still reading; one that
     * lets go empties the queue on its way out, which ends the wait. */
    s->users++;
    QueueHandle_t q = s->body_q;
    xSemaphoreGive(g.lock);

    int rc = 0;
    if (len > 0) {
        struct body_chunk chunk = { .data = malloc(len), .len = len };
        if (chunk.data == NULL) {
            rc = -1;
        } else {
            memcpy(chunk.data, payload, len);
            if (xQueueSend(q, &chunk, pdMS_TO_TICKS(5000)) != pdTRUE) {
                free(chunk.data);
                rc = -1;
            }
        }
    }
    if (rc == 0 && (flags & BB_SWSP_FIN)) {
        struct body_chunk end = { .data = NULL, .len = 0 };
        xQueueSend(q, &end, pdMS_TO_TICKS(5000));
    }

    xSemaphoreTake(g.lock, portMAX_DELAY);
    s->users--;
    if (s->done && s->users == 0) {
        stream_free(s);         /* the worker let go while this was sending */
    }
    xSemaphoreGive(g.lock);
    return rc;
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
             * underneath it. The entry only wakes a worker waiting on the
             * queue: next_chunk sees cancelled and reports a departure,
             * never the end of the body. With the queue full there is no
             * need, since the worker has entries to wake on. */
            s->cancelled = true;
            if (s->body_q != NULL && !s->done) {
                struct body_chunk wake = { .data = NULL, .len = 0 };
                xQueueSend(s->body_q, &wake, 0);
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
        switch (g.cfg.mode) {
        case BITBANG_HTTPD_DIRECT:        g.cfg.workers = DEFAULT_WORKERS_DIRECT;   break;
        case BITBANG_HTTPD_RESERVED_ONLY: g.cfg.workers = DEFAULT_WORKERS_RESERVED; break;
        default:                          g.cfg.workers = DEFAULT_WORKERS_LOOPBACK; break;
        }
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
    /* Without this a worker waiting on the body of a browser that has gone
     * sits out the whole 30 s timeout holding one of the few workers. */
    if (bitbang_add_peer_gone_handler(bitbang_httpd_forget_peer) != ESP_OK) {
        ESP_LOGW(TAG, "no peer-gone slot; a departed uploader holds its worker until the body times out");
    }
    switch (g.cfg.mode) {
    case BITBANG_HTTPD_DIRECT:
        ESP_LOGI(TAG, "bridging by direct injection, %u workers",
                 (unsigned) g.cfg.workers);
        break;
    case BITBANG_HTTPD_RESERVED_ONLY:
        /* Its own line: "bridging to host:port" would describe a connection
         * nobody is making, which is a long way to send someone. */
        ESP_LOGI(TAG, "serving /__bitbang only, %u workers",
                 (unsigned) g.cfg.workers);
        break;
    default:
        ESP_LOGI(TAG, "bridging to http://%s:%u with %u workers",
                 g.cfg.host, (unsigned) g.cfg.port, (unsigned) g.cfg.workers);
        break;
    }
    return ESP_OK;
}
