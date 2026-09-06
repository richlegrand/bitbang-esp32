/* Raw transport benchmark: how fast can this device push bytes to a browser
 * over the data channel, and does partial reliability change the answer.
 *
 * No camera and no HTTP. A frame here is a fixed-size buffer with a sequence
 * number in it, so the numbers describe the transport and nothing else --
 * scene content and JPEG size cannot move them.
 *
 * The browser starts a run by asking for one: __bitbangConnection.startBench()
 * opens a stream whose SYN carries {"bench":true}. Any other request gets a
 * page explaining that. The device then sweeps message sizes, sending flat out
 * at each one, and reports what it managed to offer the transport. The browser
 * reports what actually arrived, which is the half that matters once delivery
 * stops being guaranteed.
 */

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_wifi.h"

#include "cJSON.h"

#include "app_webrtc.h"
#include "bitbang_verify.h"
#include "bench.h"

/* A Kconfig bool that is off produces no define at all, not a zero. */
#ifndef CONFIG_BITBANG_BENCH_UNORDERED
#define CONFIG_BITBANG_BENCH_UNORDERED 0
#endif

/* Hold the data rate fixed while message size varies.
 *
 * Without this the two move together -- bigger messages simply go faster -- so
 * a sweep cannot say which one costs the peer's connectivity checks. Measured
 * across two runs, everything under about 290 KB/s kept its checks and
 * everything over about 300 KB/s lost a third to a half, at every size
 * including 4 KB. That points at rate, but only a run where rate is pinned can
 * separate them. */
#ifndef CONFIG_BITBANG_BENCH_RATE_KBPS
#define CONFIG_BITBANG_BENCH_RATE_KBPS 0
#endif

static const char *TAG = "bench";

/* Label of the channel the benchmark sends on. The SWSP channel keeps its own
 * name and its own delivery guarantees. */
#define BENCH_VIDEO_CHANNEL "video"

/* Handle for that channel, learned when it opens -- with more than one channel
 * the open callback is the only place a handle appears, and the label is how
 * we tell them apart. */
static void *s_video_dc;

static void on_channel_open(void *dc, const char *label, const char *peer_id)
{
    (void) peer_id;
    if (label != NULL && strcmp(label, BENCH_VIDEO_CHANNEL) == 0) {
        s_video_dc = dc;
        ESP_LOGW(TAG, "video channel open (%p)", dc);
    }
}

#define SWSP_FLAG_SYN 0x0001
#define SWSP_FLAG_DAT 0x0000
#define SWSP_FLAG_FIN 0x0004

/* Sizes swept, smallest first. The upper end is past a VGA JPEG on purpose:
 * we want to see where per-message cost stops mattering, not just cover the
 * sizes video happens to use. */
/* One size, sweeping rate.
 *
 * Holding the rate at 245 KB/s and varying message size from 4 KB to 16 KB
 * cost nothing at all -- 41 connectivity checks sent, 41 answered. So size is
 * free and rate is the whole story, and the question left is where the knee
 * is. 16 KB is what a VGA JPEG actually weighs, so that is the size to find it
 * at. */
/* 8192, matching what the camera actually puts on the wire: it sends through
 * httpd, whose direct-injection path coalesces at OUT_MAX 8192, so its SWSP
 * messages are 8200 bytes regardless of frame size. The earlier sweeps used
 * 16 KB and were therefore not measuring the camera's configuration. */
/* Sweeping the send buffer, at the message size the camera actually produces.
 *
 * Every SO_SNDBUF value tried so far was chosen with one channel and 8 KB
 * messages. The camera now sends whole frames on their own channel, so
 * messages are 15 to 20 KB and vary with the scene, and 48 KB holds only two
 * and a half of them. On a cellular link that was enough to stall the stream
 * completely -- the buffer never drained, every send hit the 5 s timeout, and
 * 125 of every 126 frames were dropped -- while the connection itself stayed
 * healthy. */
static const size_t k_message_size = 19000;

