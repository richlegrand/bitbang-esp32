/*
 * Direct injection: hand a request to esp_http_server without a socket.
 *
 * The loopback path connects to 127.0.0.1 and lets lwIP carry the bytes.
 * Measured on an S3 that costs ~250ms per request -- a Nagle/delayed-ACK
 * stall, since esp_http_server sets TCP_NODELAY only on its error path --
 * and caps throughput near 350KB/s, against a memcpy ceiling of ~20MB/s.
 * Nearly all of that is lwIP protocol work on a path between two tasks on
 * one chip.
 *
 * So: give httpd a session whose transport is us.
 *
 *   the fd    an eventfd. httpd only uses the descriptor as a key into its
 *             session table and as something to select() on, and IDF's
 *             select() is VFS-aware, so a non-socket fd is fine. Writing a
 *             byte to it is how we tell httpd's loop there is work.
 *
 *   the data  httpd_sess_set_send_override / recv_override, the same seam
 *             esp_https_server uses to put TLS under httpd.
 *
 * What this covers: everything that treats the descriptor as a key --
 * httpd_socket_send/recv, the httpd_ws_* family, httpd_sess_*. What it does
 * not cover is an app calling send() or recv() on the fd directly, which
 * fails with ENOTSOCK. That is why the loopback path stays: it is the
 * fallback for such an app, and it is already proven.
 *
 * Simplifications that keep this tractable:
 *   - the whole request is serialised before the session is injected, so
 *     recv_fn never blocks the httpd task waiting for frames still in
 *     flight.
 *   - Connection: close, so one SWSP stream is one session and there is no
 *     keep-alive state to reconcile with stream lifetimes.
 */

#include <string.h>
#include <stdlib.h>
#include <sys/param.h>
#include <unistd.h>
#include <sys/socket.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_vfs_eventfd.h"
#include "esp_http_server.h"
#include "cJSON.h"
#include "bitbang_httpd_direct.h"
#include "bitbang_verify.h"

static const char *TAG = "bb_direct";

#define MAX_DIRECT      8
#define HEAD_MAX        2048

/* Body bytes are coalesced to this before a frame goes out.
 *
 * httpd calls send_fn once per httpd_resp_send_chunk, and a handler may
 * write a few bytes at a time -- the directory listing emits a chunk per
 * table cell. Forwarding each as its own SWSP frame makes one SCTP message
 * per call, which is what made a page built from small chunks slower on
 * this path than through loopback, where esp_http_client's 8KB reads
 * coalesced them for free.
 *
 * And no further, which is the frame's own limit: it was 8 KB, and a frame
 * that size waits for a send buffer that video keeps full -- see
 * BITBANG_SWSP_BODY_MAX. */
#define OUT_MAX         BITBANG_SWSP_BODY_MAX

/* Response parse state. httpd writes a complete HTTP/1.1 response through
 * send_fn; we take it apart and forward it as SWSP frames. */
typedef enum {
    R_HEAD,        /* accumulating status line + headers */
    R_BODY,        /* identity body, to end of stream */
    R_CHUNK_LEN,   /* chunked: reading the size line */
    R_CHUNK_DATA,  /* chunked: reading that many bytes */
    R_CHUNK_CRLF,  /* chunked: the CRLF that terminates a chunk's data */
    R_DONE,
} rstate_t;

typedef struct {
    bool      in_use;
    uint32_t  gen;          /* which use of this slot, for session_gone */
    int       fd;
    char      peer[64];
    void     *dc;
    uint32_t  stream;

    uint8_t  *req;          /* serialised request, PSRAM */
    size_t    req_len, req_off;

    rstate_t  state;
    /* The response head while it is being taken apart, and nothing after.
     *
     * This was char[HEAD_MAX] inline, which put MAX_DIRECT * HEAD_MAX = 16 KB
     * of internal RAM in .bss permanently -- a per-stream resource paid for
     * as a quiescent cost, for headers that exist only between the first byte
     * of a response and its blank line. Its neighbours req and out were
     * already PSRAM pointers; this was the odd one out.
     *
     * Freed at the blank line rather than at release, since the body transfer
     * that follows has no use for it. */
    char     *head;
    size_t    head_len;
    bool      chunked;
    long      body_left;    /* identity: from Content-Length, -1 unknown */
    long      chunk_left;
    char      lenline[32];
    size_t    lenline_len;
    size_t    crlf_left;
    size_t    body_sent;
    uint32_t  frames;
    uint8_t  *out;
    size_t    out_len;
    int64_t   t0;
} direct_t;

