/*
 * The board's pins from anywhere: set each free pin to an input or an output,
 * see inputs change, switch outputs.
 *
 * io_pins.c decides which pins are free and drives them, io_history.c
 * records what they do; this file is the page, its requests and the
 * settings:
 *
 *   GET  /io                        every pin, as io_pins_state() describes
 *   POST /io?gpio=4&mode=output     set a pin's mode
 *   POST /io?gpio=4&level=1         switch an output
 *   POST /io?gpio=4&freq=1000&duty=25   PWM, or change it; either alone
 *                                       keeps the other
 *   POST /io?period=10000           sample every pin's history every 10 ms
 *   POST /io/reset                  every pin back to off, and forgotten
 *   POST /io/scope                  body: the page's scope (its own JSON), kept
 *                                   in settings and given back with GET /io
 *   POST /io/history?w=600          body "4:1234,5:88,7": the columns of
 *                                   those pins since those numbers (7 alone:
 *                                   all it has), at most w per pin, as text
 *                                   (io_history_read; empty if none)
 *
 * The page keeps one history request open at a time: the device holds it
 * until there is a new column, or HOLD_MS, so the page draws as fast as the
 * columns come and nothing queues. A WebSocket would save each request's
 * overhead, but BitBang's HTTP bridge on the device carries HTTP and the
 * console, not an app's WebSockets (bitbang_httpd.c, where a stream's type
 * is dispatched). The column numbers go in the body because the bridge takes
 * a URL of at most 512 bytes, which 40 pins' numbers come close to.
 *
 * The settings (an application's keys have no dot):
 *
 *   reserved   the board's wired pins, a list like "2,4,12-15". The web
 *              installer stores it from the board picked; for an idf.py
 *              build it is empty unless set on the settings page. Board
 *              configuration, so Restore defaults keeps it. Read once, at
 *              startup: a change takes effect at the next restart.
 *   restore    put the pins back at startup as they were last set. On.
 *   p0..p48    how each pin was last set (io_pins_describe), kept after
 *              every change from the page. Hidden.
 *   channels, tdiv, trig_mode, trig_src, trig_edge, trig_pos
 *              the page's scope, so it follows the device and not the
 *              browser. Hidden.
 *
 * Each value short: the settings module keeps at most 31 characters of one,
 * which is why the scope is six settings and the pins one each, not a blob.
 */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#include "bitbang.h"
#include "bitbang_settings.h"
#include "io_history.h"
#include "io_pins.h"

static const char *TAG = "bitbang_io";

/* -- the page -- */

extern const char index_html_start[] asm("_binary_index_html_start");
extern const char index_html_end[]   asm("_binary_index_html_end");

static volatile bool s_ready;       /* io_pins_init has run */

static bool s_restore = true;       /* the `restore` setting */

/* The scope's settings, and the pins': with the SETTINGS table, below. */
static cJSON *scope_json(void);
static void pins_changed(int gpio);
static esp_err_t scope_from(const cJSON *o, char *err, size_t errlen);
static esp_err_t bad(httpd_req_t *req, const char *why);

static esp_err_t root_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, index_html_start, index_html_end - index_html_start);
}

static esp_err_t send_json(httpd_req_t *req, cJSON *o)
{
    char *s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    if (s == NULL) {
        return httpd_resp_send_500(req);
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_sendstr(req, s);
    free(s);
    return err;
}

static esp_err_t io_get(httpd_req_t *req)
{
    if (!s_ready) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        return httpd_resp_sendstr(req, "starting");
    }
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "chip", CONFIG_IDF_TARGET);
    /* The fastest sampling the scope may ask for: the timer's, or the
     * hardware's with a scope_clock pin. */
    cJSON_AddNumberToObject(o, "period_min", io_history_period_min());
    cJSON_AddItemToObject(o, "scope", scope_json());
    cJSON_AddItemToObject(o, "pins", io_pins_state());
    return send_json(req, o);
}

/* POST /io/reset: every pin that was set goes back to off -- undriven, no
 * pull, out of PWM -- and what was kept of it with it, so a restart doesn't
 * bring it back. */
