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
/* Three whole SCTP fragments. 3996 was right when the fragment point was
 * 1332; the MTU came down to 1200 for the relayed path and this did not follow,
 * so every message was three full fragments plus a 480 byte runt and the bench
 * ran at 85% packing while the camera ran at 100. Keep it a multiple of
 * SCTP_MTU minus 28. */
static const size_t k_message_size = 3 * 1172;   /* 3516 */

/* Offered rate, in KB/s of payload, swept from far below capacity up to flat
 * out. The question is whether srtt is self-inflicted.
 *
 * Throughput is cwnd/srtt, and on a LAN srtt measures 110 to 170 ms where the
 * network's own round trip is a few milliseconds. If that is our own queueing
 * -- a congestion window is about 30 packets, and each costs ~1.5 ms to
 * encrypt and send, so pushing one out takes ~45 ms before anything can be
 * acknowledged -- then srtt should collapse toward the real RTT when the
 * offered rate is low, and per-packet cost is worth attacking twice over.
 * If srtt stays high even at 25 KB/s, it is the air or the peer's delayed
 * SACK, and per-packet cost barely matters.
 *
 * Read the assoc line at each rate; CONFIG_KVS_TRANSPORT_INSTRUMENTATION has
 * to be on or there is nothing to read. */
/* BENCH_SWEEP_SNDBUF: sweep the send buffer flat out instead of sweeping rate.
 *
 * The send buffer was closed as a lever once already, on the grounds that cwnd
 * settled at 33-41 KB against a 48 KB buffer with room to spare. That was at
 * MTU 1360 with 19 KB messages. At MTU 1200 cwnd has been seen at 49508 --
 * level with the buffer -- so the buffer may now be what bounds bytes in
 * flight, and throughput is in-flight over srtt.
 *
 * Watch cwnd, not just throughput. If cwnd tracks the buffer upward the lever
 * is real; if it stalls at the same value regardless, congestion control is
 * finding its own ceiling and the buffer is irrelevant again.
 *
 * One caution: raising the buffer under load once stopped delivery outright,
 * partway through a sweep, and was never explained (see the design doc). The
 * per-window counters on the browser side are what would show it. */
#define BENCH_SWEEP_SNDBUF 1