static struct {
    bool              ready;
    httpd_handle_t    server;
    SemaphoreHandle_t lock;
    direct_t          d[MAX_DIRECT];
    uint32_t          gen;
} g;

/* httpd_sess_new is internal to esp_http_server -- sessions normally only
 * come from accept(). Declared here rather than patching the component:
 * httpd_handle_t is already struct httpd_data *, so an opaque forward
 * declaration is enough to link against it. */
struct httpd_data;
extern esp_err_t httpd_sess_new(struct httpd_data *hd, int newfd);

static void inject_work(void *arg);
static void finish(direct_t *d);

static direct_t *by_fd(int fd)
{
    for (int i = 0; i < MAX_DIRECT; i++) {
        if (g.d[i].in_use && g.d[i].fd == fd) {
            return &g.d[i];
        }
    }
    return NULL;
}

static void direct_free(direct_t *d)
{
    /* Every buffer, not only req. This is also the disconnect path, reached
     * with a response in flight -- out can be holding OUT_MAX and head
     * HEAD_MAX. The memset below zeroes the pointers, so whatever is not
     * freed here is lost rather than merely left behind. */
    if (d->req) {
        heap_caps_free(d->req);
    }
    if (d->out) {
        heap_caps_free(d->out);
    }
    if (d->head) {
        heap_caps_free(d->head);
    }
    memset(d, 0, sizeof(*d));
    d->fd = -1;
}

/* -- httpd's view of us -- */

static int recv_fn(httpd_handle_t hd, int fd, char *buf, size_t len, int flags)
{
    xSemaphoreTake(g.lock, portMAX_DELAY);
    direct_t *d = by_fd(fd);
    if (d == NULL) {
        xSemaphoreGive(g.lock);
        return HTTPD_SOCK_ERR_INVALID;
    }
    size_t avail = d->req_len - d->req_off;
    if (avail == 0 && (d->state != R_HEAD || d->head_len > 0)) {
        /* A response has started and httpd is back for the next request,
         * so the handler has returned and the response is all there is.
         * This is the only end a body with no Content-Length and no chunking
         * gets: it runs "to EOF", and EOF is the handler returning. Finishing
         * here, before httpd answers the spent request with a 408, also keeps
         * that 408 out of the body. */
        finish(d);
        xSemaphoreGive(g.lock);
        return HTTPD_SOCK_ERR_TIMEOUT;
    }
    if (avail == 0) {
        xSemaphoreGive(g.lock);
        /* The request is fully delivered. Not an error and not EOF: EOF
         * would have httpd tear the session down before the handler has
         * written its response. */
        return HTTPD_SOCK_ERR_TIMEOUT;
    }
    size_t n = MIN(avail, len);
    memcpy(buf, d->req + d->req_off, n);
    if (!(flags & MSG_PEEK)) {
        d->req_off += n;
    }
    xSemaphoreGive(g.lock);
    return (int) n;
}

/* A response header into the SYN's headers object. A name seen before
 * becomes an array of every value, in order: a JSON object holds a key once,
 * so the second Set-Cookie would otherwise replace the first in the browser
 * and a login that sets two cookies would keep one. */
void bitbang_httpd_add_header(cJSON *headers, const char *name, const char *value)
{
    cJSON *prev = cJSON_GetObjectItem(headers, name);    /* any case */
    if (prev == NULL) {
        cJSON_AddStringToObject(headers, name, value);
        return;
    }
    if (cJSON_IsString(prev)) {
        cJSON *arr = cJSON_CreateArray();
        if (arr == NULL) {
            return;
        }
        cJSON_AddItemToArray(arr, cJSON_CreateString(prev->valuestring));
        if (!cJSON_ReplaceItemInObjectCaseSensitive(headers, prev->string, arr)) {
            cJSON_Delete(arr);
            return;
        }
        prev = arr;
    }
    if (cJSON_IsArray(prev)) {
        cJSON_AddItemToArray(prev, cJSON_CreateString(value));
    }
}

/* Hop-by-hop headers describe a connection that does not exist past the
 * bridge, and SWSP does its own framing: passing Transfer-Encoding through
 * would tell the browser to expect an encoding that is no longer there. */
bool bitbang_httpd_hop_by_hop(const char *name)
{
    return strcasecmp(name, "Transfer-Encoding") == 0 ||
           strcasecmp(name, "Connection") == 0 ||
           strcasecmp(name, "Keep-Alive") == 0;
}