static esp_err_t reset_post(httpd_req_t *req)
{
    if (!s_ready) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        return httpd_resp_sendstr(req, "starting");
    }
    int n = 0;
    for (int g = 0; g < 64; g++) {
        char now[IO_PIN_TEXT_MAX];
        io_pins_describe(g, now, sizeof now);
        if (now[0] == '\0') {
            continue;               /* off already, or not offered */
        }
        if (io_pins_set_mode(g, IO_MODE_OFF) == ESP_OK) {
            n++;
        }
        pins_changed(g);
    }
    ESP_LOGI(TAG, "reset %d pins", n);
    return io_get(req);
}

/* POST /io/scope: the page's scope -- its channels, timebase and trigger --
 * as {"channels":"4,5","tdiv":"0.5","trig_mode":"auto","trig_src":4,
 * "trig_edge":"rising","trig_pos":10}, any of them. Each is a setting, so it
 * follows the device rather than the browser. */
static esp_err_t scope_post(httpd_req_t *req)
{
    char body[256];
    if (req->content_len >= sizeof(body)) {
        return bad(req, "too long");
    }
    int len = 0;
    while (len < (int) req->content_len) {
        int r = httpd_req_recv(req, body + len, req->content_len - len);
        if (r <= 0) {
            return ESP_FAIL;
        }
        len += r;
    }
    body[len] = '\0';
    cJSON *o = cJSON_Parse(body);
    if (!cJSON_IsObject(o)) {
        cJSON_Delete(o);
        return bad(req, "a JSON object");
    }
    char err[BITBANG_SETTINGS_ERR_MAX];
    esp_err_t e = scope_from(o, err, sizeof err);
    cJSON_Delete(o);
    if (e != ESP_OK) {
        return bad(req, err);
    }
    return httpd_resp_sendstr(req, "{}");
}

static esp_err_t bad(httpd_req_t *req, const char *why)
{
    httpd_resp_set_status(req, "400 Bad Request");
    return httpd_resp_sendstr(req, why);
}

static esp_err_t io_post(httpd_req_t *req)
{
    if (!s_ready) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        return httpd_resp_sendstr(req, "starting");
    }
    char q[96], v[24];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK) {
        return bad(req, "gpio= is missing");
    }
    if (httpd_query_key_value(q, "gpio", v, sizeof(v)) != ESP_OK) {
        /* Only a period may be for every pin. */
        if (httpd_query_key_value(q, "period", v, sizeof(v)) != ESP_OK) {
            return bad(req, "gpio= is missing");
        }
        strcpy(v, "-1");
    }
    int gpio = atoi(v);
    esp_err_t err;
    char f[12] = "", d[8] = "";
    if (httpd_query_key_value(q, "period", f, sizeof(f)) == ESP_OK) {
        /* One period for every pin; a gpio= with it is ignored. */
        io_history_set_period((uint32_t) strtoul(f, NULL, 10));
        return io_get(req);
    }
    bool has_f = httpd_query_key_value(q, "freq", f, sizeof(f)) == ESP_OK;
    bool has_d = httpd_query_key_value(q, "duty", d, sizeof(d)) == ESP_OK;
    if (has_f || has_d) {
        /* freq= and duty= make the pin PWM, or change a PWM pin's. */
        err = io_pins_set_pwm(gpio, has_f ? (uint32_t) strtoul(f, NULL, 10) : 0,
                              has_d ? atoi(d) : -1);
        if (err == ESP_ERR_INVALID_ARG) {
            return bad(req, "freq is 10 to 40000 Hz and duty 0 to 100, on a pin "
                            "that can drive");
        }
    } else if (httpd_query_key_value(q, "mode", v, sizeof(v)) == ESP_OK) {
        int mode = io_mode_parse(v);
        if (mode < 0) {
            return bad(req, "no such mode");
        }
        err = io_pins_set_mode(gpio, (io_mode_t) mode);
    } else if (httpd_query_key_value(q, "level", v, sizeof(v)) == ESP_OK) {
        err = io_pins_write(gpio, atoi(v));
    } else {
        return bad(req, "mode=, level=, freq= or duty= is missing");
    }
    if (err == ESP_ERR_NOT_FOUND) {
        httpd_resp_set_status(req, "409 Conflict");
        return httpd_resp_sendstr(req, "PWM is full: 8 pins at once, at no more "
                                       "than 4 different frequencies");
    }
    if (err == ESP_ERR_INVALID_ARG) {
        return bad(req, "that pin isn't offered, or can't take that mode");
    }
    if (err == ESP_ERR_INVALID_STATE) {
        return bad(req, "that pin isn't an output");
    }
    if (err != ESP_OK) {
        return httpd_resp_send_500(req);
    }
    pins_changed(gpio);
    return io_get(req);
}

