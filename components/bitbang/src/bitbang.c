/*
 * See bitbang.h. This file is almost entirely ordering: very little happens
 * here that did not happen in an example's app_main before, but the order it
 * happens in was previously a set of comments that every sketch had to get
 * right on its own.
 */
#include <string.h>

#include "bitbang.h"

#include "bitbang_console.h"
#include "bitbang_httpd.h"
#include "bitbang_identity.h"
#include "bitbang_ota.h"
#include "bitbang_protocol.h"
#include "bitbang_settings.h"
#include "bitbang_signaling.h"
#include "bitbang_stream.h"
#include "bitbang_verify.h"
#include "cJSON.h"

#include "app_webrtc.h"
#include "kvs_peer_connection.h"
#if CONFIG_BITBANG_KVS_DEBUG_LOG
#include "com/amazonaws/kinesis/video/utils/Include.h"   /* LOG_LEVEL_DEBUG */
#endif

#include <stdio.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_app_desc.h"
#include "nvs_flash.h"
#include "bootloader_random.h"
#include "qrcode.h"

#include "bb_serial.h"
#include "bb_wifi.h"

void bb_memory_report_start(void);   /* bb_memory.c */
void bb_memory_trace_start(void);    /* bb_memory.c, with heap tracing on */

/* Each component's browser files, generated from its web/ by web_embed.py.
 * Declared here rather than in the components' headers: nothing but
 * bitbang_start should call them. */
BITBANG_WEB(bitbang)
BITBANG_WEB(bitbang_settings)
BITBANG_WEB(bitbang_console)
BITBANG_WEB(bitbang_ota)
BITBANG_WEB(bitbang_stream)

esp_err_t bitbang_send_web(struct httpd_req *req, bitbang_web_fn find,
                           const char *name)
{
    const uint8_t *data;
    size_t len;
    const char *type;
    bool gzipped;
    if (find == NULL || name == NULL ||
        !find(name, strlen(name), &data, &len, &type, &gzipped)) {
        httpd_resp_send_404(req);
        return ESP_ERR_NOT_FOUND;
    }
    httpd_resp_set_type(req, type);
    if (gzipped) {
        httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    }
    return httpd_resp_send(req, (const char *) data, (ssize_t) len);
}

esp_err_t bitbang_send_json(struct httpd_req *req, struct cJSON *o)
{
    char *s = o ? cJSON_PrintUnformatted(o) : NULL;
    cJSON_Delete(o);
    if (s == NULL) {
        return httpd_resp_send_500(req);
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_sendstr(req, s);
    cJSON_free(s);
    return err;
}

esp_err_t bitbang_nvs_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        err = nvs_flash_erase();
        if (err == ESP_OK) {
            err = nvs_flash_init();
        }
    }
    return err;
}

const char *bitbang_build_id(void)
{
    static char id[17];
    if (id[0] == '\0') {
        const esp_app_desc_t *desc = esp_app_get_description();
        for (int i = 0; i < 8; i++) {
            snprintf(id + i * 2, 3, "%02x", desc->app_elf_sha256[i]);
        }
    }
    return id;
}

void bitbang_log_heap(const char *tag)
{
    /* Internal RAM is several regions, and its "minimum free" adds up each
     * region's own worst moment, which can be far below anything the device
     * went through. The largest free block is the figure that decides whether
     * an internal allocation fails. */
    ESP_LOGI(tag, "heap: internal %u/%u free (largest block %u) | psram %u/%u free (low %u)",
             (unsigned) heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned) heap_caps_get_total_size(MALLOC_CAP_INTERNAL),
             (unsigned) heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned) heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned) heap_caps_get_total_size(MALLOC_CAP_SPIRAM),
             (unsigned) heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM));
}

static const char *TAG = "bitbang";

/* A Kconfig bool that is off is undefined, not 0, so it cannot appear in an
 * if (). */
#if CONFIG_BITBANG_HTTPD_LOOPBACK
#define FORCE_LOOPBACK true
#else
#define FORCE_LOOPBACK false
#endif

static bitbang_config_t  s_cfg;
static bool              s_inited;

