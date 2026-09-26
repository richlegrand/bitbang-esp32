/*
 * ESP-IDF's file_serving example, reached over BitBang instead of Wi-Fi.
 *
 * file_server.c and mount.c are copied from
 * examples/protocols/http_server/file_serving verbatim -- no edits, not even
 * to the port it listens on. That is the point: an existing esp_http_server
 * program should work over a data channel without being touched. All this
 * file adds is signaling and the bridge.
 *
 * Brings up Wi-Fi, opens the signaling WebSocket, registers, and prints the
 * device URL. No peer connection and no media -- the point is to prove the
 * protocol layer talks to a real server before anything harder is built on
 * top of it.
 *
 * The identity is baked in. A device is meant to generate its own RSA-2048
 * key and keep it in NVS, deriving UID = base64url(sha256(pubDER)[:16]);
 * that component does not exist yet, and this is a throwaway key so that
 * its absence does not block testing the protocol.
 */

#include <string.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "esp_ota_ops.h"
#include "esp_app_desc.h"
#include "esp_timer.h"
#include "com/amazonaws/kinesis/video/utils/Include.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "bitbang_signaling.h"
#include "bitbang_protocol.h"
#include "bitbang_identity.h"
#include "bitbang_httpd.h"
#include "bitbang_settings.h"
#include "bitbang_console.h"

esp_err_t settings_demo_register(void);
#include "camera_server.h"
#include "audio_stream.h"
#include "app_webrtc.h"
#include "kvs_peer_connection.h"

static const char *TAG = "bitbang_register";

#define BB_SERVER   CONFIG_BITBANG_SERVER
#define BB_UID      bitbang_identity_uid()
#define BB_PUBKEY   bitbang_identity_public_b64()

static EventGroupHandle_t s_wifi_events;
#define WIFI_UP BIT0

static void wifi_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGW(TAG, "wifi dropped, retrying");
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = data;
        ESP_LOGI(TAG, "got ip " IPSTR, IP2STR(&e->ip_info.ip));
        xEventGroupSetBits(s_wifi_events, WIFI_UP);
    }
}

static void wifi_start(void)
{
    s_wifi_events = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_handler, NULL));

    wifi_config_t wc = { 0 };
    strncpy((char *) wc.sta.ssid, CONFIG_BITBANG_WIFI_SSID, sizeof(wc.sta.ssid) - 1);
    strncpy((char *) wc.sta.password, CONFIG_BITBANG_WIFI_PASSWORD, sizeof(wc.sta.password) - 1);

    /* Pick the strongest access point, not the first one found.
     *
     * Zeroing the config leaves scan_method at WIFI_FAST_SCAN, which stops at
     * the first AP matching the SSID -- and it scans in channel order, so on
     * a network with more than one node the choice comes down to which
     * channel the weakest member happens to sit on.
     *
     * Measured: three "ladybaby" nodes, one at 80% on channel 5 and two near
     * 30% on channel 1. The board took a channel 1 node at -81 dBm and stayed
     * there, delivering not one video frame -- every viewer stalled and was
     * dropped at the 5 s threshold, repeatedly, for half an hour. It had
     * streamed over the strong node an hour earlier, when that one was on
     * channel 3 and the weak two were not yet up. Nothing about the board
     * changed; only the scan order did.
     *
     * Mesh and extender networks are the normal case in a house, so a station
     * that attaches to whichever node answers first will eventually attach to
     * a bad one and stay there -- it does not roam. ALL_CHANNEL costs a
     * slower first connect, once per boot. */
    wc.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    wc.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wc));
    ESP_ERROR_CHECK(esp_wifi_start());

    /* Keep the radio awake.
     *
     * The default is WIFI_PS_MIN_MODEM: the station sleeps between DTIM
     * beacons and the access point holds inbound traffic until it wakes. On a
     * 100 ms beacon at DTIM 3 that is a 300 ms gap in everything arriving,
     * including the acknowledgements the transport runs on.
     *
     * Measured with a stream running, as the gap between inbound packets:
     * 289, 369 and 734 ms with the default, against 1, 119, 205 and 217 ms
     * with it off. Delayed acknowledgements are what drives the congestion
     * window to one MTU, which is a retransmit timeout and looks from every
     * other angle like a bad network.
     *
     * Judged on that gap rather than on frame rate, deliberately. Frame rate
     * on this link swings between 8 and 17 fps on a roughly hundred second
     * cycle with nothing changed at all, so a short sample of it cannot tell
     * one configuration from another -- which is how this change came to be
     * reverted once already.
     *
     * Measured both ways on the same build, minutes each, with rssi flat at
     * -44 to -47 throughout so the radio link itself was not the variable:
     *
     *                      power save off      default (MIN_MODEM)
     *   cwnd spread        46963-51483 (5%)    26756-59109
     *   standing queue     up to 88 ms         up to 148 ms
     *   send failures      0 in 130 s          3 in 84 s
     *   slowest window     15.8 fps            12.9 fps
     *
     * The queue is the mechanism: srtt sits at a 71 ms baseline and climbs to
     * 219 under load with power saving on, which is the access point holding
     * traffic until the station wakes rather than anything on the path. One
     * of those failures caught a 370 ms gap between inbound packets, which is
     * a DTIM interval.
     *
     * A second reason not to leave it on, found the same way: the send buffer
     * sizes itself from srtt, so sleep-inflated round trips read as a slow
     * path and it grows -- 49 KB to 59 KB here -- adding real queue on top of
     * the sleep. The two mechanisms compound.
     *
     * The power saving is the wrong trade here regardless: a mains powered
     * camera whose whole job is a continuous upstream. */
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
}