/* Set to a byte count to hold one buffer for the whole run instead of
 * sweeping. The first sweep died partway through the second phase: the
 * device kept transmitting at full rate with every connectivity check
 * answered, while the browser received a clean prefix and then nothing.
 * Holding the buffer flat keeps every other part of the run identical --
 * same phases, same drain gaps, same setsockopt calls -- so if it survives,
 * raising the buffer under load is what breaks it, and if it dies at the
 * same point, the sweep was never involved. */
#define BENCH_FIXED_SNDBUF 49152

#if BENCH_FIXED_SNDBUF
static const uint32_t k_sndbufs[] = {BENCH_FIXED_SNDBUF, BENCH_FIXED_SNDBUF, BENCH_FIXED_SNDBUF,
                                     BENCH_FIXED_SNDBUF, BENCH_FIXED_SNDBUF, BENCH_FIXED_SNDBUF};
#else
static const uint32_t k_sndbufs[] = {32768, 49152, 65536, 98304, 131072, 196608};
#endif
#define N_SNDBUFS (sizeof(k_sndbufs) / sizeof(k_sndbufs[0]))

#define SEQ_BYTES 4

static struct {
    SemaphoreHandle_t go;
    char peer[64];
    void *dc;
    uint32_t stream;
    bool running;
} b;

/* One pass at one message size. Returns bytes actually handed to the
 * transport, which is not the same as bytes delivered. */
static uint64_t blast(size_t size, uint32_t rate_kbps, uint32_t seconds, uint32_t *pSeq)
{
    uint8_t *buf = malloc(size);
    if (buf == NULL) {
        ESP_LOGE(TAG, "no memory for a %u byte message", (unsigned) size);
        return 0;
    }
    /* Content is irrelevant to the transport but compressible content would
     * not be irrelevant to anything downstream, so make it look like noise. */
    for (size_t i = SEQ_BYTES; i < size; i++) {
        buf[i] = (uint8_t) (i * 31u);
    }

    uint64_t bytes = 0, frames = 0, in_send = 0;
    int64_t t0 = esp_timer_get_time();
    int64_t deadline = t0 + (int64_t) seconds * 1000000;

    while (esp_timer_get_time() < deadline) {
        uint32_t seq = (*pSeq)++;
        buf[0] = seq & 0xff;
        buf[1] = (seq >> 8) & 0xff;
        buf[2] = (seq >> 16) & 0xff;
        buf[3] = (seq >> 24) & 0xff;

        /* Pace to the configured rate, if one is set. Sleeping before the
         * send rather than after keeps the interval measured from the same
         * point regardless of how long the send takes. */
        if (rate_kbps > 0) {
            int64_t due = t0 + (int64_t) bytes * 1000 / rate_kbps;
            int64_t now = esp_timer_get_time();
            if (due > now + 1000) {
                vTaskDelay(pdMS_TO_TICKS((due - now) / 1000));
            }
        }

        int64_t s0 = esp_timer_get_time();
        /* Straight onto the video channel, with no SWSP header: one frame
         * per SCTP message, so the message boundary is the frame boundary and
         * a lifetime can abandon whole frames. */
        int rc = (app_webrtc_send_data_channel_message(b.peer, s_video_dc, true,
                                                       buf, size) == WEBRTC_STATUS_SUCCESS)
                     ? 0 : -1;
        in_send += esp_timer_get_time() - s0;
        if (rc != 0) {
            ESP_LOGW(TAG, "send failed at %u bytes", (unsigned) size);
            break;
        }
        bytes += size;
        frames++;
    }

    double secs = (esp_timer_get_time() - t0) / 1e6;
    ESP_LOGW(TAG, "offered: %5u B x %4llu = %6.0f KB/s, %.2f ms/msg in send, %.0f%% busy",
             (unsigned) size, (unsigned long long) frames,
             bytes / 1024.0 / secs,
             frames ? (in_send / 1000.0 / frames) : 0.0,
             100.0 * in_send / (secs * 1e6));

    free(buf);
    return bytes;
}