/* bitbang_qr's, for the length of one call: the encoder's display function
 * takes no context argument, so this is where it finds the result's home. */
static SemaphoreHandle_t s_qr_lock;
static uint8_t          *s_qr_out;
static int               s_qr_n;

/* The owned network path -- the stored network, Apply, provisioning -- is
 * bb_wifi.c. */

/* -- init -- */

esp_err_t bitbang_init(const bitbang_config_t *cfg)
{
    if (s_inited) {
        return ESP_ERR_INVALID_STATE;
    }
#if CONFIG_BITBANG_MEMORY_REPORT && CONFIG_HEAP_TRACING_STANDALONE
    /* First, so the trace sees everything BitBang and the app allocate. */
    bb_memory_trace_start();
#endif
    s_cfg = cfg ? *cfg : BITBANG_CONFIG_DEFAULT();
    if (s_qr_lock == NULL) {
        s_qr_lock = xSemaphoreCreateMutex();
    }
    /* The defaults BITBANG_CONFIG_DEFAULT leaves to here, for a config of
     * the app's own with these unset too. */
    if (s_cfg.bridge_host == NULL) s_cfg.bridge_host = "127.0.0.1";
    if (s_cfg.bridge_port == 0)    s_cfg.bridge_port = 80;
    if (s_cfg.connect_timeout_ms == 0) s_cfg.connect_timeout_ms = 10000;

    /* First, so the 10 minutes an update gets to register start before
     * anything that could hang (bitbang_ota.h, *probation and acceptance*). */
    if (!s_cfg.own_acceptance) {
        bitbang_ota_watch_probation();
    }

    /* Unconditional and owned by nobody: this prepares the partition
     * process-wide and returns ESP_OK when that is already done. What is
     * deliberately absent is the NO_FREE_PAGES erase-and-retry -- it wipes
     * user data, and a library has no business deciding that quietly. Say so
     * and fail instead. */
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGE(TAG, "nvs needs erasing: call nvs_flash_erase() and try again."
                      " Not doing it here, because it would take your data with it.");
        return err;
    }
    if (err != ESP_OK) {
        return err;
    }

    /* Before anything reads the uid. On a blank device this generates a
     * keypair, which is slow enough to be worth the line it logs.
     *
     * The key is only as good as the RNG, and mbedtls's entropy here is
     * esp_fill_random() and nothing else (mbedtls/port/esp_hardware.c).
     * ESP-IDF calls that pseudo-random once the app is running, until the
     * radio starts or the SAR ADC noise source is re-enabled (random.rst).
     * On the owned path the radio is not up yet, so the noise source is
     * turned on for the duration, and off again before bb_wifi_up: it shares
     * the ADC with Wi-Fi. With an app's own netif the radio is normally
     * already running, which is entropy enough, and enabling the source
     * then would fight it. */
    bool noise = (s_cfg.netif == NULL);
    if (noise) {
        bootloader_random_enable();
    }
    err = bitbang_identity_init();
    if (noise) {
        bootloader_random_disable();
    }
    if (err != ESP_OK) {
        return err;
    }

    if (s_cfg.netif == NULL) {
        /* Checked here rather than when the access point opens, which may be
         * five minutes from now or never: a password WPA2 won't take should
         * fail where it was written. */
        if (s_cfg.ap_password != NULL && s_cfg.ap_password[0] != '\0') {
            size_t n = strlen(s_cfg.ap_password);
            if (n < 8 || n > 63) {
                ESP_LOGE(TAG, "ap_password must be 8 to 63 characters, or NULL "
                              "for an open access point");
                return ESP_ERR_INVALID_ARG;
            }
        }
        /* Before Wi-Fi, which on a device with nothing stored waits in
         * provisioning until something gives it a network -- and the serial
         * port is one of the ways in. */
        bb_serial_start();
        err = bb_wifi_up(&s_cfg);
        if (err != ESP_OK) {
            return err;
        }
    } else {
        ESP_LOGI(TAG, "using the network already up; scan policy is yours");
    }

    s_inited = true;
    ESP_LOGI(TAG, "uid %s -> %s", bitbang_uid(), CONFIG_BITBANG_SERVER);
    return ESP_OK;
}