static void on_message(const char *json, size_t len, void *user)
{
    (void) user;
    /* Nothing is wired to a peer connection yet, so just show what arrives.
     * A connector opening the URL should produce a "request" here. */
    ESP_LOGI(TAG, "<- %.*s", (int) (len > 400 ? 400 : len), json);
}

/* Armed by watch_probation below, stopped the moment signaling registers. */
static esp_timer_handle_t s_probation_timer;

/* Accept the running image, but only once it has proved it can be reached.
 *
 * With rollback enabled an image written by OTA boots on probation, and the
 * bootloader reverts to the previous slot on the next reset unless something
 * marks it valid. What that mark means is a policy decision, and it is the
 * whole safety of remote updates: mark at the end of app_main and every image
 * that starts is accepted, including one that can never reach the network
 * again -- which is the single way a remote update turns into a device that
 * has to be recovered over USB.
 *
 * Signaling registering is the honest test, because it exercises everything an
 * update could have broken: wifi, the socket layer, TLS, the identity in nvs,
 * and the server agreeing this is who it claims to be. An image that gets this
 * far is one a person can still reach and re-flash.
 *
 * Only the first registration matters; later ones are ordinary reconnects. */
static void mark_running_image_valid(void)
{
    static bool done;
    if (done) {
        return;
    }
    done = true;

    /* Before the early returns below, so no path out of here leaves the
     * deadline armed once registration has happened. Null unless this image
     * came up on probation, and stopping an expired timer is harmless. */
    if (s_probation_timer != NULL) {
        esp_timer_stop(s_probation_timer);
    }

    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    if (running == NULL || esp_ota_get_state_partition(running, &state) != ESP_OK) {
        return;
    }
    if (state != ESP_OTA_IMG_PENDING_VERIFY) {
        /* A USB flash boots straight into VALID or UNDEFINED. Nothing on
         * probation, nothing to accept. */
        return;
    }
    if (esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) {
        ESP_LOGI(TAG, "update accepted: %s is now the boot partition",
                 running->label);
    } else {
        ESP_LOGE(TAG, "could not accept this image; it will roll back on reset");
    }
}

/* How long an image gets to register before it is treated as a bad update.
 *
 * Registering normally takes seconds. The reason for so much slack is that a
 * device cannot tell "this update broke the network" from "the network is down
 * right now", and ten minutes is past any outage worth waiting out.
 *
 * Erring long is the right way round. Reverting a good image costs one more
 * upload; failing to revert a bad one costs somebody a trip to the device with
 * a USB cable. It also cannot loop: whatever the bootloader falls back to is
 * VALID rather than on probation, so if the network really is down that image
 * simply keeps running and nothing reverts again. */
#define PROBATION_LIMIT_US (10 * 60 * 1000000LL)