/* Is there any CPU left?
 *
 * The "% busy" figures elsewhere measure time inside the send call, which
 * includes waiting, so they say nothing about whether the chip is actually
 * saturated -- and every conclusion about what the remaining per-packet cost
 * means depends on that. A task at the idle priority spinning on a counter
 * measures it directly: whatever fraction of the unloaded count it still
 * reaches under load is the fraction of that core going spare.
 *
 * One per core, because the sender and the WiFi driver need not share one. */
static volatile uint32_t s_spin[2];

static void spin_task(void *arg)
{
    int core = (int) (intptr_t) arg;
    for (;;) {
        s_spin[core]++;
    }
}

static void spin_report_task(void *arg)
{
    (void) arg;
    static uint32_t baseline[2];
    for (;;) {
        uint32_t a0 = s_spin[0], a1 = s_spin[1];
        int64_t t0 = esp_timer_get_time();
        vTaskDelay(pdMS_TO_TICKS(5000));
        double secs = (esp_timer_get_time() - t0) / 1e6;
        uint32_t d0 = (uint32_t) ((s_spin[0] - a0) / secs);
        uint32_t d1 = (uint32_t) ((s_spin[1] - a1) / secs);

        /* The first window is taken while nothing is running, so it stands in
         * for a fully idle core. */
        if (baseline[0] == 0 && d0 > 0) {
            baseline[0] = d0;
            baseline[1] = d1 ? d1 : 1;
            ESP_LOGW(TAG, "cpu: idle baseline %u / %u counts per second",
                     (unsigned) baseline[0], (unsigned) baseline[1]);
            continue;
        }
        ESP_LOGW(TAG, "cpu: core0 %.0f%% idle, core1 %.0f%% idle",
                 100.0 * d0 / baseline[0], 100.0 * d1 / baseline[1]);
    }
}

/* Print every task once the session is up. Which tasks share a priority with
 * the one that reads inbound packets is not something to infer from where
 * threads happen to be created. */
static void dump_task_table(void)
{
    UBaseType_t n = uxTaskGetNumberOfTasks();
    TaskStatus_t *st = calloc(n, sizeof(TaskStatus_t));
    if (st == NULL) {
        return;
    }
    n = uxTaskGetSystemState(st, n, NULL);
    ESP_LOGW(TAG, "-- task table: %u tasks --", (unsigned) n);
    for (UBaseType_t i = 0; i < n; i++) {
        /* xCoreID is only present when configTASKLIST_INCLUDE_COREID is set;
         * the priority is the part that matters here anyway. */
        ESP_LOGW(TAG, "  prio %2u  %s",
                 (unsigned) st[i].uxCurrentPriority, st[i].pcTaskName);
    }
    free(st);
}