/* -- the URL, for whoever is at the serial port -- */

/* Drawn for a dark terminal: a light module is a printed block and a dark one
 * is the background, so the code reads the right way round where the
 * background is dark. Two modules a character, top and bottom, which keeps it
 * square in a terminal's tall cells. The quiet zone is light too, and two
 * modules wide rather than the standard four: phones manage, and it is four
 * fewer lines. */
#define QR_BORDER 2

/* Dark at (x, y), with everything outside the symbol light. */
static bool qr_at(const uint8_t *qr, int n, int x, int y)
{
    return x >= 0 && y >= 0 && x < n && y < n && qr[y * n + x];
}

/* A line at a time, to the serial port only (bitbang_console_serial_only):
 * this draws the owner link, which never goes into the console's log. */
static void print_qr_dark(const uint8_t *qr, int n)
{
    static const char *const HALF[4] = {
        " ",            /* neither half light */
        "\u2580",      /* top light: upper half block */
        "\u2584",      /* bottom light: lower half block */
        "\u2588",      /* both light: full block */
    };
    const int lo = -QR_BORDER, hi = n + QR_BORDER;     /* hi is exclusive */
    /* Three bytes a module at most, and a newline. Version 10 is 57 modules,
     * so this is under 200 bytes. */
    char line[3 * (57 + 2 * QR_BORDER) + 2];
    if (hi - lo > 57 + 2 * QR_BORDER) {
        return;
    }

    for (int y = lo; y < hi; y += 2) {
        size_t len = 0;
        for (int x = lo; x < hi; x++) {
            /* Outside the symbol is the light quiet zone; past the bottom
             * edge is the terminal's own background. */
            bool top = !qr_at(qr, n, x, y);
            bool bot = (y + 1 < hi) && !qr_at(qr, n, x, y + 1);
            const char *h = HALF[(top ? 1 : 0) | (bot ? 2 : 0)];
            size_t hl = strlen(h);
            memcpy(line + len, h, hl);
            len += hl;
        }
        line[len++] = '\n';
        bitbang_console_serial_only(line, len);
    }
}

static size_t url_with(const char *code, char *buf, size_t cap)
{
    const char *uid = bitbang_identity_uid();
    if (uid == NULL || code == NULL) {
        if (cap > 0) {
            buf[0] = '\0';
        }
        return 0;
    }
    int n = snprintf(buf, cap, "https://%s/%s#%s", CONFIG_BITBANG_SERVER, uid, code);
    return n < 0 ? 0 : (size_t) n;
}

size_t bitbang_url(char *buf, size_t cap)
{
    return url_with(bitbang_identity_share_code(), buf, cap);
}

size_t bitbang_owner_url(char *buf, size_t cap)
{
    return url_with(bitbang_identity_owner_code(), buf, cap);
}

/* The encoder hands its result to a display function, then frees it; this
 * unpacks it, eight modules a byte into one, into a new array. */