/* Host names the local server, which the browser's would not. Connection and
 * Content-Length describe the request as the bridge sends it: one request per
 * connection, with the body it collected or streams. A browser never sends
 * the last two, which fetch forbids. */
bool bitbang_httpd_skip_request_header(const char *name)
{
    return strcasecmp(name, "Host") == 0 ||
           strcasecmp(name, "Connection") == 0 ||
           strcasecmp(name, "Content-Length") == 0;
}

int bitbang_httpd_send_head(const char *peer_id, void *dc, uint32_t stream,
                            int status, cJSON *headers)
{
    cJSON *meta = cJSON_CreateObject();
    if (meta == NULL) {
        cJSON_Delete(headers);
        return -1;
    }
    cJSON_AddNumberToObject(meta, "status", status);
    if (headers != NULL) {
        cJSON_AddItemToObject(meta, "headers", headers);   /* meta owns it now */
    }
    char *s = cJSON_PrintUnformatted(meta);
    cJSON_Delete(meta);
    if (s == NULL) {
        return -1;
    }
    int rc = bitbang_swsp_send_frame(peer_id, dc, stream, BB_SWSP_SYN, s, strlen(s));
    cJSON_free(s);
    return rc;
}

/* Emits the SWSP response SYN once the head is complete. */
static void emit_head(direct_t *d)
{
    int status = 200;
    cJSON *headers = cJSON_CreateObject();
    if (headers == NULL) {
        return;
    }

    char *p = d->head;
    char *line_end = strstr(p, "\r\n");
    if (line_end != NULL) {
        char *sp = strchr(p, ' ');
        if (sp != NULL) {
            status = atoi(sp + 1);
        }
        p = line_end + 2;
    }
    d->chunked = false;
    d->body_left = -1;

    while (p != NULL && *p != '\0') {
        line_end = strstr(p, "\r\n");
        if (line_end == NULL || line_end == p) {
            break;
        }
        *line_end = '\0';
        char *colon = strchr(p, ':');
        if (colon != NULL) {
            *colon = '\0';
            char *v = colon + 1;
            while (*v == ' ') v++;
            if (strcasecmp(p, "Transfer-Encoding") == 0 &&
                strcasestr(v, "chunked") != NULL) {
                d->chunked = true;
            } else if (strcasecmp(p, "Content-Length") == 0) {
                d->body_left = atol(v);
            }
            if (!bitbang_httpd_hop_by_hop(p)) {
                bitbang_httpd_add_header(headers, p, v);
            }
        }
        p = line_end + 2;
    }

    bitbang_httpd_send_head(d->peer, d->dc, d->stream, status, headers);
    ESP_LOGD(TAG, "stream %u: status %d, %s", (unsigned) d->stream, status,
             d->chunked ? "chunked" : (d->body_left >= 0 ? "content-length" : "to-eof"));
    d->state = d->chunked ? R_CHUNK_LEN : R_BODY;

    /* A Content-Length: 0 response is complete right here -- no body write
     * follows, so the body_left == 0 test in R_BODY never runs and nothing
     * else would ever finish this stream.
     *
     * Leaving it open does not just delay the FIN. httpd goes back to parse
     * another request on the connection, recv_fn reports a timeout because
     * the request is spent, and httpd manufactures a 408 for a client that
     * asked for nothing -- announcing it with a setsockopt on a descriptor
     * that is an eventfd rather than a socket. Responses with a body avoid
     * all of that only because writing the body finishes the stream. */
    if (d->state == R_BODY && d->body_left == 0) {
        d->state = R_DONE;
        finish(d);
    }
}

/* Buffer body bytes; send when full. */
static void out_flush(direct_t *d)
{
    if (d->out_len == 0) {
        return;
    }
    bitbang_swsp_send_frame(d->peer, d->dc, d->stream, BB_SWSP_DAT,
                            (const char *) d->out, d->out_len);
    d->frames++;
    d->out_len = 0;
}

