/*
 * A camera web server, written against the stock esp_http_server API and
 * nothing else. It does not know it is being reached over a data channel.
 *
 * Written rather than lifted: the closest ready-made server is esp-who's
 * app_httpd.cpp, which is C++ and pulls in their whole module tree
 * (detection pipelines, board peripherals). This is the same handful of
 * httpd calls that file uses -- register_uri_handler, resp_set_type,
 * resp_set_hdr, resp_send, resp_send_chunk -- without the dependency.
 *
 * /        a page with an <img> pointing at /stream
 * /jpg     one frame
 * /stream  multipart/x-mixed-replace, the handler that never returns
 */

#include <string.h>
#include <errno.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_camera.h"
#include "lwip/sockets.h"
#include "esp_http_server.h"
#include "esp_timer.h"
#include "camera_server.h"

static const char *TAG = "camera_server";

httpd_handle_t camera_server_handle;

/* ESP32-S3-EYE. Taken from esp-who's app_peripherals.h. */
#define PIN_PWDN    -1
#define PIN_RESET   -1
#define PIN_XCLK    15
#define PIN_SIOD     4
#define PIN_SIOC     5
#define PIN_D7      16
#define PIN_D6      17
#define PIN_D5      18
#define PIN_D4      12
#define PIN_D3      10
#define PIN_D2       8
#define PIN_D1       9
#define PIN_D0      11
#define PIN_VSYNC    6
#define PIN_HREF     7
#define PIN_PCLK    13

/* Frames per reported window.
 *
 * 30 was too few: at ~10fps that is a three second sample, short enough to
 * catch Wi-Fi retries and camera jitter rather than average them out, and
 * the scatter was wide enough to read trends into that were not there. A
 * couple of hundred frames is ~20s, which smooths that without hiding a
 * real change. */
#define STATS_WINDOW 200

/* No rate cap.
 *
 * The loop clocks itself: httpd_resp_send_chunk blocks when the transport
 * cannot take more, so the frame rate is whatever the link carries and it
 * follows the link rather than a number chosen on one particular afternoon.
 *
 * That property is what the reference ESP32 camera server gets for free from a
 * 5760-byte socket buffer, and what 518 KB of queue and send buffer in this
 * path destroyed -- the producer could run most of a second ahead of the wire,
 * so it never felt backpressure until the backlog was already stale. With that
 * down to 97 KB the transport self-limits at about 284 KB/s on this link, the
 * producer blocks rather than piling up, and the peer's connectivity checks
 * stop going missing.
 *
 * A fixed cap was tried here and removed. It can only be wrong in one
 * direction or the other: too low wastes a good link, too high crowds a poor
 * one, and it cannot know which it is on. */

#define PART_BOUNDARY "bitbangframe"
static const char STREAM_CONTENT_TYPE[] =
    "multipart/x-mixed-replace;boundary=" PART_BOUNDARY;
static const char STREAM_BOUNDARY[] = "\r\n--" PART_BOUNDARY "\r\n";
static const char STREAM_PART[] =
    "Content-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n";

static const char INDEX_HTML[] =
    "<!doctype html><meta charset=utf-8>"
    "<meta name=viewport content=\"width=device-width,initial-scale=1\">"
    "<title>esp32-s3-eye</title>"
    "<style>body{font:16px system-ui;margin:0;background:#111;color:#eee;"
    "text-align:center}img{max-width:100%;height:auto;display:block;margin:0 auto}"
    "p{margin:.6rem}a{color:#6cf}</style>"
    "<p>ESP32-S3-EYE over BitBang &middot; <a href=\"/jpg\">single frame</a></p>"
    "<img src=\"/stream\" alt=\"camera\">";

static esp_err_t index_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, INDEX_HTML, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t jpg_handler(httpd_req_t *req)
{
    camera_fb_t *fb = esp_camera_fb_get();
    if (fb == NULL) {
        ESP_LOGE(TAG, "capture failed");
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "Content-Disposition", "inline; filename=capture.jpg");
    esp_err_t res = httpd_resp_send(req, (const char *) fb->buf, fb->len);
    esp_camera_fb_return(fb);
    return res;
}

/* Loops until a send fails, which is how it learns the client went away.
 * Occupies its worker for as long as someone is watching -- the same
 * arrangement esp_http_server has over Wi-Fi. */