static void probation_expired(void *arg)
{
    (void) arg;
    /* Reached only while still unaccepted -- registering stops this timer. The
     * restart is the whole mechanism: rollback happens in the bootloader, and
     * without a reset it never runs. An image that boots and keeps running but
     * cannot be reached is the one failure that produces no reset of its own,
     * which is exactly why this exists. */
    ESP_LOGE(TAG, "on probation and never registered; restarting to roll back");
    esp_restart();
}

/* Arm the deadline, but only for an image that is actually on probation. */
static void watch_probation(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t state;

    if (running == NULL || esp_ota_get_state_partition(running, &state) != ESP_OK) {
        return;
    }
    if (state != ESP_OTA_IMG_PENDING_VERIFY) {
        return;
    }

    const esp_timer_create_args_t args = {
        .callback = probation_expired,
        .name = "probation",
    };
    if (esp_timer_create(&args, &s_probation_timer) != ESP_OK) {
        /* Without the timer the image can still be accepted normally; what is
         * lost is the recovery if it never is. Worth saying so rather than
         * leaving the weaker guarantee silent. */
        ESP_LOGE(TAG, "no probation timer; this image will not roll itself back");
        return;
    }
    esp_timer_start_once(s_probation_timer, PROBATION_LIMIT_US);
    ESP_LOGW(TAG, "%s is on probation, %d minutes to register",
             running->label, (int) (PROBATION_LIMIT_US / 60000000LL));
}

static void on_state(bitbang_protocol_state_t state, void *user)
{
    (void) user;
    switch (state) {
    case BITBANG_PROTO_CONNECTING:
        ESP_LOGI(TAG, "signaling: connecting");
        break;

    case BITBANG_PROTO_CONNECTED: {
        const char *code = bitbang_protocol_pairing_code();
        ESP_LOGI(TAG, "signaling: registered");
        ESP_LOGI(TAG, "  URL:  https://%s/%s#%s", BB_SERVER, BB_UID,
                 bitbang_identity_access_code());
        if (code && code[0]) {
            ESP_LOGI(TAG, "  code: %s", code);
        }
        ESP_LOGI(TAG, "  open that URL to reach the device");
        /* Here, and nowhere earlier. See mark_running_image_valid. */
        mark_running_image_valid();
        break;
    }
    case BITBANG_PROTO_DISCONNECTED:
        ESP_LOGW(TAG, "signaling: disconnected");
        break;
    }
}

/* Internal DRAM and PSRAM, current free and lowest ever seen. */
static void heap_report(const char *tag)
{
    size_t i_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t i_min  = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
    size_t i_tot  = heap_caps_get_total_size(MALLOC_CAP_INTERNAL);
    size_t p_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    size_t p_min  = heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM);
    size_t p_tot  = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);

    ESP_LOGI(TAG, "%s: internal %u/%u free (low %u) | psram %u/%u free (low %u)",
             tag,
             (unsigned) i_free, (unsigned) i_tot, (unsigned) i_min,
             (unsigned) p_free, (unsigned) p_tot, (unsigned) p_min);
}

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    /* The build's ELF hash, not its compile time. IDF only recompiles the
     * app descriptor when its own source changes, so the "Compile time" in
     * the boot banner can name an older build than the one running; the
     * hash is regenerated on every link. Compare it against what the build
     * printed to know the flash actually took. */
    const esp_app_desc_t *desc = esp_app_get_description();
    char build_id[17];
    for (int i = 0; i < 8; i++) {
        snprintf(build_id + i * 2, 3, "%02x", desc->app_elf_sha256[i]);
    }
    ESP_LOGI(TAG, "BitBang camera, build %s", build_id);

    /* Early, so the clock on a bad update starts before anything that could
     * hang. Arms nothing unless this image arrived by OTA and is unaccepted. */
    watch_probation();

    /* Before anything reads the uid. On a blank device this generates an
     * RSA-2048 key, which is slow enough to be worth the log line it
     * prints. */
    ESP_ERROR_CHECK(bitbang_identity_init());
    ESP_LOGI(TAG, "uid %s -> %s", BB_UID, BB_SERVER);

    wifi_start();
    ESP_LOGI(TAG, "waiting for wifi");
    xEventGroupWaitBits(s_wifi_events, WIFI_UP, pdFALSE, pdTRUE, portMAX_DELAY);

    static bitbang_signaling_config_t cfg;
    cfg.server             = BB_SERVER;
    cfg.uid                = BB_UID;
    cfg.public_key_b64     = BB_PUBKEY;
    cfg.protocol_version   = CONFIG_BITBANG_PROTOCOL_VERSION;
    cfg.want_code          = true;
    cfg.connect_timeout_ms = 10000;

    app_webrtc_config_t wcfg = APP_WEBRTC_CONFIG_DEFAULT();
    wcfg.signaling_client_if = bitbang_signaling_client_if_get();
    wcfg.signaling_cfg       = &cfg;
    wcfg.peer_connection_if  = kvs_peer_connection_if_get();
    /* No video_capture and no audio_capture: data channel only. */

    /* Before init: channels reach the SDP only in the pre-offer window, and a
     * browser can connect as soon as signaling is up. */
    ESP_ERROR_CHECK(camera_server_declare_channels());

    if (app_webrtc_init(&wcfg) != WEBRTC_STATUS_SUCCESS) {
        ESP_LOGE(TAG, "app_webrtc_init failed");
        return;
    }