#define HOLD_MS 250             /* longest a history request waits */

static TaskHandle_t s_httpd_task;   /* for the stack report */

/* "4:1234,5:88,7" into have[]: a pin with its next column's number, or
 * alone for one the reader has nothing of yet (-1). A pin not named isn't
 * wanted (-2). */
static void parse_have(const char *s, int64_t have[64])
{
    for (int g = 0; g < 64; g++) {
        have[g] = -2;
    }
    while (*s) {
        char *end;
        long g = strtol(s, &end, 10);
        if (end == s) {
            return;
        }
        long long n = -1;
        if (*end == ':') {
            s = end + 1;
            n = strtoll(s, &end, 10);
            if (end == s || n < 0) {
                return;
            }
        }
        if (g >= 0 && g < 64) {
            have[g] = n;
        }
        if (*end != ',') {
            return;
        }
        s = end + 1;
    }
}

static esp_err_t history_post(httpd_req_t *req)
{
    if (!s_ready) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        return httpd_resp_sendstr(req, "starting");
    }
    s_httpd_task = xTaskGetCurrentTaskHandle();
    /* A long wait since the last request means the page fell behind: say
     * how long, to find what holds it up. */
    static int64_t s_last;
    int64_t now = esp_timer_get_time();
    if (s_last && now - s_last > 150000) {
        ESP_LOGW(TAG, "history: %lld ms since the last request",
                 (long long) ((now - s_last) / 1000));
    }
    s_last = now;
    /* Off the stack: this runs on the HTTP server's task. */
    const size_t cap = 1024;
    if (req->content_len >= cap) {
        return bad(req, "too many pins in the body");
    }
    char *body = malloc(cap);
    if (body == NULL) {
        return httpd_resp_send_500(req);
    }
    int len = 0;
    while (len < (int) req->content_len) {
        int r = httpd_req_recv(req, body + len, req->content_len - len);
        if (r <= 0) {
            free(body);
            return ESP_FAIL;
        }
        len += r;
    }
    body[len] = '\0';
    int64_t have[64];
    parse_have(body, have);
    free(body);

    char q[48], v[12];
    int w = IO_HISTORY_COLS;
    uint32_t cap_after = UINT32_MAX;        /* no c=: the page doesn't want captures */
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
        if (httpd_query_key_value(q, "w", v, sizeof(v)) == ESP_OK) {
            w = atoi(v);
        }
        if (httpd_query_key_value(q, "c", v, sizeof(v)) == ESP_OK) {
            cap_after = (uint32_t) strtoul(v, NULL, 10);
        }
    }
    uint64_t pins = 0;
    for (int g = 0; g < 64; g++) {
        if (have[g] != -2) {
            pins |= 1ULL << g;
        }
    }
    /* Held until something is new -- a column to draw, or a capture newer
     * than the page's (the device's trigger, io_history_capture), which
     * comes in the same answer, after the columns: one request open at a
     * time, answered as soon as there is something. */
    char *s = NULL, *c = NULL;
    size_t n = 0, cn = 0;
    for (int waited = 0; waited <= HOLD_MS; waited += 10) {
        s = io_history_read(have, w, &n);
        if (cap_after != UINT32_MAX) {
            c = io_history_capture(cap_after, pins, &cn);
        }
        if (s || c) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    /* Both: one body, the capture after the columns. */
    if (s && c) {
        char *both = realloc(s, n + cn + 1);
        if (both != NULL) {
            memcpy(both + n, c, cn + 1);
            s = both;
            n += cn;
        }
        free(c);
        c = NULL;
    }
    const char *one = s ? s : c ? c : "";
    esp_err_t err = httpd_resp_send(req, one, (ssize_t) (s ? n : c ? cn : 0));
    free(s);
    free(c);
    return err;
}

/* POST /io/trigger?gpio=13&edge=falling&pre=90&cols=896&from=1234: arm the device's
 * trigger (io_history_trigger) for one capture; with no gpio=, disarm it.
 * The page's normal and single modes. */
