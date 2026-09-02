/*
 * Two separate questions about the loopback hop, measured separately.
 *
 * Bracketing a single request tells you little: open, fetch_headers and the
 * read loop all block on the peer, so the numbers mix "doing work" with
 * "waiting", and a scheduling delay is indistinguishable from a protocol
 * stall. So instead:
 *
 *   fixed cost   many zero-length requests, total / count. Whatever a
 *                request costs before any bytes move -- connect, parse,
 *                teardown, and any timer that fires once per request.
 *
 *   per byte     one large response, bytes / elapsed. Startup stalls
 *                amortise away and what is left is the copy through lwIP.
 *
 * Both aggregate over many operations, so preemption shows up as a slightly
 * lower rate rather than as a spurious stall.
 *
 * Served from RAM on a private port, so SPIFFS is not in the measurement.
 * The earlier version timed reads off flash and could not tell storage from
 * transport.
 *
 * Two contexts, and they answer different questions:
 *
 *   at boot        nothing else is running -- no peer, no DTLS, no SCTP, no
 *                  bridge workers. Isolates the loopback path itself, which
 *                  is what decides whether eliminating the socket is worth
 *                  doing.
 *
 *   /bench, live   the same measurement while a session is up, so it
 *                  includes contention from the sender task, the bridge
 *                  workers, DTLS and Wi-Fi. This is what a real request
 *                  actually pays.
 *
 * A large gap between them means the CPU is the constraint, not the copy,
 * and no amount of transport surgery helps.
 */

#include <string.h>
#include <stdlib.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_http_server.h"
#include "esp_http_client.h"
#include "lwip/sockets.h"
#include "loopback_bench.h"

static const char *TAG = "bench";

#define BENCH_PORT   8080
#define CHUNK        4096
#define BIG_BYTES    (256 * 1024)
#define SMALL_RUNS   20
#define BIG_RUNS     3

/* Emits ?n=<bytes> of filler. Nothing touches storage. */
static esp_err_t bench_handler(httpd_req_t *req)
{
    size_t want = 0;
    char q[32];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
        char v[16];
        if (httpd_query_key_value(q, "n", v, sizeof(v)) == ESP_OK) {
            want = (size_t) strtoul(v, NULL, 10);
        }
    }
    size_t chunk = CHUNK;
    {
        char q2[48], v2[16];
        if (httpd_req_get_url_query_str(req, q2, sizeof(q2)) == ESP_OK &&
            httpd_query_key_value(q2, "c", v2, sizeof(v2)) == ESP_OK) {
            size_t c = (size_t) strtoul(v2, NULL, 10);
            if (c >= 256 && c <= 32768) {
                chunk = c;
            }
        }
    }
    httpd_resp_set_type(req, "application/octet-stream");
    if (want == 0) {
        return httpd_resp_send(req, "", 0);
    }
    char *buf = malloc(chunk);
    if (buf == NULL) {
        return httpd_resp_send_500(req);
    }
    memset(buf, 'x', chunk);
    esp_err_t res = ESP_OK;
    while (want > 0 && res == ESP_OK) {
        size_t n = want < chunk ? want : chunk;
        res = httpd_resp_send_chunk(req, buf, n);
        want -= n;
    }
    free(buf);
    if (res == ESP_OK) {
        res = httpd_resp_send_chunk(req, NULL, 0);
    }
    return res;
}

static esp_err_t nodelay(httpd_handle_t hd, int fd)
{
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    return ESP_OK;
}

/* One request, start to finish. Returns bytes read, or -1. */
static int fetch(const char *url)
{
    char *buf = malloc(CHUNK);
    if (buf == NULL) return -1;
    esp_http_client_config_t cc = { .url = url, .timeout_ms = 10000 };
    esp_http_client_handle_t c = esp_http_client_init(&cc);
    int total = -1;
    if (c != NULL) {
        if (esp_http_client_open(c, 0) == ESP_OK && esp_http_client_fetch_headers(c) >= 0) {
            int n;
            total = 0;
            while ((n = esp_http_client_read(c, buf, CHUNK)) > 0) total += n;
        }
        esp_http_client_close(c);
        esp_http_client_cleanup(c);
    }
    free(buf);
    return total;
}

/* Upper bound for anything copy-based: what the chip does moving bytes
 * around in RAM with no protocol at all. Bypassing TCP cannot beat this. */