#if CONFIG_BITBANG_KVS_DEBUG_LOG
    /* After app_webrtc_init, never before: init calls SET_LOGGER_LOG_LEVEL
     * itself and silently discards anything set earlier. The DLOG macros
     * dispatch through a function pointer, so this needs no SDK rebuild. */
    app_webrtc_set_log_level(LOG_LEVEL_DEBUG);
    ESP_LOGW(TAG, "KVS debug logging on -- noisy, and it logs from the ICE task");
#endif
    ESP_LOGI(TAG, "webrtc initialized, data-channel only");
    heap_report("after init");

    /* After app_webrtc_init, not before: init runs bitbang_protocol_init,
     * which zeroes the protocol state and would drop an observer set
     * earlier. app_webrtc owns the callbacks; we only watch. */
    bitbang_protocol_set_observer(on_state, on_message, NULL);

    /* The local server first: the bridge dials it, so it has to be
     * listening before a request can arrive. */
    ESP_ERROR_CHECK(camera_server_start());

    /* Off unless asked for in menuconfig, and deliberately not checked: a
     * microphone that will not start is worth a log line, not a device that
     * refuses to be a camera. */
    audio_stream_start();

    /* kvs_webrtc logs two INFO lines per data-channel message. At 115200
     * that is ~15ms of blocking UART per frame -- measured as a 14.2ms
     * average gap between frames, which is most of the time a 40KB image
     * took to send. The bytes were never the bottleneck; describing them
     * was. Raise it back with CONFIG_BITBANG_KVS_DEBUG_LOG when tracing. */
#if !CONFIG_BITBANG_KVS_DEBUG_LOG
    /* Pinned rather than simply set: the log level setting on the config page
       calls esp_log_level_set("*", ...), which overwrites every per-tag level.
       Registering the ceiling means choosing "info" there raises everything
       except this, instead of quietly restoring the frame gap. */
    bitbang_settings_log_pin("kvs_webrtc", ESP_LOG_WARN);
#endif

    /* Before anything else worth reading is logged, so the backlog starts at
       the top of the boot rather than wherever init happened to reach. */
    ESP_ERROR_CHECK(bitbang_console_init());

    /* Before the bridge starts, so a request arriving immediately after has
       something to describe. */
    ESP_ERROR_CHECK(bitbang_settings_register_builtins());
    ESP_ERROR_CHECK(settings_demo_register());   /* settings_demo.c */

    ESP_ERROR_CHECK(bitbang_httpd_bridge_start(&(bitbang_httpd_config_t){
#if CONFIG_BITBANG_HTTPD_DIRECT
        .mode   = BITBANG_HTTPD_DIRECT,
        .server = camera_server_handle,
#else
        .mode   = BITBANG_HTTPD_LOOPBACK,
        .host   = "127.0.0.1",
        .port   = 80,
#endif
    }));

    if (app_webrtc_run() != WEBRTC_STATUS_SUCCESS) {
        ESP_LOGE(TAG, "app_webrtc_run failed");
        return;
    }

    /* PSRAM holds no static sections, so its use is invisible to the linker
     * and only a runtime probe can answer for it. Low-water marks matter
     * more than the instantaneous figure: a session peaks and then frees. */
    while (1) {
        heap_report("heap");
        vTaskDelay(pdMS_TO_TICKS(10000));
    }
}