static void out_write(direct_t *d, const char *buf, size_t len)
{
    d->body_sent += len;
    if (d->out == NULL) {
        d->out = heap_caps_malloc(OUT_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (d->out == NULL) {
            d->out = malloc(OUT_MAX);
        }
        if (d->out == NULL) {          /* no buffer: forward as-is, still capped */
            while (len > 0) {
                size_t n = MIN(len, (size_t) OUT_MAX);
                bitbang_swsp_send_frame(d->peer, d->dc, d->stream, BB_SWSP_DAT, buf, n);
                d->frames++;
                buf += n;
                len -= n;
            }
            return;
        }
    }
    while (len > 0) {
        size_t room = OUT_MAX - d->out_len;
        size_t n = MIN(room, len);
        memcpy(d->out + d->out_len, buf, n);
        d->out_len += n;
        buf += n;
        len -= n;
        if (d->out_len == OUT_MAX) {
            out_flush(d);
        }
    }
}

/* The response is complete: close the SWSP stream and release the slot.
 * The descriptor stays with httpd, which closes it when it tears the
 * session down -- closing it here would pull it out from under httpd. */
static void finish(direct_t *d)
{
    out_flush(d);
    ESP_LOGD(TAG, "stream %u: %u body bytes in %u frames | direct %.1f ms end to end",
             (unsigned) d->stream, (unsigned) d->body_sent, (unsigned) d->frames,
             (esp_timer_get_time() - d->t0) / 1000.0);
    bitbang_swsp_send_frame(d->peer, d->dc, d->stream, BB_SWSP_FIN, "", 0);
    if (d->req) {
        heap_caps_free(d->req);
        d->req = NULL;
    }
    if (d->out) {
        heap_caps_free(d->out);
        d->out = NULL;
    }
    /* Normally already gone at the blank line; still held if the response
     * ended before one arrived. */
    if (d->head) {
        heap_caps_free(d->head);
        d->head = NULL;
    }
    d->in_use = false;
}

static void feed(direct_t *d, const char *buf, size_t len)
{
    size_t off = 0;
    while (off < len && d->state != R_DONE) {
        switch (d->state) {
        case R_HEAD: {
            if (d->head == NULL) {
                d->head = heap_caps_malloc(HEAD_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                if (d->head == NULL) {
                    d->head = malloc(HEAD_MAX);
                }
                if (d->head == NULL) {
                    /* out_write can degrade by forwarding as-is. This cannot:
                       a head that was never assembled cannot become a SWSP
                       SYN, and a malformed SYN is worse than none. So the
                       stream ends with no response rather than a wrong one,
                       and the FIN tells the browser the request failed.
                       finish() also gives the slot back; whatever httpd
                       writes after this finds no slot and fails, which ends
                       the session. */
                    ESP_LOGE(TAG, "stream %u: no memory for the response head",
                             (unsigned) d->stream);
                    d->state = R_DONE;
                    finish(d);
                    return;
                }
            }
            size_t room = HEAD_MAX - 1 - d->head_len;
            if (room == 0) {
                /* Full with no blank line in it. Without this the next line
                   takes n as zero, off never advances, and the loop spins
                   forever on a worker task. */
                ESP_LOGE(TAG, "stream %u: response head longer than %d bytes",
                         (unsigned) d->stream, HEAD_MAX - 1);
                d->state = R_DONE;
                finish(d);
                return;
            }
            size_t n = MIN(room, len - off);
            memcpy(d->head + d->head_len, buf + off, n);
            d->head_len += n;
            d->head[d->head_len] = '\0';
            char *end = strstr(d->head, "\r\n\r\n");
            if (end == NULL) {
                off += n;
                break;
            }
            size_t head_bytes = (size_t) (end - d->head) + 4;
            size_t consumed_here = head_bytes - (d->head_len - n);
            *(end + 2) = '\0';
            emit_head(d);
            off += consumed_here;
            d->head_len = 0;
            /* The body transfer that follows never reads this, and holding
               2 KB per stream across it is what the inline array cost. */
            heap_caps_free(d->head);
            d->head = NULL;
            break;
        }
        case R_BODY: {
            size_t n = len - off;
            if (d->body_left >= 0 && (long) n > d->body_left) {
                n = (size_t) d->body_left;
            }
            if (n > 0) {
                out_write(d, buf + off, n);
                if (d->body_left >= 0) {
                    d->body_left -= (long) n;
                }
            }
            off += n;
            if (d->body_left == 0) {
                d->state = R_DONE;
                finish(d);
                return;
            }
            break;
        }
        case R_CHUNK_LEN: {
            while (off < len && d->lenline_len < sizeof(d->lenline) - 1) {
                char c = buf[off++];
                d->lenline[d->lenline_len++] = c;
                if (c == '\n') {
                    d->lenline[d->lenline_len] = '\0';
                    d->chunk_left = strtol(d->lenline, NULL, 16);
                    d->lenline_len = 0;
                    if (d->chunk_left == 0) {
                        d->state = R_DONE;
                        finish(d);
                        return;
                    }
                    d->state = R_CHUNK_DATA;
                    break;
                }
            }
            break;
        }
        case R_CHUNK_DATA: {
            size_t n = MIN((size_t) d->chunk_left, len - off);
            if (n > 0) {
                out_write(d, buf + off, n);
            }
            d->chunk_left -= (long) n;
            off += n;
            if (d->chunk_left == 0) {
                /* A chunk's data is followed by CRLF. Consuming it here
                 * rather than letting the size-line reader see it: that
                 * reader stops at the first '\n', so it would parse the
                 * terminator as a zero-length chunk and end the response
                 * after the first one. */
                d->crlf_left = 2;
                d->state = R_CHUNK_CRLF;
            }
            break;
        }
        case R_CHUNK_CRLF: {
            size_t n = MIN(d->crlf_left, len - off);
            off += n;
            d->crlf_left -= n;
            if (d->crlf_left == 0) {
                d->lenline_len = 0;
                d->state = R_CHUNK_LEN;
            }
            break;
        }
        default:
            off = len;
            break;
        }
    }
}

static int send_fn(httpd_handle_t hd, int fd, const char *buf, size_t len, int flags)
{
    xSemaphoreTake(g.lock, portMAX_DELAY);
    direct_t *d = by_fd(fd);
    if (d == NULL) {
        xSemaphoreGive(g.lock);
        return HTTPD_SOCK_ERR_INVALID;
    }
    feed(d, buf, len);
    xSemaphoreGive(g.lock);
    return (int) len;
}

/* httpd has deleted a session of ours, whatever the reason: the spent
 * request's 408, an error, an LRU purge, the server stopping. Normally the
 * response finished first and the slot is already free. When it did not, this
 * is the last chance to tell the browser and give the slot back, so no exit
 * from httpd leaves one of MAX_DIRECT held forever.
 *
 * The context is the slot's index and generation rather than a pointer or
 * the fd. The slot may have been reused since, and the fd is closed by now,
 * so another stream may hold the same number. */
#define CTX_IDX_BITS 3          /* enough for MAX_DIRECT */
_Static_assert(MAX_DIRECT <= (1 << CTX_IDX_BITS), "slot index must fit the context");

static void session_gone(void *ctx)
{
    uintptr_t v = (uintptr_t) ctx;
    direct_t *d = &g.d[v & ((1u << CTX_IDX_BITS) - 1)];
    uint32_t gen = (uint32_t) (v >> CTX_IDX_BITS);

    xSemaphoreTake(g.lock, portMAX_DELAY);
    if (d->in_use && d->gen == gen) {
        ESP_LOGW(TAG, "stream %u: httpd closed the session before the response ended",
                 (unsigned) d->stream);
        finish(d);
    }
    xSemaphoreGive(g.lock);
}

/* Runs on the httpd task. Registers the session and rings the doorbell;
 * the select that follows this callback includes the new descriptor. */
static void inject_work(void *arg)
{
    direct_t *d = (direct_t *) arg;
    int fd = d->fd;

    if (httpd_sess_new((struct httpd_data *) g.server, fd) != ESP_OK) {
        ESP_LOGE(TAG, "httpd_sess_new failed");
        xSemaphoreTake(g.lock, portMAX_DELAY);
        bitbang_swsp_send_frame(d->peer, d->dc, d->stream, BB_SWSP_FIN, "", 0);
        close(fd);
        direct_free(d);
        xSemaphoreGive(g.lock);
        return;
    }
    httpd_sess_set_recv_override(g.server, fd, recv_fn);
    httpd_sess_set_send_override(g.server, fd, send_fn);
    /* The transport context, as esp_https_server uses it for TLS state, for
     * its free callback: httpd calls it when the session goes, however it
     * goes. The application's own session context stays theirs. Never NULL,
     * since gen starts at 1, so httpd always calls back. */
    uintptr_t ctx = ((uintptr_t) d->gen << CTX_IDX_BITS) | (uintptr_t) (d - g.d);
    httpd_sess_set_transport_ctx(g.server, fd, (void *) ctx, session_gone);

    uint64_t one = 1;
    write(fd, &one, sizeof(one));
}

/* -- the bridge's view of us -- */

esp_err_t bitbang_httpd_direct_init(httpd_handle_t server)
{
    if (g.ready) {
        return ESP_OK;
    }
    esp_vfs_eventfd_config_t cfg = { .max_fds = MAX_DIRECT + 2 };
    esp_err_t err = esp_vfs_eventfd_register(&cfg);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "eventfd register: %s", esp_err_to_name(err));
        return err;
    }
    g.lock = xSemaphoreCreateMutex();
    if (g.lock == NULL) {
        return ESP_ERR_NO_MEM;
    }
    for (int i = 0; i < MAX_DIRECT; i++) {
        g.d[i].fd = -1;
    }
    g.server = server;
    g.ready = true;
    ESP_LOGI(TAG, "direct injection ready (no loopback socket)");
    return ESP_OK;
}