static void bench_task(void *arg)
{
    (void) arg;
    for (;;) {
        xSemaphoreTake(b.go, portMAX_DELAY);

        /* Now, not at startup: connListener and bb_send are created when a
         * peer connection is established, so a table printed before that
         * cannot show the two priorities this is about. */
        dump_task_table();

        /* Label the run with the link it ran on. A rate that is safe at this
         * signal level is not safe at a weaker one -- the PHY rate falls, the
         * same payload occupies far more airtime, and airtime is what starves
         * the peer's inbound checks. Any table of safe rates has to be indexed
         * by something, and this is what we can read. */
        {
            int rssi = 0;
            wifi_ap_record_t ap;
            wifi_phy_mode_t mode = 0;
            esp_wifi_sta_get_rssi(&rssi);
            esp_wifi_sta_get_negotiated_phymode(&mode);
            if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
                ESP_LOGW(TAG, "link: rssi %d dBm, phymode %d, channel %u, ap %02x:%02x:%02x:%02x:%02x:%02x",
                         rssi, (int) mode, (unsigned) ap.primary,
                         ap.bssid[0], ap.bssid[1], ap.bssid[2],
                         ap.bssid[3], ap.bssid[4], ap.bssid[5]);
            } else {
                ESP_LOGW(TAG, "link: rssi %d dBm, phymode %d", rssi, (int) mode);
            }
        }

        ESP_LOGW(TAG, "run starting: %s%s, %u s per size",
                 CONFIG_BITBANG_BENCH_UNORDERED ? "unordered" : "ordered",
                 CONFIG_BITBANG_BENCH_LIFETIME_MS ? ", lifetime-limited" : ", reliable",
                 (unsigned) CONFIG_BITBANG_BENCH_SECONDS_PER_SIZE);

        uint32_t seq = 0;
        uint64_t total = 0;
        for (size_t i = 0; i < N_SNDBUFS; i++) {
            if (app_webrtc_set_send_buffer(s_video_dc, (int) k_sndbufs[i]) != WEBRTC_STATUS_SUCCESS) {
                ESP_LOGE(TAG, "could not set the send buffer to %u", (unsigned) k_sndbufs[i]);
                break;
            }
            ESP_LOGW(TAG, "-- send buffer %u KB, %u B messages --",
                     (unsigned) (k_sndbufs[i] / 1024), (unsigned) k_message_size);
            /* Flat out: the buffer is the throttle, and finding where it
             * settles is the point. */
            total += blast(k_message_size, 0, CONFIG_BITBANG_BENCH_SECONDS_PER_SIZE, &seq);
            /* Let the queues drain so the next size starts from rest rather
             * than inheriting a backlog from the last one. */
            vTaskDelay(pdMS_TO_TICKS(2000));
        }

        ESP_LOGW(TAG, "run complete: %llu bytes offered in %u sequence numbers",
                 (unsigned long long) total, (unsigned) seq);

        /* Tell the receiver what produced these numbers. Two runs in
         * different modes otherwise look identical in a console log, and a
         * config that failed to take is indistinguishable from a result. */
        char done[96];
        snprintf(done, sizeof(done), "{\"ordered\":%s,\"lifetime_ms\":%u}",
                 CONFIG_BITBANG_BENCH_UNORDERED ? "false" : "true",
                 (unsigned) CONFIG_BITBANG_BENCH_LIFETIME_MS);
        bitbang_swsp_send_frame(b.peer, b.dc, b.stream, SWSP_FLAG_FIN, done, strlen(done));
        b.running = false;
    }
}

static const char BENCH_PAGE[] =
    "<!doctype html><meta charset=utf-8><title>BitBang transport benchmark</title>"
    "<style>body{font:14px/1.5 system-ui;margin:3rem auto;max-width:34rem}"
    "code{background:#eee;padding:.15rem .35rem;border-radius:3px}</style>"
    "<h1>Transport benchmark</h1>"
    "<p>This device answers one thing: a benchmark run. Open the console and call"
    " <code>__bitbangConnection.startBench()</code>.</p>"
    "<p>The device sweeps message sizes and sends flat out at each one. Results"
    " print here when the run finishes, and on the serial console at the device"
    " end. Compare the two: the device reports what it offered to the transport,"
    " the browser what actually arrived.</p>";

/* Answer an ordinary request so a page load completes cleanly rather than
 * hanging. Same reply shape as the built-in hello-world: a SYN carrying the
 * metadata, the body, then FIN. */
