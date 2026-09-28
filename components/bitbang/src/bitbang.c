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
#include "bitbang_protocol.h"
#include "bitbang_settings.h"
#include "bitbang_signaling.h"
#include "bitbang_verify.h"
#include "bitbang_stream.h"

#include "app_webrtc.h"
#include "kvs_peer_connection.h"

#include "esp_event.h"
#include "esp_ota_ops.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "nvs_flash.h"

static const char *TAG = "bitbang";

static bitbang_config_t  s_cfg;
static bool              s_inited;
static EventGroupHandle_t s_net_events;
#define NET_UP BIT0

/* -- the owned network path -- */

static void net_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void) arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGW(TAG, "wifi dropped, retrying");
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = data;
        ESP_LOGI(TAG, "got ip " IPSTR, IP2STR(&e->ip_info.ip));
        xEventGroupSetBits(s_net_events, NET_UP);
    }
}

static esp_err_t wifi_up(void)
{
    s_net_events = xEventGroupCreate();
    if (s_net_events == NULL) {
        return ESP_ERR_NO_MEM;
    }

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t ic = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&ic));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, net_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, net_event, NULL));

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
     * Measured: three nodes, one at 80% on channel 5 and two near 30% on
     * channel 1. The board took a channel 1 node at -81 dBm and stayed there,
     * delivering not one video frame -- every viewer stalled and was dropped
     * at the 5 s threshold, repeatedly, for half an hour. Nothing about the
     * board changed; only the scan order did.
     *
     * Mesh and extender networks are the normal case in a house, so a station
     * that attaches to whichever node answers first will eventually attach to
     * a bad one and stay there -- it does not roam. ALL_CHANNEL costs a
     * slower first connect, once per boot.
     *
     * This is why the network is worth owning at all: no sketch author sets
     * this, and nothing about the symptom points at it. */
    wc.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    wc.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wc));
    ESP_ERROR_CHECK(esp_wifi_start());

    /* Keep the radio awake. The default sleeps between DTIM beacons and the
     * access point holds inbound traffic until it wakes -- on a 100 ms beacon
     * at DTIM 3 that is a 300 ms gap in everything arriving, acknowledgements
     * included. */
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

    ESP_LOGI(TAG, "waiting for wifi");
    xEventGroupWaitBits(s_net_events, NET_UP, pdFALSE, pdTRUE, portMAX_DELAY);
    return ESP_OK;
}

/* -- init -- */

esp_err_t bitbang_init(const bitbang_config_t *cfg)
{
    if (s_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    s_cfg = cfg ? *cfg : BITBANG_CONFIG_DEFAULT();
    if (s_cfg.bridge_host == NULL) s_cfg.bridge_host = "127.0.0.1";
    if (s_cfg.bridge_port == 0)    s_cfg.bridge_port = 80;
    if (s_cfg.connect_timeout_ms == 0) s_cfg.connect_timeout_ms = 10000;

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
     * keypair, which is slow enough to be worth the line it logs. */
    err = bitbang_identity_init();
    if (err != ESP_OK) {
        return err;
    }

    if (s_cfg.netif == NULL) {
        err = wifi_up();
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
    sig.want_code          = s_cfg.want_code;
    sig.connect_timeout_ms = s_cfg.connect_timeout_ms;

    app_webrtc_config_t wcfg = APP_WEBRTC_CONFIG_DEFAULT();
    wcfg.signaling_client_if = bitbang_signaling_client_if_get();
    wcfg.signaling_cfg       = &sig;
    wcfg.peer_connection_if  = kvs_peer_connection_if_get();
    /* No video_capture and no audio_capture: data channels only. */

    /* Before app_webrtc_init, never after: a channel reaches the SDP only in
     * the pre-offer window, and a browser can connect the moment signaling is
     * up. This is the constraint the init/start split exists for. */
    esp_err_t err = bb_stream_declare_all();
    if (err != ESP_OK) {
        return err;
    }

    if (app_webrtc_init(&wcfg) != WEBRTC_STATUS_SUCCESS) {
        ESP_LOGE(TAG, "app_webrtc_init failed");
        return ESP_FAIL;
    }

    /* After app_webrtc_init, not before: init runs bitbang_protocol_init,
     * which zeroes the protocol state and would drop an observer set
     * earlier. And before app_webrtc_run below, after which a browser may
     * already be connecting. That window is why the observer is a config
     * field rather than something the caller sets itself. */
    if (s_cfg.on_state != NULL || s_cfg.on_message != NULL) {
        bitbang_protocol_set_observer(s_cfg.on_state, s_cfg.on_message,
                                      s_cfg.observer_user);
    }

    /* Before anything else worth reading is logged, so the backlog starts at
     * the top of the boot rather than wherever init happened to reach. */
    if (s_cfg.console) {
        err = bitbang_console_init();
        if (err != ESP_OK) {
            return err;
        }
        bitbang_caps_add("console");
    }

    /* Before the bridge starts, so a request arriving immediately after has
     * something to describe. Builtins first, which is what puts BitBang's own
     * tabs leftmost -- tab order is registration order. */
    if (s_cfg.settings) {
        err = bitbang_settings_register_builtins();
        if (err != ESP_OK) {
            return err;
        }
        bitbang_caps_add("settings");
    }

    /* Updates have no config flag -- the bridge answers that path whenever it
     * runs -- so the honest question is not whether the module is on but whether
     * an update could succeed. A single-slot partition table has nowhere to
     * write, and a page that offered an update anyway would be offering a
     * failure. Asked here rather than trusting a build-time constant, since the
     * partition table is what decides it.
     *
     * bitbang_ota_partition() is the wrong call for this: it reports the slot a
     * session is writing to and is empty until one starts. */
    if (esp_ota_get_next_update_partition(NULL) != NULL) {
        bitbang_caps_add("ota");
    } else {
        ESP_LOGI(TAG, "no second app slot: not offering updates");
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
    bitbang_httpd_config_t hc = { 0 };
    if (!s_cfg.bridge) {
        hc.mode = BITBANG_HTTPD_RESERVED_ONLY;
        /* A handle passed alongside bridge = false is a contradiction, and
         * quietly honoring either half leaves someone guessing which won. The
         * explicit false decides it; the handle is what gets mentioned. */
        if (local_server != NULL) {
            ESP_LOGW(TAG, "bridge is off; the server handle will not be used");
        }
    } else if (local_server != NULL) {
        hc.mode   = BITBANG_HTTPD_DIRECT;
        hc.server = local_server;
    } else {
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
    return ESP_OK;
}

const char *bitbang_uid(void)
{
    return bitbang_identity_uid();
}

const char *bitbang_access_code(void)
{
    return bitbang_identity_access_code();
}