static esp_err_t trigger_post(httpd_req_t *req)
{
    if (!s_ready) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        return httpd_resp_sendstr(req, "starting");
    }
    char q[96], v[16];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK ||
        httpd_query_key_value(q, "gpio", v, sizeof(v)) != ESP_OK) {
        io_history_trigger_off();
        return httpd_resp_sendstr(req, "{}");
    }
    int gpio = atoi(v);
    io_edge_t edge = IO_EDGE_RISING;
    if (httpd_query_key_value(q, "edge", v, sizeof(v)) == ESP_OK) {
        edge = strcmp(v, "falling") == 0 ? IO_EDGE_FALLING
             : strcmp(v, "either") == 0 ? IO_EDGE_EITHER : IO_EDGE_RISING;
    }
    uint32_t pre = 0, cols = 0;
    if (httpd_query_key_value(q, "pre", v, sizeof(v)) == ESP_OK) {
        pre = (uint32_t) strtoul(v, NULL, 10);
    }
    if (httpd_query_key_value(q, "cols", v, sizeof(v)) == ESP_OK) {
        cols = (uint32_t) strtoul(v, NULL, 10);
    }
    /* from=: the newest sample the page had, so the network's delay in
     * arming misses nothing (io_history_trigger). */
    int64_t from = -1;
    if (httpd_query_key_value(q, "from", v, sizeof(v)) == ESP_OK) {
        from = strtoll(v, NULL, 10);
    }
    /* The capture number before arming: what answers it is newer. */
    uint32_t id = io_history_capture_id();
    if (io_history_trigger(gpio, edge, pre, cols, from) != ESP_OK) {
        return bad(req, "gpio is a followed pin, cols 2 to 1024, pre fewer than cols");
    }
    char reply[32];
    snprintf(reply, sizeof(reply), "{\"cap\":%u}", (unsigned) id);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, reply);
}

static httpd_handle_t page_start(void)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.max_uri_handlers = 7;
    /* BitBang's bridge runs the handlers on this task, and the history's
     * formats a reply and logs on top of its own frame: the default 4 KB
     * overflowed (a crash inside a log call, with nothing on the canary). */
    cfg.stack_size = 8192;
    httpd_handle_t server = NULL;
    ESP_ERROR_CHECK(httpd_start(&server, &cfg));
    const httpd_uri_t uris[] = {
        { .uri = "/",   .method = HTTP_GET,  .handler = root_get },
        { .uri = "/io", .method = HTTP_GET,  .handler = io_get },
        { .uri = "/io", .method = HTTP_POST, .handler = io_post },
        { .uri = "/io/history", .method = HTTP_POST, .handler = history_post },
        { .uri = "/io/scope", .method = HTTP_POST, .handler = scope_post },
        { .uri = "/io/reset", .method = HTTP_POST, .handler = reset_post },
        { .uri = "/io/trigger", .method = HTTP_POST, .handler = trigger_post },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        ESP_ERROR_CHECK(httpd_register_uri_handler(server, &uris[i]));
    }
    return server;
}

/* -- the settings -- */

static char s_reserved[96];

static const char *reserved_get(void) { return s_reserved; }

static esp_err_t reserved_set(const char *v, char *err, size_t errlen)
{
    uint64_t mask;
    if (strlen(v) >= sizeof(s_reserved) ||
        io_pins_parse_list(v, &mask) != ESP_OK) {
        snprintf(err, errlen, "a list of GPIO numbers, like 2,4,12-15");
        return ESP_ERR_INVALID_ARG;
    }
    strcpy(s_reserved, v);
    return ESP_OK;
}

/* GPIO 0 unless set: the BOOT pin, which every ESP32 and ESP32-S3 board
 * has and few wire to anything but the button. Driving it after boot can't
 * change how the chip boots: a reset lets it go before it is read. */
#define SCOPE_CLOCK_DEFAULT 0
static long s_scope_clock = SCOPE_CLOCK_DEFAULT;
static long sclock_get(void) { return s_scope_clock; }
static esp_err_t sclock_set(long v, char *err, size_t errlen)
{
    s_scope_clock = v;
    return ESP_OK;
}

/* The Device tab's Restart, for the settings that take effect at one (the
 * board's wired pins, the scope's clock): answered first, then a moment for
 * the answer to go, with every setting written out. */
static void restart_now(void *arg)
{
    bitbang_settings_flush();
    esp_restart();
}