static void memcpy_ceiling(void)
{
    const size_t n = 64 * 1024;
    char *a = malloc(n), *b = malloc(n);
    if (a == NULL || b == NULL) { free(a); free(b); return; }
    memset(a, 'x', n);
    int64_t t0 = esp_timer_get_time();
    for (int i = 0; i < 16; i++) {
        memcpy(b, a, n);
    }
    double secs = (esp_timer_get_time() - t0) / 1e6;
    ESP_LOGI(TAG, "memcpy ceiling: %.0f KB/s (internal RAM)",
             16 * n / 1024.0 / secs);
    free(a); free(b);
}

/* Throughput against write size. If it climbs steeply, per-packet cost
 * dominates and removing TCP wins a lot; if it plateaus, the ceiling is the
 * copy and the handler, and removing TCP wins little. */
static void chunk_sweep(void)
{
    static const int sizes[] = {1024, 4096, 8192, 16384};
    char url[80];
    for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        snprintf(url, sizeof(url), "http://127.0.0.1:%d/bench?n=%d&c=%d",
                 BENCH_PORT, BIG_BYTES, sizes[i]);
        fetch(url);                                  /* warmup */
        int64_t t0 = esp_timer_get_time();
        long got = 0;
        for (int r = 0; r < BIG_RUNS; r++) {
            int n = fetch(url);
            if (n < 0) { ESP_LOGE(TAG, "sweep fetch failed"); return; }
            got += n;
        }
        double secs = (esp_timer_get_time() - t0) / 1e6;
        ESP_LOGI(TAG, "  write size %5d B -> %6.0f KB/s", sizes[i],
                 got / 1024.0 / secs);
    }
}

static void run(bool with_nodelay)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = BENCH_PORT;
    cfg.ctrl_port = 32780;
    cfg.lru_purge_enable = true;
    if (with_nodelay) {
        cfg.open_fn = nodelay;
    }

    httpd_handle_t srv = NULL;
    if (httpd_start(&srv, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "bench server failed to start");
        return;
    }
    httpd_uri_t u = { .uri = "/bench", .method = HTTP_GET, .handler = bench_handler };
    httpd_register_uri_handler(srv, &u);

    char url[64];

    /* fixed cost: zero-length responses */
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/bench?n=0", BENCH_PORT);
    fetch(url);                                   /* warmup, discarded */
    int64_t t0 = esp_timer_get_time();
    for (int i = 0; i < SMALL_RUNS; i++) {
        if (fetch(url) < 0) { ESP_LOGE(TAG, "fetch failed"); goto out; }
    }
    double per_req = (esp_timer_get_time() - t0) / 1000.0 / SMALL_RUNS;

    /* per byte: one large response */
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/bench?n=%d", BENCH_PORT, BIG_BYTES);
    fetch(url);                                   /* warmup, discarded */
    int64_t t1 = esp_timer_get_time();
    long got = 0;
    for (int i = 0; i < BIG_RUNS; i++) {
        int n = fetch(url);
        if (n < 0) { ESP_LOGE(TAG, "fetch failed"); goto out; }
        got += n;
    }
    double secs = (esp_timer_get_time() - t1) / 1e6;

    ESP_LOGI(TAG, "%-9s | per request %7.2f ms | throughput %6.0f KB/s (%ld B in %.2f s)",
             with_nodelay ? "nodelay" : "default", per_req,
             got / 1024.0 / secs, got, secs);
    if (!with_nodelay) {
        ESP_LOGI(TAG, "throughput against write size (Nagle on):");
        chunk_sweep();
    }
out:
    httpd_stop(srv);
}

void loopback_bench_run(void)
{
    ESP_LOGI(TAG, "loopback (idle): %d empty requests, then %d x %d KB, from RAM",
             SMALL_RUNS, BIG_RUNS, BIG_BYTES / 1024);
    memcpy_ceiling();
    run(false);
    run(true);
}

/* Same measurement, reachable over the data channel so it can be taken
 * while a session is live. Registered on the caller's server. */
static esp_err_t bench_trigger_handler(httpd_req_t *req)
{
    ESP_LOGW(TAG, "loopback (live): running under whatever load is present");
    run(false);
    run(true);
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    return httpd_resp_send(req,
        "benchmark run; see the device log for results\n"
        "compare these against the (idle) lines printed at boot:\n"
        "  a large gap means CPU contention, not the loopback copy\n",
        HTTPD_RESP_USE_STRLEN);
}

esp_err_t loopback_bench_register(httpd_handle_t server)
{
    httpd_uri_t u = {
        .uri = "/bench", .method = HTTP_GET, .handler = bench_trigger_handler
    };
    return httpd_register_uri_handler(server, &u);
}