/* -- The hand-off between capture and network --
 *
 * Two threads, because the driver's frame queue cannot serve both jobs at
 * once. It is the buffer pool that keeps DMA flowing and it is the hand-off to
 * the sender, and those want opposite depths: esp_camera_fb_get is FIFO, so a
 * deep queue hands over a frame that is (depth - 1) frame periods old, while a
 * shallow one leaves the driver with nothing to DMA into while the network
 * holds a buffer.
 *
 * Splitting them settles it. The camera thread drains the driver queue as fast
 * as frames appear, so the queue stays near-empty and its depth stops
 * determining staleness. It publishes into a one-deep slot where a newer frame
 * displaces an older one, so the sender always gets the freshest frame. And it
 * returns buffers without waiting for the network, so the driver keeps
 * circulating.
 *
 * Frames captured while the network is busy are discarded here rather than
 * queued, which is the whole point: a frame that could not be sent when it was
 * current is worth less than the one behind it. */
static SemaphoreHandle_t s_slot_lock;
static camera_fb_t *s_slot;              /* newest frame not yet taken */
static TaskHandle_t s_video_task;        /* woken when a frame is published */
static volatile int s_viewers;
static SemaphoreHandle_t s_wake_camera;

/* Take the pending frame, if there is one. Caller owns it and must return it. */
static camera_fb_t *slot_take(void)
{
    camera_fb_t *fb = NULL;
    xSemaphoreTake(s_slot_lock, portMAX_DELAY);
    fb = s_slot;
    s_slot = NULL;
    xSemaphoreGive(s_slot_lock);
    return fb;
}