static esp_err_t restart_run(char *err, size_t errlen)
{
    static esp_timer_handle_t t;
    if (t == NULL) {
        esp_timer_create_args_t a = { .callback = restart_now, .name = "io_restart" };
        if (esp_timer_create(&a, &t) != ESP_OK) {
            snprintf(err, errlen, "no timer for it");
            return ESP_FAIL;
        }
    }
    ESP_LOGW(TAG, "restarting, as asked on the Device tab");
    esp_timer_start_once(t, 500 * 1000);
    return ESP_OK;
}

static bool restore_get(void) { return s_restore; }

static esp_err_t restore_set(bool v, char *err, size_t errlen)
{
    s_restore = v;
    return ESP_OK;
}

/* The scope's settings, which the page sets (POST /io/scope) and is given
 * back (GET /io). Each short and typed: the settings module keeps a value of
 * at most 31 characters. */
static const char *const TRIG_MODES[] = { "off", "auto", "normal", "single", NULL };
static const char *const TRIG_EDGES[] = { "rising", "falling", "either", NULL };
static char s_channels[32];         /* "4,5,13", in the scope's order */
static char s_tdiv[16] = "0.5";      /* seconds a division, as the page writes it */
static const char *s_trig_mode = "auto";
static const char *s_trig_edge = "rising";
static long s_trig_src = -1;
static long s_trig_pos = 10;

/* The channels to the history, which samples them by hardware at the fast
 * timebases. */
static void channels_apply(void)
{
    int g[IO_CAPTURE_PINS + 1], n = 0;
    for (const char *p = s_channels; *p && n < IO_CAPTURE_PINS + 1;) {
        g[n++] = atoi(p);
        p += strcspn(p, ",");
        p += *p == ',';
    }
    io_history_set_channels(g, n);
}

static const char *channels_get(void) { return s_channels; }
static esp_err_t channels_set(const char *v, char *err, size_t errlen)
{
    if (strlen(v) >= sizeof(s_channels) || strspn(v, "0123456789,") != strlen(v)) {
        snprintf(err, errlen, "GPIO numbers with commas, like 4,5,13");
        return ESP_ERR_INVALID_ARG;
    }
    strcpy(s_channels, v);
    if (s_ready) {
        channels_apply();
    }
    return ESP_OK;
}
/* Seconds as text: 18000 (5 h) is more than a long's microseconds hold.
 * From the page's fastest, 20 us, whether or not this device can sample
 * that fast: the page offers only what it can, and a refused value here
 * would turn every browser back to the one kept. */
#define TDIV_MIN_S 0.00002
#define TDIV_MAX_S 18000.0
static const char *tdiv_get(void) { return s_tdiv; }
static esp_err_t tdiv_set(const char *v, char *err, size_t errlen)
{
    char *end;
    double s = strtod(v, &end);
    if (end == v || *end != '\0' || strlen(v) >= sizeof(s_tdiv) ||
        !(s >= TDIV_MIN_S && s <= TDIV_MAX_S)) {
        snprintf(err, errlen, "seconds a division, 0.00002 to 18000");
        return ESP_ERR_INVALID_ARG;
    }
    strcpy(s_tdiv, v);
    return ESP_OK;
}
static long tsrc_get(void) { return s_trig_src; }
static esp_err_t tsrc_set(long v, char *err, size_t errlen) { s_trig_src = v; return ESP_OK; }
static long tpos_get(void) { return s_trig_pos; }
static esp_err_t tpos_set(long v, char *err, size_t errlen) { s_trig_pos = v; return ESP_OK; }

/* An ENUM's setter is given one of its choices; keep that choice's own
 * string, which outlives the call. */