static void qr_copy_out(esp_qrcode_handle_t code)
{
    int n = esp_qrcode_get_size(code);
    uint8_t *m = heap_caps_malloc((size_t) n * (size_t) n,
                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (m == NULL) {
        m = malloc((size_t) n * (size_t) n);
    }
    if (m == NULL) {
        return;
    }
    for (int y = 0; y < n; y++) {
        for (int x = 0; x < n; x++) {
            m[y * n + x] = esp_qrcode_get_module(code, x, y) ? 1 : 0;
        }
    }
    s_qr_out = m;
    s_qr_n = n;
}

static uint8_t *qr_of(const char *url, int *size)
{
    uint8_t *qr = NULL;
    int n = 0;

    if (s_qr_lock != NULL && url[0] != '\0') {
        /* The component logs the text it encodes and the largest version it
         * was allowed, at INFO: the URL a second time, and a "Version 10"
         * that is not the version drawn. Pinned rather than set, so a log
         * level chosen on the settings page leaves it quiet. */
        bitbang_settings_log_pin("QRCODE", ESP_LOG_WARN);

        xSemaphoreTake(s_qr_lock, portMAX_DELAY);
        s_qr_out = NULL;
        s_qr_n = 0;
        esp_qrcode_config_t qc = ESP_QRCODE_CONFIG_DEFAULT();   /* version <= 10, ECC low */
        qc.display_func = qr_copy_out;
        if (esp_qrcode_generate(&qc, url) == ESP_OK) {
            qr = s_qr_out;
            n = s_qr_n;
        }
        s_qr_out = NULL;
        xSemaphoreGive(s_qr_lock);

        if (qr == NULL) {
            ESP_LOGW(TAG, "could not encode the URL as a QR code");
            n = 0;
        }
    }
    if (size != NULL) {
        *size = n;
    }
    return qr;
}

uint8_t *bitbang_qr(int *size)
{
    char url[160];
    bitbang_url(url, sizeof(url));
    return qr_of(url, size);
}

uint8_t *bitbang_qr_encode(const char *text, int *size)
{
    if (text == NULL) {
        if (size != NULL) {
            *size = 0;
        }
        return NULL;
    }
    return qr_of(text, size);
}

/* One line of the box: "|  text<pad>  |". */
static void box_line(const char *text, int w)
{
    char line[224];
    int n = snprintf(line, sizeof(line), "|  %-*s  |\n", w, text);
    if (n > 0) {
        bitbang_console_serial_only(line, (size_t) n < sizeof(line) ? (size_t) n
                                                                    : sizeof(line) - 1);
    }
}

static void box_rule(int w)
{
    char line[224];
    int n = 0;
    line[n++] = '+';
    for (int i = 0; i < w + 4 && n < (int) sizeof(line) - 3; i++) {
        line[n++] = '-';
    }
    line[n++] = '+';
    line[n++] = '\n';
    bitbang_console_serial_only(line, (size_t) n);
}

/* Both links, labeled, so nobody has to wonder which to keep and which to
 * hand out. */
static void print_box(const char *owner, const char *share)
{
    char o[208], s[208];       /* a 160-byte URL and its label */
    snprintf(o, sizeof(o), "Owner link (yours, can change anything):  %s", owner);
    /* An empty share link is one that's off, or not in this build. */
    snprintf(s, sizeof(s), "Share link (no admin, hand this out):     %s",
             share[0] ? share : "off");
    int w = (int) strlen(o);
    if ((int) strlen(s) > w) {
        w = (int) strlen(s);
    }

    bitbang_console_serial_only("\n", 1);
    box_rule(w);
    box_line(o, w);
    box_line(s, w);
    box_rule(w);
}

/* At each registration: both links in a box (print_url), and the owner link
 * as a QR code the first time after a boot (print_qr). Every example used to
 * print its own copy, each a little different, as one log line among the
 * boot's. Not ESP_LOG: the log level does not hide it, and a log prefix on
 * every line would break the code apart.
 *
 * To the serial port only, never into the console's log: a session that may
 * read the console must not find the owner link there (device-access.md,
 * *Printing the URLs*). At every registration rather than once, because the
 * serial port is privileged anyway -- whoever is on it can reflash the board
 * -- and an owner who missed the first boot has no other way back. */
static void on_registered(void)
{
    static bool qr_printed;
    char owner[160], share[160];
    bitbang_owner_url(owner, sizeof(owner));
    bitbang_url(share, sizeof(share));

    /* Registering proves what an update could have broken still works, so
     * an image on probation is accepted here. Only the first time does
     * anything; later registrations are reconnects. */
    if (!s_cfg.own_acceptance) {
        bitbang_ota_accept();
    }

    /* The installer, if it is the one that just gave this device its network,
     * is waiting on the serial port for the owner link. */
    bb_serial_registered(true);

    if (s_cfg.print_url) {
        print_box(owner, share);
    }
    bool qr_now = s_cfg.print_qr && !qr_printed;
    if (qr_now) {
        int n;
        uint8_t *qr = qr_of(owner, &n);
        if (qr != NULL) {
            static const char HEAD[] = "Owner link, to scan:\n";
            bitbang_console_serial_only(HEAD, sizeof(HEAD) - 1);
            print_qr_dark(qr, n);
            free(qr);
            qr_printed = true;
        }
    }
    if (s_cfg.print_url || qr_now) {
        bitbang_console_serial_only("\n", 1);
    }
}

/* Ahead of the application's own state callback, which still gets every
 * change. The library needs to see registration whether or not the app asked
 * to, so this is always the observer and the app's is called from it.
 *
 * The app sees bitbang_state_t, never the signaling layer's enum: that one is
 * internal, and a sketch written against it would hold its names in place. */
static void observe_state(bitbang_protocol_state_t state, void *user)
{
    (void) user;
    bitbang_state_t pub;
    switch (state) {
    case BITBANG_PROTO_CONNECTING: pub = BITBANG_STATE_CONNECTING;   break;
    case BITBANG_PROTO_CONNECTED:  pub = BITBANG_STATE_CONNECTED;    break;
    default:                       pub = BITBANG_STATE_DISCONNECTED; break;
    }
    static bool registered_once;
    if (pub == BITBANG_STATE_CONNECTED) {
        registered_once = true;
        on_registered();
    } else {
        /* So the serial `hello` stops offering a link nobody can reach. */
        bb_serial_registered(false);
    }
    /* A lease whose DNS server never answers -- seen after a cold power-on,
     * with a reset fixing it -- otherwise strands the device for good, and a
     * new lease is what the reset gave it. Each failed lookup is about 15 s of
     * lwIP's own retries, which no Kconfig option shortens.
     *
     * A cold boot is where the bad lease shows up, and a device that has
     * not registered yet has nothing to lose by rejoining, so there the first
     * failure rejoins, once. Otherwise it takes three failures in a row
     * (about 45 s), so a flaky resolver is not answered by dropping Wi-Fi
     * each time. A new lease starts the count again (bb_wifi.c). */
    static bool fast_rejoined;
    int dns = bitbang_protocol_dns_failures();
    bool fast = !registered_once && !fast_rejoined && dns == 1;
    if (pub == BITBANG_STATE_DISCONNECTED && dns > 0 && (fast || dns % 3 == 0)) {
        fast_rejoined |= fast;
        char why[64];
        snprintf(why, sizeof(why), "%d lookups of the server failed", dns);
        bb_wifi_renew(why);
    }
    if (s_cfg.on_state != NULL) {
        s_cfg.on_state(pub, s_cfg.observer_user);
    }
}

/* -- streams' events -- */

/* {"type":"stream","name":"cam/audio","on":false} on the control channel:
 * subscribe or unsubscribe one stream by name. Arrives on stream 0, not on the
 * stream's own channel, because a stream channel may be unreliable and a lost
 * subscribe would leave a viewer silently blank. A name this device does not
 * have is accepted quietly: that is a page written for a device with more
 * streams, not an error. Any other type falls through (-1). */
static int on_stream_control(const char *peer_id, void *dc, const char *type,
                             const void *msg, void *user)
{
    (void) dc;
    (void) user;
    if (strcmp(type, "stream") != 0) {
        return -1;
    }
    const cJSON *name = cJSON_GetObjectItem((const cJSON *) msg, "name");
    if (!cJSON_IsString(name)) {
        return 0;
    }
    const cJSON *on = cJSON_GetObjectItem((const cJSON *) msg, "on");
    bitbang_stream_on_control(peer_id, cJSON_GetStringValue(name),
                              !cJSON_IsFalse(on));   /* absent means subscribe */
    return 0;
}

/* The PIN, as a row on the Device tab. Only an owner sees it or changes it
 * (BB_ACCESS_CODES, like the share link: both decide who gets in). Saved like
 * any setting, so it outlives a restart; its default is the one it started
 * with, Kconfig's, so Restore defaults goes back to that. An app that fixed
 * the PIN in code (cfg.pin) gets the row readonly: the app's word wins, and a
 * value saved from the page would otherwise quietly replace it at boot.
 *
 * NVS keeps the PIN as text, which is no worse than Kconfig, where it is in
 * the image; the signaling layer keeps only its hash. A saved value is at
 * most 31 characters (NVS), so that is the limit here too. */
static char s_pin[32];

static const char *pin_get(void)
{
    return s_pin;
}

static esp_err_t pin_set(const char *v, char *err, size_t errlen)
{
    if (strlen(v) >= sizeof(s_pin)) {
        snprintf(err, errlen, "at most %u characters", (unsigned) (sizeof(s_pin) - 1));
        return ESP_ERR_INVALID_ARG;
    }
    strlcpy(s_pin, v, sizeof(s_pin));
    bitbang_swsp_set_pin(s_pin);
    return ESP_OK;
}

static bitbang_setting_t s_pin_row[] = {
    {
        .key = "device.pin", .type = BITBANG_SETTING_STR, .group = "Device",
        .name = "PIN",
        .hint = "Asked of every browser, on top of the link. Empty for none. "
                "Sessions already open aren't asked",
        .maxlen = sizeof(s_pin) - 1,
        .secret = true,
        .see = BB_ACCESS_CODES,
        .access = BB_ACCESS_CODES,
        .get_str = pin_get, .set_str = pin_set,
    },
};

/* Sets the PIN the device starts with, before the first session. */
static void pin_init(void)
{
    const char *pin = s_cfg.pin != NULL ? s_cfg.pin : CONFIG_BITBANG_PIN;
    if (strlen(pin) >= sizeof(s_pin)) {
        /* Longer than the row can hold: kept as given, and the row can't
         * show or change it. */
        s_pin_row[0].readonly = true;
        s_pin_row[0].ro_reason = "Longer than 31 characters; set in the firmware";
        bitbang_swsp_set_pin(pin);
        return;
    }
    strlcpy(s_pin, pin, sizeof(s_pin));
    if (s_cfg.pin != NULL) {
        s_pin_row[0].readonly = true;
        s_pin_row[0].ro_reason = "Set by the firmware";
    }
    bitbang_swsp_set_pin(s_pin);
}

/* The control channel, then the streams, then the three events that drive
 * the streams' subscriber slots, so every app that registers a stream gets
 * channels its viewers can subscribe on. The control channel is declared
 * every time, ahead of the streams: the SDK declares it itself only when
 * nothing else is declared, so the first stream would otherwise take it away.
 *
 * Peer-gone is a listener, one of several. Channel-open and the control
 * handler are single slots the library takes; an app that sets either
 * replaces stream handling. */
static esp_err_t declare_channels(void)
{
    if (app_webrtc_declare_data_channel(BITBANG_SWSP_CHANNEL, NULL) != WEBRTC_STATUS_SUCCESS) {
        ESP_LOGE(TAG, "could not declare the %s channel", BITBANG_SWSP_CHANNEL);
        return ESP_FAIL;
    }
    esp_err_t err = bitbang_stream_declare_all();
    if (err != ESP_OK) {
        return err;
    }
    bitbang_swsp_set_control_handler(on_stream_control, NULL);
    bitbang_set_channel_open_handler(bitbang_stream_on_channel_open);
    return bitbang_add_peer_gone_handler(bitbang_stream_on_peer_gone);
}

/* A browser asks every page's server for /favicon.ico. An app without one
 * would answer 404, and ESP-IDF's error path then logs three warnings per page
 * load -- one of them a failed setsockopt, since a request over the link
 * isn't on a TCP socket. So bitBang answers it with "no content", unless the
 * app registered its own first, which then wins (ESP-IDF refuses the second
 * handler for a URI). An app that adds its own after bitbang_start unregisters
 * this one first: httpd_unregister_uri(server, "/favicon.ico"). */
static esp_err_t favicon_none(httpd_req_t *req)
{
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, NULL, 0);
}

