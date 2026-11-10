/*
 * The settings tour: a device whose settings page shows every kind of setting
 * BitBang can render, each with a note on how it was declared.
 *
 * Start with settings_table.c, which is the tour itself. This file is the
 * order things happen in, which is the same for any sketch: bitbang_init
 * brings up NVS, identity and the network; a one-page server starts; the
 * table registers; bitbang_start connects and serves.
 *
 * The page (web/index.html, served by landing_server.c) puts the settings
 * panel beside a few of the values. A device with no page at all sets
 * cfg.bridge = false instead, and its standalone settings page still answers.
 */
#include <stdio.h>
#include "esp_log.h"
#include "esp_app_desc.h"
#include "nvs_flash.h"
#include "bitbang.h"
#include "bitbang_settings.h"
#include "landing_server.h"

static const char *TAG = "settings_tour";

esp_err_t settings_table_register(void);   /* settings_table.c */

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
        ESP_LOGI(TAG, "  URL:  https://%s/%s#%s", CONFIG_BITBANG_SERVER,
                 bitbang_uid(), bitbang_access_code());
        if (code && code[0]) {
            ESP_LOGI(TAG, "  code: %s", code);
        }
        /* The same device, straight to its settings page. */
        ESP_LOGI(TAG, "  settings:  https://%s/%s#%s/*settings",
                 CONFIG_BITBANG_SERVER, bitbang_uid(), bitbang_access_code());
        break;
    }
    case BITBANG_PROTO_DISCONNECTED:
        ESP_LOGW(TAG, "signaling: disconnected");
        break;
    }
}

void app_main(void)
{
    /* bitbang_init initializes NVS but will not erase it, since that would
     * take a sketch's own data with it. This sketch keeps only its identity
     * and its settings there, so it makes that call. */
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    }

    /* The ELF hash, which changes on every link, unlike the boot banner's
     * compile time. Compare it with what `idf.py build` printed. */
    const esp_app_desc_t *desc = esp_app_get_description();
    char build_id[17];
    for (int i = 0; i < 8; i++) {
        snprintf(build_id + i * 2, 3, "%02x", desc->app_elf_sha256[i]);
    }
    ESP_LOGI(TAG, "BitBang settings tour, build %s", build_id);

    bitbang_config_t cfg = BITBANG_CONFIG_DEFAULT();
    cfg.on_state = on_state;      /* to print the URL and pairing code */
    ESP_ERROR_CHECK(bitbang_init(&cfg));

    /* After bitbang_init, because esp_http_server needs the network stack,
     * which comes up in there; before bitbang_start, which is handed the
     * handle. */
    httpd_handle_t landing = NULL;
    ESP_ERROR_CHECK(landing_server_start(&landing));

    /* Before bitbang_start, so the table is there before a browser can ask
     * for it. Registering also applies defaults and saved values. */
    ESP_ERROR_CHECK(settings_table_register());

    /* kvs_webrtc logs two INFO lines per data-channel message, which on a
     * 115200 console is milliseconds of blocking UART per message. Pinned
     * rather than set, because choosing a log level on the settings page
     * overwrites every per-tag level, and someone touring the settings will
     * try that one. */
    bitbang_settings_log_pin("kvs_webrtc", ESP_LOG_WARN);

    /* The handle selects DIRECT mode: requests are injected into the server
     * above with no socket in between. */
    ESP_ERROR_CHECK(bitbang_start(landing));
}