static const char *choice(const char *const *list, const char *v)
{
    for (; *list; list++) {
        if (strcmp(*list, v) == 0) {
            return *list;
        }
    }
    return NULL;
}
static const char *tmode_get(void) { return s_trig_mode; }
static esp_err_t tmode_set(const char *v, char *err, size_t errlen)
{
    const char *c = choice(TRIG_MODES, v);
    if (c == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    s_trig_mode = c;
    return ESP_OK;
}
static const char *tedge_get(void) { return s_trig_edge; }
static esp_err_t tedge_set(const char *v, char *err, size_t errlen)
{
    const char *c = choice(TRIG_EDGES, v);
    if (c == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    s_trig_edge = c;
    return ESP_OK;
}

/* How each pin was last set from the page, one setting a pin ("p4":
 * "pwm:1000:50"), for `restore` to put back. The settings module's getters
 * and setters take no argument, so each pin has its own pair, written by
 * PIN_FNS. Declared for GPIO 0 to 48, the most either chip has; a pin this
 * chip lacks is never offered, so never written. */
#define PIN_KEYS 49
static char s_pin_text[PIN_KEYS][IO_PIN_TEXT_MAX];

static esp_err_t pin_text_set(int g, const char *v, char *err, size_t errlen)
{
    if (strlen(v) >= IO_PIN_TEXT_MAX) {
        snprintf(err, errlen, "too long");
        return ESP_ERR_INVALID_ARG;
    }
    strcpy(s_pin_text[g], v);
    return ESP_OK;
}

#define PIN_FNS(n) \
    static const char *pin##n##_get(void) { return s_pin_text[n]; } \
    static esp_err_t pin##n##_set(const char *v, char *e, size_t el) \
    { return pin_text_set(n, v, e, el); }
#define PIN_ROW(n) \
    { .key = "p" #n, .type = BITBANG_SETTING_STR, .group = "I/O", \
      .name = "GPIO " #n " as last set", .defval = "", .maxlen = IO_PIN_TEXT_MAX - 1, \
      .get_str = pin##n##_get, .set_str = pin##n##_set, .refine = hidden },
#define EACH_PIN(X) \
    X(0) X(1) X(2) X(3) X(4) X(5) X(6) X(7) X(8) X(9) X(10) X(11) X(12) \
    X(13) X(14) X(15) X(16) X(17) X(18) X(19) X(20) X(21) X(22) X(23) X(24) \
    X(25) X(26) X(27) X(28) X(29) X(30) X(31) X(32) X(33) X(34) X(35) X(36) \
    X(37) X(38) X(39) X(40) X(41) X(42) X(43) X(44) X(45) X(46) X(47) X(48)
EACH_PIN(PIN_FNS)

/* The scope's and the pins' settings are the I/O page's to write, not the
 * settings page's to show: kept, exported and reset like any setting, but
 * not drawn. */
static void hidden(bitbang_setting_view_t *v)
{
    v->visible = false;
}

#define SCOPE_ROW(k, t, ...) \
    { .key = k, .type = t, .group = "I/O", .refine = hidden, __VA_ARGS__ },

static const bitbang_setting_t SETTINGS[] = {
    {
        .key = "restart", .type = BITBANG_SETTING_ACTION, .group = "Device",
        .name = "Restart",
        .confirm = "Restart the device now?",
        .hint = "Applies the settings that require a restart: the wired pins "
                "and the scope's clock pin, on the I/O tab",
        .run = restart_run,
    },
    {
        .key = "reserved", .type = BITBANG_SETTING_STR, .group = "I/O",
        .name = "Board's wired pins",
        .hint = "A list of GPIOs the board has wired to something, such as a "
                "camera or an SD card (e.g. 2,4,12-15). They can be watched as "
                "inputs, but never driven. The web installer fills this in for "
                "the board you picked",
        .defval = "", .config = true, .reboot = true,
        .get_str = reserved_get, .set_str = reserved_set,
    },
    {
        /* The pin is driven, at the sample rate, while a fast timebase is
         * shown: BOOT's by default (SCOPE_CLOCK_DEFAULT). */
        .key = "scope_clock", .type = BITBANG_SETTING_INT, .group = "I/O",
        .name = "Scope's clock pin",
        .hint = "Choose a GPIO for the scope's clock. This is required for "
                "precise timing, and for timebases faster than 0.5 ms/div "
                "(down to 20 us/div). The pin carries a square wave, so it "
                "should have nothing wired to it but a button: GPIO 0, the "
                "BOOT button, unless the board uses it. -1 for none: the scope "
                "is then sampled by a timer interrupt, which Wi-Fi can delay, "
                "so edges can jitter",
        .min = -1, .max = 48, .defval = "0", .config = true, .reboot = true,
        .get_int = sclock_get, .set_int = sclock_set,
    },
    {
        /* On, as asked for; it can be turned off here. An output that was
         * high comes back high after a restart, whatever is wired to it. */
        .key = "restore", .type = BITBANG_SETTING_BOOL, .group = "I/O",
        .name = "Restore pins at startup",
        .hint = "On: the modes, outputs and PWM set on the I/O page come back "
                "after a restart -- so an output that was high comes back high "
                "by itself. Off: every pin starts as reset leaves it, driven "
                "by nothing",
        .defval = "true",
        .get_bool = restore_get, .set_bool = restore_set,
    },
    SCOPE_ROW("channels", BITBANG_SETTING_STR, .name = "Scope channels",
              .defval = "", .maxlen = sizeof(s_channels) - 1,
              .get_str = channels_get, .set_str = channels_set)
    SCOPE_ROW("tdiv", BITBANG_SETTING_STR, .name = "Scope time per division",
              .unit = "s", .defval = "0.5", .maxlen = sizeof(s_tdiv) - 1,
              .get_str = tdiv_get, .set_str = tdiv_set)
    SCOPE_ROW("trig_mode", BITBANG_SETTING_ENUM, .name = "Trigger mode",
              .choices = TRIG_MODES, .defval = "auto",
              .get_str = tmode_get, .set_str = tmode_set)
    SCOPE_ROW("trig_src", BITBANG_SETTING_INT, .name = "Trigger channel",
              .min = -1, .max = 63, .defval = "-1",
              .get_int = tsrc_get, .set_int = tsrc_set)
    SCOPE_ROW("trig_edge", BITBANG_SETTING_ENUM, .name = "Trigger edge",
              .choices = TRIG_EDGES, .defval = "rising",
              .get_str = tedge_get, .set_str = tedge_set)
    SCOPE_ROW("trig_pos", BITBANG_SETTING_INT, .name = "Trigger delay",
              .unit = "%", .min = 0, .max = 100, .defval = "10",
              .get_int = tpos_get, .set_int = tpos_set)
    EACH_PIN(PIN_ROW)
};

/* The scope's settings, by the names the page uses for them. */
static const char *const SCOPE_KEYS[] = {
    "channels", "tdiv", "trig_mode", "trig_src", "trig_edge", "trig_pos",
};

static cJSON *scope_json(void)
{
    cJSON *o = cJSON_CreateObject();
    for (size_t i = 0; i < sizeof SCOPE_KEYS / sizeof SCOPE_KEYS[0]; i++) {
        cJSON *v = bitbang_settings_get(SCOPE_KEYS[i]);
        if (v != NULL) {
            cJSON_AddItemToObject(o, SCOPE_KEYS[i], v);
        }
    }
    return o;
}

/* Each one present, through the settings module: checked against its
 * declaration, and saved a moment after the last change. */
static esp_err_t scope_from(const cJSON *o, char *err, size_t errlen)
{
    for (size_t i = 0; i < sizeof SCOPE_KEYS / sizeof SCOPE_KEYS[0]; i++) {
        const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, SCOPE_KEYS[i]);
        if (v == NULL) {
            continue;
        }
        esp_err_t e = bitbang_settings_set(SCOPE_KEYS[i], v, err, errlen);
        if (e != ESP_OK) {
            return e;
        }
    }
    return ESP_OK;
}

/* After a pin is changed from the page: kept as its setting, so a restart
 * can put it back. The settings module saves a moment after the last
 * change, so a slider dragged across is one write to flash. */
static void pins_changed(int gpio)
{
    if (gpio < 0 || gpio >= PIN_KEYS) {
        return;
    }
    char now[IO_PIN_TEXT_MAX];
    io_pins_describe(gpio, now, sizeof now);
    if (strcmp(now, s_pin_text[gpio]) == 0) {
        return;
    }
    char key[8], err[BITBANG_SETTINGS_ERR_MAX];
    snprintf(key, sizeof key, "p%d", gpio);
    cJSON *v = cJSON_CreateString(now);
    if (bitbang_settings_set(key, v, err, sizeof err) != ESP_OK) {
        ESP_LOGW(TAG, "GPIO %d not kept: %s", gpio, err);
    }
    cJSON_Delete(v);
}

/* At startup, with `restore` on: every pin as it was last set. */
static void pins_restore(void)
{
    int n = 0;
    for (int g = 0; g < PIN_KEYS; g++) {
        if (s_pin_text[g][0] == '\0') {
            continue;
        }
        esp_err_t err = io_pins_restore(g, s_pin_text[g]);
        if (err == ESP_OK) {
            n++;
        } else {
            ESP_LOGW(TAG, "GPIO %d not restored (%s): %s", g, s_pin_text[g],
                     esp_err_to_name(err));
        }
    }
    ESP_LOGI(TAG, "%d pins restored", n);
}

/* -- startup -- */

static void heap_report(void)
{
    ESP_LOGI(TAG, "heap: internal %u/%u free (low %u) | psram %u/%u free (low %u)",
             (unsigned) heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned) heap_caps_get_total_size(MALLOC_CAP_INTERNAL),
             (unsigned) heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
             (unsigned) heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned) heap_caps_get_total_size(MALLOC_CAP_SPIRAM),
             (unsigned) heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM));
    if (s_httpd_task != NULL) {
        ESP_LOGI(TAG, "httpd stack: %u of 8192 bytes free at worst",
                 (unsigned) uxTaskGetStackHighWaterMark(s_httpd_task));
    }
    if (s_ready) {
        io_history_stats_t st;
        io_history_stats(&st);
        float mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ;
        if (st.hardware) {
            ESP_LOGI(TAG, "sampling: by hardware, tick %u us, %u ticks, %u by the clock "
                     "(%+d); %u buffers, %u laps",
                     (unsigned) st.tick_us, (unsigned) st.ticks, (unsigned) st.expected,
                     (int) st.ticks - (int) st.expected, (unsigned) st.buffers,
                     (unsigned) st.laps);
            return;
        }
        ESP_LOGI(TAG, "sampling: tick %u us, %u ticks; work %.2f us average, %.2f at "
                 "most; waiting for the lock %.2f us average, %.2f at most; "
                 "%u slots filled for late ticks, longest gap %.1f us",
                 (unsigned) st.tick_us, (unsigned) st.ticks, st.work_avg / mhz,
                 st.work_max / mhz, st.wait_avg / mhz, st.wait_max / mhz,
                 (unsigned) st.late, st.gap_max / mhz);
    }
}

