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

/* Kilobytes per second the stream will not exceed.
 *
 * Bytes rather than frames, because frame size tracks the scene: measured
 * between 9.2 KB in a dark room and 18.2 KB in a lit one. A frame rate chosen
 * for one lighting condition is twice the intended byte rate in the other,
 * which is how the original problem started.
 *
 * 290 is where the transport measured clean. Above it the peer's connectivity
 * checks start going missing -- not because the device is busy (it sits at 1-5%
 * during this) but because outbound traffic crowds the air they have to arrive
 * through, and a browser that stops hearing responses eventually drops the
 * connection. The knee at this signal level was between 290 and 335; 290 held
 * the gap between checks at the peer's own cadence, meaning none were lost.
 *
 * This number is a property of a link, not a constant of nature -- at weaker
 * signal the PHY rate falls and the same bytes take far more airtime. It is
 * set conservatively rather than modelled, because a model built from one
 * measurement mispredicts as soon as anything it does not account for moves.
 *
 * At 12 KB frames this allows roughly 24 fps. */
#define TARGET_KBPS     290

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

    int64_t rate_t0 = esp_timer_get_time();
    uint64_t rate_bytes = 0;

    while (true) {
        /* Pace on bytes already sent, before capturing rather than after:
         * a frame captured and then held is stale by the time it goes out. */
        int64_t due = rate_t0 + (int64_t) (rate_bytes / TARGET_KBPS) * 1000;
        int64_t now = esp_timer_get_time();
        if (due > now + 1000) {
            vTaskDelay(pdMS_TO_TICKS((due - now) / 1000));
        }

        camera_fb_t *fb = esp_camera_fb_get();
        if (fb == NULL) {
            ESP_LOGE(TAG, "capture failed");
            res = ESP_FAIL;
            break;
        }
        size_t fb_len_for_stats = fb->len;
        int hlen = snprintf(part, sizeof(part), STREAM_PART, (unsigned) fb->len);

        if ((res = httpd_resp_send_chunk(req, STREAM_BOUNDARY, strlen(STREAM_BOUNDARY))) == ESP_OK &&
            (res = httpd_resp_send_chunk(req, part, hlen)) == ESP_OK) {
            res = httpd_resp_send_chunk(req, (const char *) fb->buf, fb->len);
        }
        win_bytes += fb_len_for_stats;
        rate_bytes += fb_len_for_stats;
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
        .fb_count = 2,
        .fb_location = CAMERA_FB_IN_PSRAM,
        .grab_mode = CAMERA_GRAB_WHEN_EMPTY,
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
