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
#include "bitbang.h"
#include "bitbang_identity.h"
#include "bitbang_httpd.h"
#include "bitbang_settings.h"
#include "bitbang_console.h"

#include "camera_server.h"
#include "camera_settings.h"
#include "audio_stream.h"
#include "app_webrtc.h"
#include "kvs_peer_connection.h"

static const char *TAG = "bitbang_register";

#define BB_SERVER   CONFIG_BITBANG_SERVER
#define BB_UID      bitbang_identity_uid()
#define BB_PUBKEY   bitbang_identity_public_b64()

/* Wi-Fi, the event group and the AP-selection policy moved to
 * components/bitbang: bitbang_init brings the network up and returns once
 * there is an address. The scan settings in particular are why it is worth
 * the library owning that path -- see the comment on `netif` in bitbang.h. */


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
    /* bitbang_init initializes NVS but will not erase it -- that would take
     * a sketch's own data with it, which is not a library's call to make.
     * This sketch keeps nothing in NVS but its identity, so it makes that
     * call here. */
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    }
#if CONFIG_BITBANG_CAMERA_AP_TEST
    /* bb_wifi's namespace, so boot has only the build's network to try. */
    nvs_handle_t wh;
    if (nvs_open("bb_wifi", NVS_READWRITE, &wh) == ESP_OK) {
        nvs_erase_all(wh);
        nvs_commit(wh);
        nvs_close(wh);
    }
    ESP_LOGW(TAG, "AP test build: stored network forgotten");
#endif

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

    bitbang_config_t cfg = BITBANG_CONFIG_DEFAULT();
    cfg.on_state       = on_state;      /* to print the URL and pairing code */
    cfg.on_message     = on_message;
#if !CONFIG_BITBANG_HTTPD_DIRECT
    cfg.bridge_host    = "127.0.0.1";
    cfg.bridge_port    = 80;
#endif
#if CONFIG_BITBANG_CAMERA_AP_TEST
    cfg.ap_after_ms    = 30 * 1000;
#endif

    /* nvs, identity, and the network. Returns with an address. */
    ESP_ERROR_CHECK(bitbang_init(&cfg));

    /* This sketch's own server and camera. After bitbang_init, because
     * esp_http_server needs lwIP and lwIP came up in there; before
     * bitbang_start, because the bridge injects into this handle. */
    ESP_ERROR_CHECK(camera_server_start());

    /* Between init and start: a channel reaches the SDP only in the
     * pre-offer window, and bitbang_start is where the offer is made. */
    ESP_ERROR_CHECK(camera_server_register_streams());

    /* The sensor's controls, as a table the settings page renders. After
     * camera_server_start, because the getters read the driver's status. */
    ESP_ERROR_CHECK(camera_settings_register());

    /* kvs_webrtc logs two INFO lines per data-channel message. At 115200
     * that is ~15ms of blocking UART per frame -- measured as a 14.2ms
     * average gap between frames, which is most of the time a 40KB image
     * took to send. The bytes were never the bottleneck; describing them
     * was. Raise it back with CONFIG_BITBANG_KVS_DEBUG_LOG when tracing.
     *
     * Pinned rather than simply set: the log level setting on the settings
     * page calls esp_log_level_set("*", ...), which overwrites every per-tag
     * level. Registering the ceiling means choosing "info" there raises
     * everything except this, instead of quietly restoring the frame gap. */
#if !CONFIG_BITBANG_KVS_DEBUG_LOG
    bitbang_settings_log_pin("kvs_webrtc", ESP_LOG_WARN);
#endif

    /* Declares the streams, connects, and starts serving. The handle makes
     * it inject straight into the server above; NULL would bridge over
     * loopback instead. */
#if CONFIG_BITBANG_HTTPD_DIRECT
    ESP_ERROR_CHECK(bitbang_start(camera_server_handle));
#else
    ESP_ERROR_CHECK(bitbang_start(NULL));
#endif

#if CONFIG_BITBANG_KVS_DEBUG_LOG
    /* After bitbang_start, never before: app_webrtc_init calls
     * SET_LOGGER_LOG_LEVEL itself and silently discards anything set
     * earlier. The DLOG macros dispatch through a function pointer, so this
     * needs no SDK rebuild. */
    app_webrtc_set_log_level(LOG_LEVEL_DEBUG);
    ESP_LOGW(TAG, "KVS debug logging on -- noisy, and it logs from the ICE task");
#endif
    heap_report("after start");

    /* Off unless asked for in menuconfig, and deliberately not checked: a
     * microphone that will not start is worth a log line, not a device that
     * refuses to be a camera. */
    audio_stream_start();

    /* PSRAM holds no static sections, so its use is invisible to the linker
     * and only a runtime probe can answer for it. Low-water marks matter
     * more than the instantaneous figure: a session peaks and then frees. */
    while (1) {
        heap_report("heap");
        vTaskDelay(pdMS_TO_TICKS(10000));
    }
}