void app_main(void)
{
    /* This program keeps only BitBang's own data in NVS -- its identity and
     * settings -- so it may erase a partition it can't read. */
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    }

    const esp_app_desc_t *desc = esp_app_get_description();
    ESP_LOGI(TAG, "BitBang I/O %s", desc->version);

    bitbang_config_t cfg = BITBANG_CONFIG_DEFAULT();
    /* No LED switch: every pin is the page's, the LED's among them. */
    cfg.led = false;
    ESP_ERROR_CHECK(bitbang_init(&cfg));             /* returns with an address */

    httpd_handle_t page = page_start();
    ESP_ERROR_CHECK(bitbang_settings_register(SETTINGS,
                                              sizeof SETTINGS / sizeof SETTINGS[0],
                                              BITBANG_SETTINGS_INIT_AS_FOUND));
    ESP_ERROR_CHECK(bitbang_start(page));

    /* The scope asks for history 10 to 20 times a second, and BitBang's
     * bridge logs about six lines for every request: measured at 92 lines,
     * 9.4 KB, a second -- 82% of the console's 115200 baud, where a task
     * that logs waits its turn for the port. Their warnings still show. */
    static const char *const CHATTY[] = {
        "bitbang_signaling_if", "bb_direct", "bitbang_httpd",
    };
    for (size_t i = 0; i < sizeof CHATTY / sizeof CHATTY[0]; i++) {
        bitbang_settings_log_pin(CHATTY[i], ESP_LOG_WARN);
    }

    /* The page answers 503 until this has run. */
    io_pins_config_t io = { 0 };
    if (io_pins_parse_list(s_reserved, &io.board_reserved) != ESP_OK) {
        ESP_LOGW(TAG, "reserved \"%s\" isn't a pin list; ignored", s_reserved);
    }
    io.scope_clock = (int) s_scope_clock;
    ESP_ERROR_CHECK(io_pins_init(&io));
    ESP_ERROR_CHECK(io_history_init(io_pins_offered(), io_pins_scope_clock()));
    if (s_restore) {
        pins_restore();
    }
    s_ready = true;
    channels_apply();

    while (1) {
        heap_report();
        vTaskDelay(pdMS_TO_TICKS(30000));
    }
}