static void serve_page(const char *peer_id, void *dc, uint32_t stream)
{
    cJSON *hdrs = cJSON_CreateObject();
    cJSON_AddStringToObject(hdrs, "Content-Type", "text/html; charset=utf-8");
    char clen[16];
    snprintf(clen, sizeof(clen), "%u", (unsigned) (sizeof(BENCH_PAGE) - 1));
    cJSON_AddStringToObject(hdrs, "Content-Length", clen);

    cJSON *meta = cJSON_CreateObject();
    cJSON_AddNumberToObject(meta, "status", 200);
    cJSON_AddItemToObject(meta, "headers", hdrs);
    char *meta_s = cJSON_PrintUnformatted(meta);
    cJSON_Delete(meta);
    if (meta_s == NULL) {
        return;
    }
    bitbang_swsp_send_frame(peer_id, dc, stream, SWSP_FLAG_SYN, meta_s, strlen(meta_s));
    cJSON_free(meta_s);
    bitbang_swsp_send_frame(peer_id, dc, stream, SWSP_FLAG_DAT, BENCH_PAGE, sizeof(BENCH_PAGE) - 1);
    bitbang_swsp_send_frame(peer_id, dc, stream, SWSP_FLAG_FIN, "", 0);
}

/* A run has to be asked for explicitly. The browser fetches a page before
 * anyone can type anything, and starting a run on that request would flood
 * the channel the page is still loading over. */
static int on_stream(const char *peer_id, void *dc, uint32_t stream,
                     uint16_t flags, const uint8_t *payload, size_t len)
{
    if (!(flags & SWSP_FLAG_SYN)) {
        return 0;
    }

    bool wants_bench = false;
    if (payload != NULL && len > 0) {
        cJSON *req = cJSON_ParseWithLength((const char *) payload, len);
        if (req != NULL) {
            wants_bench = cJSON_IsTrue(cJSON_GetObjectItem(req, "bench"));
            cJSON_Delete(req);
        }
    }
    if (!wants_bench) {
        serve_page(peer_id, dc, stream);
        return 0;
    }

    /* The trigger arrives on the SWSP channel but the data goes out on the
     * video one, and the two open independently. Refusing here beats blasting
     * into a null handle. */
    if (s_video_dc == NULL) {
        ESP_LOGE(TAG, "video channel is not open; cannot start a run");
        serve_page(peer_id, dc, stream);
        return 0;
    }

    if (b.running) {
        ESP_LOGW(TAG, "run already in progress, ignoring stream %u", (unsigned) stream);
        return 0;
    }

    b.peer[0] = '\0';
    if (peer_id != NULL) {
        strncpy(b.peer, peer_id, sizeof(b.peer) - 1);
    }
    b.dc = dc;
    b.stream = stream;
    b.running = true;

    /* Called on the data-channel task: hand off rather than blocking it. */
    xSemaphoreGive(b.go);
    return 0;
}

void bitbang_bench_start(void)
{
    /* Two channels. "bitbang" carries SWSP as it always has -- control,
     * HTTP, the page -- and must stay ordered and reliable because a lost
     * frame there truncates a response. "video" is what the benchmark writes
     * to, and is where unordered delivery and a message lifetime become
     * possible without touching the other. */
    app_webrtc_declare_data_channel("bitbang", NULL);

    static app_webrtc_data_channel_init_t video_init;
    video_init.ordered = !CONFIG_BITBANG_BENCH_UNORDERED;
    video_init.max_packet_lifetime_ms = CONFIG_BITBANG_BENCH_LIFETIME_MS;
    video_init.max_retransmits = 0;
    app_webrtc_declare_data_channel(BENCH_VIDEO_CHANNEL, &video_init);

    b.go = xSemaphoreCreateBinary();
    if (b.go == NULL) {
        ESP_LOGE(TAG, "no semaphore");
        return;
    }
    /* PSRAM stack: this task calls into SCTP and DTLS. */
    xTaskCreate(bench_task, "bench", 8192, NULL, 5, NULL);
    xTaskCreatePinnedToCore(spin_task, "spin0", 1536, (void *) 0, 0, NULL, 0);
    xTaskCreatePinnedToCore(spin_task, "spin1", 1536, (void *) 1, 0, NULL, 1);
    xTaskCreate(spin_report_task, "spinrep", 3072, NULL, 1, NULL);
    bitbang_swsp_set_stream_handler(on_stream);
    bitbang_set_channel_open_handler(on_channel_open);

    ESP_LOGI(TAG, "ready -- open a stream from the browser to start a run");
}