static void answer_favicon(httpd_handle_t server)
{
    static const httpd_uri_t uri = {
        .uri = "/favicon.ico", .method = HTTP_GET, .handler = favicon_none,
    };
    esp_err_t err = httpd_register_uri_handler(server, &uri);
    if (err == ESP_OK) {
        ESP_LOGD(TAG, "answering /favicon.ico with 204; register your own before"
                      " bitbang_start to serve an icon");
    } else if (err == ESP_ERR_HTTPD_HANDLER_EXISTS) {
        ESP_LOGD(TAG, "the app serves its own /favicon.ico");
    } else {
        ESP_LOGD(TAG, "no /favicon.ico handler added: %s", esp_err_to_name(err));
    }
}

/* -- start -- */

esp_err_t bitbang_start(void *local_server)
{
    if (!s_inited) {
        return ESP_ERR_INVALID_STATE;
    }

    static bitbang_signaling_config_t sig;
    sig.server             = CONFIG_BITBANG_SERVER;
    sig.uid                = bitbang_identity_uid();
    sig.public_key_b64     = bitbang_identity_public_b64();
    sig.protocol_version   = CONFIG_BITBANG_PROTOCOL_VERSION;
    sig.connect_timeout_ms = s_cfg.connect_timeout_ms;

    app_webrtc_config_t wcfg = APP_WEBRTC_CONFIG_DEFAULT();
    wcfg.signaling_client_if = bitbang_signaling_client_if_get();
    wcfg.signaling_cfg       = &sig;
    wcfg.peer_connection_if  = kvs_peer_connection_if_get();
    /* No video_capture and no audio_capture: data channels only. */

    /* Before app_webrtc_init, never after: a channel reaches the SDP only in
     * the pre-offer window, and a browser can connect the moment signaling is
     * up. This is the constraint the init/start split exists for. */
    esp_err_t err = declare_channels();
    if (err != ESP_OK) {
        return err;
    }
    /* Before the first session, which is the first thing to ask for it. */
    pin_init();

    /* kvs_webrtc logs two INFO lines per data-channel message. At 115200
     * that is ~15 ms of blocking UART per message -- measured as a 14.2 ms
     * average gap between camera frames, most of the time a 40 KB image took
     * to send. Pinned rather than set, so choosing "info" on the settings
     * page raises everything but this. Every example did this itself; an app
     * that wants the lines back unpins it with a ceiling of -1. */
#if !CONFIG_BITBANG_KVS_DEBUG_LOG
    bitbang_settings_log_pin("kvs_webrtc", ESP_LOG_WARN);
#endif

    if (app_webrtc_init(&wcfg) != WEBRTC_STATUS_SUCCESS) {
        ESP_LOGE(TAG, "app_webrtc_init failed");
        return ESP_FAIL;
    }

#if CONFIG_BITBANG_KVS_DEBUG_LOG
    /* After app_webrtc_init, never before: init sets the KVS log level
     * itself and silently discards anything set earlier. The DLOG macros
     * dispatch through a function pointer, so this needs no SDK rebuild. */
    app_webrtc_set_log_level(LOG_LEVEL_DEBUG);
    ESP_LOGW(TAG, "KVS debug logging on -- noisy, and it logs from the ICE task");
#endif

    /* Before app_webrtc_run below, after which registration may land at any
     * moment and a browser may already be connecting. That is why the
     * observer is a config field rather than something the caller sets
     * itself. */
    bitbang_protocol_set_observer(observe_state, s_cfg.on_message,
                                  s_cfg.observer_user);

    /* Before anything else worth reading is logged, so the backlog starts at
     * the top of the boot rather than wherever init happened to reach.
     * With BITBANG_CONSOLE off nothing here refers to the console, so the
     * linker leaves out its code and its page along with its buffer. */
#if CONFIG_BITBANG_CONSOLE
    if (s_cfg.console) {
        err = bitbang_console_init();
        if (err != ESP_OK) {
            return err;
        }
    }
#endif

    /* Before the bridge starts, so a request arriving immediately after has
     * something to describe. Builtins first, which is what puts BitBang's own
     * tabs leftmost -- tab order is registration order. */
    if (s_cfg.settings) {
        err = bitbang_settings_register_builtins();
        if (err != ESP_OK) {
            return err;
        }
        /* AS_FOUND: with nothing saved, the PIN it started with stands and
         * becomes the default; a saved one replaces it here. */
        err = bitbang_settings_register_component(
            s_pin_row, sizeof(s_pin_row) / sizeof(s_pin_row[0]),
            BITBANG_SETTINGS_INIT_AS_FOUND);
        if (err != ESP_OK) {
            return err;
        }
        /* The network and its password, on the owned path only: with an app's
         * own netif, the network is the app's business and only the status
         * rows -- among the builtins -- describe it. */
        if (s_cfg.netif == NULL) {
            err = bb_wifi_register_settings();
            if (err != ESP_OK) {
                return err;
            }
        }
    }
    /* An access point opened from here on finds port 80 held by this server,
     * and answers phones' connectivity checks through it. */
    if (s_cfg.netif == NULL) {
        bb_wifi_set_sketch_server(local_server);
    }

    /* Started unconditionally, because bitbang_httpd is what answers
     * /__bitbang/ -- settings, console, updates -- and not only what carries a
     * request to the sketch's own server. This was inside `if (s_cfg.bridge)`,
     * so a device with no pages of its own gave up its settings page as the
     * price of not bridging to a server it did not have. The 404 named the
     * settings path, which points at the settings module rather than at here.
     *
     * So `bridge` decides where a non-reserved request goes, and the answer is
     * allowed to be nowhere. */
    /* The browser code that speaks this device's API, served by the device
     * so it always matches this firmware. Before the bridge starts, since
     * adding the first table is what puts "ui" in ready. Settings and the
     * console only when they are on; updates always, since that page is also
     * how a build without them says so. */
    struct { bitbang_web_fn find; const char *build; bool on; } web[] = {
        { bitbang_web_find,          bitbang_web_build,          true },
        { bitbang_stream_web_find,   bitbang_stream_web_build,   true },
        { bitbang_settings_web_find, bitbang_settings_web_build, s_cfg.settings },
#if CONFIG_BITBANG_CONSOLE
        { bitbang_console_web_find,  bitbang_console_web_build,  s_cfg.console },
#endif
        { bitbang_ota_web_find,      bitbang_ota_web_build,      true },
    };
    for (size_t i = 0; i < sizeof(web) / sizeof(web[0]); i++) {
        if (web[i].on) {
            err = bitbang_httpd_add_web(web[i].find, web[i].build);
            if (err != ESP_OK) {
                return err;
            }
        }
    }

    bitbang_httpd_config_t hc = { 0 };
    if (!s_cfg.bridge) {
        hc.mode = BITBANG_HTTPD_RESERVED_ONLY;
        /* A handle passed alongside bridge = false is a contradiction, and
         * quietly honoring either half leaves someone guessing which won. The
         * explicit false decides it; the handle is what gets mentioned. */
        if (local_server != NULL) {
            ESP_LOGW(TAG, "bridge is off; the server handle will not be used");
        }
    } else if (local_server != NULL && !FORCE_LOOPBACK) {
        hc.mode   = BITBANG_HTTPD_DIRECT;
        hc.server = local_server;
        answer_favicon((httpd_handle_t) local_server);
    } else {
        if (local_server != NULL) {
            ESP_LOGW(TAG, "BITBANG_HTTPD_LOOPBACK: bridging over %s:%u, not"
                          " into the handle", s_cfg.bridge_host, s_cfg.bridge_port);
        }
        hc.mode = BITBANG_HTTPD_LOOPBACK;
        hc.host = s_cfg.bridge_host;
        hc.port = s_cfg.bridge_port;
    }
    err = bitbang_httpd_bridge_start(&hc);
    if (err != ESP_OK) {
        return err;
    }

    if (app_webrtc_run() != WEBRTC_STATUS_SUCCESS) {
        ESP_LOGE(TAG, "app_webrtc_run failed");
        return ESP_FAIL;
    }
#if CONFIG_BITBANG_MEMORY_REPORT
    bb_memory_report_start();
#endif
    return ESP_OK;
}

const char *bitbang_uid(void)
{
    return bitbang_identity_uid();
}

const char *bitbang_share_code(void)
{
    return bitbang_identity_share_code();
}

int bitbang_connections(void)
{
    return bitbang_signaling_sessions();
}