#if BENCH_SWEEP_SNDBUF
static const uint32_t k_sndbufs[] = {32768, 49152, 65536, 98304, 131072, 196608};
#define N_SNDBUFS (sizeof(k_sndbufs) / sizeof(k_sndbufs[0]))
#else
static const uint32_t k_rates_kbps[] = {25, 50, 100, 150, 200, 250, 0 /* flat out */};
#define N_RATES (sizeof(k_rates_kbps) / sizeof(k_rates_kbps[0]))
#endif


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
    /* The highest count each core has ever reached, which is what a fully idle
     * core does. Taking the first window as the baseline instead was wrong:
     * that window covers WiFi bring-up, so the reference was measured under
     * load and every later window came out above it -- core1 read 153% idle,
     * which is how the error announced itself. A running peak cannot do that,
     * and it self-corrects upward the first time a core is genuinely quiet. */
    static uint32_t peak[2];
    for (;;) {
        uint32_t a0 = s_spin[0], a1 = s_spin[1];
        int64_t t0 = esp_timer_get_time();
        vTaskDelay(pdMS_TO_TICKS(5000));
        double secs = (esp_timer_get_time() - t0) / 1e6;
        uint32_t d0 = (uint32_t) ((s_spin[0] - a0) / secs);
        uint32_t d1 = (uint32_t) ((s_spin[1] - a1) / secs);
        bool rebased = false;

        if (d0 > peak[0]) {
            peak[0] = d0;
            rebased = true;
        }
        if (d1 > peak[1]) {
            peak[1] = d1;
            rebased = true;
        }
        if (peak[0] == 0 || peak[1] == 0) {
            continue;
        }

        /* Report the busy side: idle percentage is what the counter measures,
         * but what the question is about is how much of the core the transport
         * is using. */
        ESP_LOGW(TAG, "cpu: core0 %.0f%% busy, core1 %.0f%% busy (idle peak %u/%u%s)",
                 100.0 - 100.0 * d0 / peak[0], 100.0 - 100.0 * d1 / peak[1],
                 (unsigned) peak[0], (unsigned) peak[1], rebased ? ", rebased" : "");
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

/* Where the CPU actually goes, by task.
 *
 * Total cost is about 5.5 ms of CPU per packet and the DTLS write path
 * accounts for 1.5 of it. The other 4 ms is somewhere this project has never
 * measured -- inbound SACK handling, SCTP timers, lwIP, the WiFi driver -- and
 * guessing where to put a bracket is how the last several rounds of this went
 * wrong. FreeRTOS already counts run time per task; this just reads it.
 *
 * Deltas over a window, not totals, so the numbers describe the run rather
 * than everything since boot. Percentages are of one core, so two busy tasks
 * on two cores can sum above 100. */
#define CPU_BY_TASK_MAX 40

static void cpu_by_task_report(uint32_t windowMs)
{
    TaskStatus_t *a = calloc(CPU_BY_TASK_MAX, sizeof(TaskStatus_t));
    TaskStatus_t *b2 = calloc(CPU_BY_TASK_MAX, sizeof(TaskStatus_t));
    if (a == NULL || b2 == NULL) {
        free(a);
        free(b2);
        return;
    }

    UBaseType_t na = uxTaskGetSystemState(a, CPU_BY_TASK_MAX, NULL);
    int64_t t0 = esp_timer_get_time();
    vTaskDelay(pdMS_TO_TICKS(windowMs));
    UBaseType_t nb = uxTaskGetSystemState(b2, CPU_BY_TASK_MAX, NULL);
    int64_t elapsed = esp_timer_get_time() - t0;

    ESP_LOGW(TAG, "-- cpu by task over %lld ms (%% of one core) --", (long long) (elapsed / 1000));
    for (UBaseType_t i = 0; i < nb; i++) {
        uint32_t before = 0;
        bool seen = false;
        for (UBaseType_t j = 0; j < na; j++) {
            if (a[j].xHandle == b2[i].xHandle) {
                before = a[j].ulRunTimeCounter;
                seen = true;
                break;
            }
        }
        if (!seen) {
            continue;   /* created inside the window; its share is not meaningful */
        }
        uint32_t used = b2[i].ulRunTimeCounter - before;
        double pct = 100.0 * used / (double) elapsed;
        if (pct >= 0.5) {
            ESP_LOGW(TAG, "  %5.1f%%  prio %2u  %s",
                     pct, (unsigned) b2[i].uxCurrentPriority, b2[i].pcTaskName);
        }
    }
    free(a);
    free(b2);
}

static void cpu_by_task_task(void *arg)
{
    (void) arg;
    for (;;) {
        cpu_by_task_report(5000);
    }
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
#if BENCH_SWEEP_SNDBUF
        for (size_t i = 0; i < N_SNDBUFS; i++) {
            if (app_webrtc_set_send_buffer(s_video_dc, (int) k_sndbufs[i]) != WEBRTC_STATUS_SUCCESS) {
                ESP_LOGE(TAG, "could not set the send buffer to %u", (unsigned) k_sndbufs[i]);
                break;
            }
            ESP_LOGW(TAG, "-- send buffer %u KB, %u B messages, flat out --",
                     (unsigned) (k_sndbufs[i] / 1024), (unsigned) k_message_size);
            total += blast(k_message_size, 0, CONFIG_BITBANG_BENCH_SECONDS_PER_SIZE, &seq);
            vTaskDelay(pdMS_TO_TICKS(4000));
        }
#else
        for (size_t i = 0; i < N_RATES; i++) {
            if (k_rates_kbps[i] == 0) {
                ESP_LOGW(TAG, "-- flat out, %u B messages --", (unsigned) k_message_size);
            } else {
                ESP_LOGW(TAG, "-- offered %u KB/s, %u B messages --",
                         (unsigned) k_rates_kbps[i], (unsigned) k_message_size);
            }
            total += blast(k_message_size, k_rates_kbps[i], CONFIG_BITBANG_BENCH_SECONDS_PER_SIZE, &seq);
            /* Let the queues drain so the next rate starts from rest rather
             * than inheriting a backlog from the last one. Longer than the
             * sndbuf sweep used, because a low rate after a high one has to
             * let srtt settle before the next window is meaningful. */
            vTaskDelay(pdMS_TO_TICKS(4000));
        }
#endif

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
    "<!doctype html><meta charset=utf-8><title>bitBang transport benchmark</title>"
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
    /* Priority 1: above the spinners so its own sampling is not starved, below
     * anything that does transport work so it cannot distort what it measures. */
    xTaskCreate(cpu_by_task_task, "cpuByTask", 4096, NULL, 1, NULL);
    xTaskCreatePinnedToCore(spin_task, "spin0", 1536, (void *) 0, 0, NULL, 0);
    xTaskCreatePinnedToCore(spin_task, "spin1", 1536, (void *) 1, 0, NULL, 1);
    xTaskCreate(spin_report_task, "spinrep", 3072, NULL, 1, NULL);
    bitbang_swsp_set_stream_handler(on_stream);
    bitbang_set_channel_open_handler(on_channel_open);

    ESP_LOGI(TAG, "ready -- open a stream from the browser to start a run");
}