static void camera_task(void *arg)
{
    (void) arg;
    for (;;) {
        if (s_viewers == 0) {
            /* Nothing to feed. Park rather than burn the sensor and the CPU;
             * a stream starting gives this back. */
            xSemaphoreTake(s_wake_camera, portMAX_DELAY);
            continue;
        }

        int64_t t_get = esp_timer_get_time();
        camera_fb_t *fb = esp_camera_fb_get();
        if (fb == NULL) {
            ESP_LOGW(TAG, "camera: fb_get returned nothing");
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        camera_fb_t *displaced = NULL;
        xSemaphoreTake(s_slot_lock, portMAX_DELAY);
        displaced = s_slot;
        s_slot = fb;
        xSemaphoreGive(s_slot_lock);

        {
            /* How long fb_get waited, and how often a publish displaced
             * nothing -- which is the case that returns no buffer to the
             * driver and is the one that can starve it. */
            static uint32_t n, dropped;
            static int64_t sum_wait, worst_wait, win;
            int64_t now = esp_timer_get_time();
            sum_wait += now - t_get;
            if (now - t_get > worst_wait) worst_wait = now - t_get;
            n++;
            if (displaced != NULL) dropped++;
            if (win == 0) win = now;
            else if (now - win > 5000000) {
                ESP_LOGW(TAG, "camera: %u captured, %u displaced, fb_get wait avg %.0f ms worst %.0f ms",
                         (unsigned) n, (unsigned) dropped,
                         sum_wait / 1000.0 / n, worst_wait / 1000.0);
                n = dropped = 0; sum_wait = worst_wait = 0; win = now;
            }
        }

        /* Straight back to the driver, so it never waits on us. */
        if (displaced != NULL) {
            esp_camera_fb_return(displaced);
        }
        if (s_video_task != NULL) {
            xTaskNotifyGive(s_video_task);
        }
    }
}

static esp_err_t stream_handler(httpd_req_t *req)
{
    char part[64];
    esp_err_t res = httpd_resp_set_type(req, STREAM_CONTENT_TYPE);
    if (res != ESP_OK) {
        return res;
    }
    httpd_resp_set_hdr(req, "X-Framerate", "60");

    /* Rate over the last window, not since the stream began.
     *
     * A cumulative average decays asymptotically toward the steady rate and
     * never arrives, so an early fast burst -- the pipeline filling before
     * the link becomes the constraint -- makes the camera look like it is
     * slowing down for minutes. Every fps figure measured that way reads
     * high, by an amount that depends on how long the stream has run. */
    int64_t t0 = esp_timer_get_time();
    int64_t win_t0 = t0, win_bytes = 0, last_frame_us = t0;
    int64_t gap_min = INT64_MAX, gap_max = 0;
    uint32_t frames = 0, win_frames = 0;

    /* One viewer. The hand-off slot holds a single frame, so a second stream
     * would steal frames from the first rather than get its own; the fix if
     * that is ever wanted is a slot per viewer, not a deeper slot. */
    if (s_viewers > 0) {
        ESP_LOGW(TAG, "a stream is already running; refusing a second");
        return ESP_FAIL;
    }

    /* Discard anything left in the slot. The camera thread can publish one
     * more frame after the previous viewer left -- it may already have been
     * inside esp_camera_fb_get when the count dropped -- and that frame is now
     * as old as the gap between viewers. */
    {
        camera_fb_t *stale = slot_take();
        if (stale != NULL) {
            esp_camera_fb_return(stale);
        }
    }

    s_video_task = xTaskGetCurrentTaskHandle();
    s_viewers++;
    xSemaphoreGive(s_wake_camera);

    while (true) {
        /* Whatever the camera thread has most recently published. Waiting here
         * costs nothing: the network is the bottleneck, so by the time a send
         * finishes there is normally already a newer frame waiting. */
        camera_fb_t *fb = slot_take();
        while (fb == NULL) {
            /* Waiting is normal -- the camera has a frame period of its own,
             * and after a long send there may briefly be nothing new. Only
             * complain if it goes quiet for long enough to mean something is
             * wrong; ending the stream over it just turns a hiccup into a
             * disconnection. */
            if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000)) == 0) {
                ESP_LOGW(TAG, "no frame for a second, still waiting");
            }
            fb = slot_take();
        }
        size_t fb_len_for_stats = fb->len;
        int hlen = snprintf(part, sizeof(part), STREAM_PART, (unsigned) fb->len);

        if ((res = httpd_resp_send_chunk(req, STREAM_BOUNDARY, strlen(STREAM_BOUNDARY))) == ESP_OK &&
            (res = httpd_resp_send_chunk(req, part, hlen)) == ESP_OK) {
            res = httpd_resp_send_chunk(req, (const char *) fb->buf, fb->len);
        }
        win_bytes += fb_len_for_stats;
        esp_camera_fb_return(fb);
        if (res != ESP_OK) {
            break;
        }

        frames++;
        win_frames++;
        {
            int64_t now = esp_timer_get_time();
            int64_t gap = now - last_frame_us;
            last_frame_us = now;
            if (gap < gap_min) gap_min = gap;
            if (gap > gap_max) gap_max = gap;
        }
        if (win_frames >= STATS_WINDOW) {
            int64_t now = esp_timer_get_time();
            double secs = (now - win_t0) / 1e6;
            ESP_LOGI(TAG,
                     "%u frames | %.1f fps over %.0fs, %.0f KB/s, %.1f KB/frame"
                     " | frame gap %.0f-%.0f ms",
                     (unsigned) frames, win_frames / secs, secs,
                     win_bytes / 1024.0 / secs,
                     win_bytes / 1024.0 / win_frames,
                     gap_min / 1000.0, gap_max / 1000.0);
            win_t0 = now;
            win_frames = 0;
            win_bytes = 0;
            gap_min = INT64_MAX;
            gap_max = 0;
        }
    }
    s_viewers--;
    s_video_task = NULL;
    {
        /* Do not leave a frame held after the viewer is gone. */
        camera_fb_t *stale = slot_take();
        if (stale != NULL) {
            esp_camera_fb_return(stale);
        }
    }
    ESP_LOGI(TAG, "stream ended after %u frames", (unsigned) frames);
    return res;
}

/* Nagle off on each accepted connection.
 *
 * The stream handler writes three chunks per frame -- boundary, part
 * header, then the JPEG -- and two small writes followed by a large one is
 * exactly what Nagle holds: the second waits for an ACK the peer is sitting
 * on for up to its delayed-ACK timer. Over Wi-Fi that cost this example
 * more than half its frame rate. esp_http_server only sets TCP_NODELAY on
 * its error path, so a handler that wants it has to ask. */
static esp_err_t sock_nodelay(httpd_handle_t hd, int sockfd)
{
    int one = 1;
    if (setsockopt(sockfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) < 0) {
        /* Fails on a non-socket descriptor, which is what direct injection
         * hands us. Nothing to turn off there. */
        ESP_LOGD(TAG, "TCP_NODELAY not applicable: %d", errno);
    }
    return ESP_OK;
}