int bitbang_httpd_direct_submit(const char *peer_id, void *dc, uint32_t stream,
                                const char *method, const char *path,
                                const cJSON *headers,
                                const uint8_t *body, size_t body_len,
                                int64_t t0)
{
    if (!g.ready) {
        return -1;
    }

    xSemaphoreTake(g.lock, portMAX_DELAY);
    direct_t *d = NULL;
    for (int i = 0; i < MAX_DIRECT; i++) {
        if (!g.d[i].in_use) { d = &g.d[i]; break; }
    }
    if (d == NULL) {
        xSemaphoreGive(g.lock);
        ESP_LOGW(TAG, "no free direct slot");
        return -1;
    }
    memset(d, 0, sizeof(*d));
    d->in_use = true;
    if (++g.gen >= (UINT32_MAX >> CTX_IDX_BITS)) {
        g.gen = 1;              /* wraps within what the context can carry */
    }
    d->gen = g.gen;
    d->fd = -1;
    d->stream = stream;
    d->dc = dc;
    strncpy(d->peer, peer_id ? peer_id : "", sizeof(d->peer) - 1);
    d->state = R_HEAD;
    d->t0 = t0;
    xSemaphoreGive(g.lock);

    /* Serialise the whole request up front so recv_fn never has to wait.
     * The path comes from the browser and carries the query string, so it
     * counts toward the size like everything else; 512 covers the fixed
     * text around it. */
    if (method == NULL) method = "GET";
    if (path == NULL) path = "/";
    size_t cap = 512 + strlen(method) + strlen(path) + body_len;
    const cJSON *h = NULL;
    cJSON_ArrayForEach(h, headers) {
        if (h->string && cJSON_IsString(h)) {
            cap += strlen(h->string) + strlen(cJSON_GetStringValue(h)) + 4;
        }
    }
    uint8_t *req = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (req == NULL) {
        req = malloc(cap);
    }
    if (req == NULL) {
        xSemaphoreTake(g.lock, portMAX_DELAY);
        direct_free(d);
        xSemaphoreGive(g.lock);
        return -1;
    }

    int n = snprintf((char *) req, cap,
                     "%s %s HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n",
                     method, path);
    cJSON_ArrayForEach(h, headers) {
        if (h->string == NULL || !cJSON_IsString(h) ||
            bitbang_httpd_skip_request_header(h->string)) continue;
        n += snprintf((char *) req + n, cap - n, "%s: %s\r\n",
                      h->string, cJSON_GetStringValue(h));
    }
    if (body_len > 0) {
        n += snprintf((char *) req + n, cap - n, "Content-Length: %u\r\n",
                      (unsigned) body_len);
    }
    n += snprintf((char *) req + n, cap - n, "\r\n");
    if (body_len > 0) {
        memcpy(req + n, body, body_len);
        n += (int) body_len;
    }

    int fd = eventfd(0, 0);
    if (fd < 0) {
        free(req);
        xSemaphoreTake(g.lock, portMAX_DELAY);
        direct_free(d);
        xSemaphoreGive(g.lock);
        ESP_LOGE(TAG, "eventfd failed");
        return -1;
    }

    xSemaphoreTake(g.lock, portMAX_DELAY);
    d->req = req;
    d->req_len = (size_t) n;
    d->fd = fd;
    xSemaphoreGive(g.lock);

    /* The session has to be registered from httpd's own task.
     *
     * httpd blocks in select() over an fd set it built before this
     * descriptor existed, so adding a session from outside is invisible to
     * the select already in progress and writing to the eventfd wakes
     * nobody. httpd_queue_work runs the callback on the httpd task between
     * selects, which is the one moment the set is rebuilt. */
    if (httpd_queue_work(g.server, inject_work, d) != ESP_OK) {
        ESP_LOGE(TAG, "httpd_queue_work failed");
        xSemaphoreTake(g.lock, portMAX_DELAY);
        close(fd);
        direct_free(d);
        xSemaphoreGive(g.lock);
        return -1;
    }
    return 0;
}