static esp_err_t camera_init(void)
{
    camera_config_t cfg = {
        .pin_pwdn = PIN_PWDN, .pin_reset = PIN_RESET, .pin_xclk = PIN_XCLK,
        .pin_sccb_sda = PIN_SIOD, .pin_sccb_scl = PIN_SIOC,
        .pin_d7 = PIN_D7, .pin_d6 = PIN_D6, .pin_d5 = PIN_D5, .pin_d4 = PIN_D4,
        .pin_d3 = PIN_D3, .pin_d2 = PIN_D2, .pin_d1 = PIN_D1, .pin_d0 = PIN_D0,
        .pin_vsync = PIN_VSYNC, .pin_href = PIN_HREF, .pin_pclk = PIN_PCLK,

        .xclk_freq_hz = 20000000,
        .ledc_timer = LEDC_TIMER_0,
        .ledc_channel = LEDC_CHANNEL_0,

        /* JPEG straight from the sensor: the alternative is converting every
         * frame on the CPU, which this does not have the time for. */
        .pixel_format = PIXFORMAT_JPEG,
        .frame_size = FRAMESIZE_VGA,
        .jpeg_quality = 12,
        /* Four. Three things hold a buffer at any moment -- one in the
         * hand-off slot, one being sent, one being filled -- which leaves the
         * driver with exactly one and no room to start the next capture while
         * the current one is still queued. Three works only if nothing ever
         * overlaps; four gives the driver a spare so capture keeps running
         * while the network holds a frame. 61 KB each in PSRAM. */
        .fb_count = 4,
        .fb_location = CAMERA_FB_IN_PSRAM,
        /* Shortest queue the driver will give us for this fb_count. It
         * matters less than it would without the camera thread, which drains
         * the queue as fast as frames arrive -- but a shorter queue is still
         * strictly fresher, and nothing here wants the older end of it.
         *
         * Note this is not a different policy: the driver purges the oldest
         * frame when the queue is full in either mode (cam_hal.c). LATEST just
         * makes the queue one shorter. */
        .grab_mode = CAMERA_GRAB_LATEST,
    };

    esp_err_t err = esp_camera_init(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_camera_init: %s", esp_err_to_name(err));
        return err;
    }
    sensor_t *s = esp_camera_sensor_get();
    if (s != NULL) {
        ESP_LOGI(TAG, "sensor pid 0x%02x", s->id.PID);
        /* The S3-EYE's module is mounted upside down relative to the
         * sensor's default orientation. */
        s->set_vflip(s, 1);
        s->set_hmirror(s, 1);
    }
    return ESP_OK;
}

esp_err_t camera_server_start(void)
{
    esp_err_t err = camera_init();
    if (err != ESP_OK) {
        return err;
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 80;
    config.ctrl_port = 32768;
    config.max_uri_handlers = 8;
    config.lru_purge_enable = true;
    config.open_fn = sock_nodelay;

    httpd_handle_t server = NULL;
    s_slot_lock = xSemaphoreCreateMutex();
    s_wake_camera = xSemaphoreCreateBinary();
    if (s_slot_lock == NULL || s_wake_camera == NULL) {
        ESP_LOGE(TAG, "could not create the frame hand-off");
        return ESP_ERR_NO_MEM;
    }
    /* Above the httpd task that sends, so a finished capture is published
     * before the sender goes looking for it, and below the driver's own
     * cam_task. */
    xTaskCreate(camera_task, "camera", 4096, NULL, 6, NULL);

    err = httpd_start(&server, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start: %s", esp_err_to_name(err));
        return err;
    }

    httpd_uri_t index_uri  = { .uri = "/",       .method = HTTP_GET, .handler = index_handler };
    httpd_uri_t jpg_uri    = { .uri = "/jpg",    .method = HTTP_GET, .handler = jpg_handler };
    httpd_uri_t stream_uri = { .uri = "/stream", .method = HTTP_GET, .handler = stream_handler };
    httpd_register_uri_handler(server, &index_uri);
    httpd_register_uri_handler(server, &jpg_uri);
    httpd_register_uri_handler(server, &stream_uri);

    camera_server_handle = server;
    ESP_LOGI(TAG, "camera server listening on 127.0.0.1:%d", config.server_port);
    return ESP_OK;
}
