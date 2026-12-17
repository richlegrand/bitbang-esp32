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
#include "esp_log.h"
#include "bitbang.h"
#include "bitbang_settings.h"
#include "landing_server.h"

static const char *TAG = "settings_tour";

esp_err_t settings_table_register(void);   /* settings_table.c */

static void on_state(bitbang_state_t state, void *user)
{
    (void) user;
    switch (state) {
    case BITBANG_STATE_CONNECTING:
        ESP_LOGI(TAG, "signaling: connecting");
        break;

    case BITBANG_STATE_CONNECTED: {
        /* The links are the library's to print, in a box. Not the settings
           page's link with them: every row in this tour is the owner's to
           change, and the owner link never goes into the log, where the
           console page would show it. */
        ESP_LOGI(TAG, "signaling: registered");
        ESP_LOGI(TAG, "  settings:  the owner link, plus /*settings");
        break;
    }
    case BITBANG_STATE_DISCONNECTED:
        ESP_LOGW(TAG, "signaling: disconnected");
        break;
    }
}

void app_main(void)
{
    /* bitbang_init initializes NVS but will not erase it, since that would
     * take a sketch's own data with it. This sketch keeps only its identity
     * and its settings there, so it makes that call. */
    ESP_ERROR_CHECK(bitbang_nvs_init());
    ESP_LOGI(TAG, "bitBang settings tour, build %s", bitbang_build_id());

    bitbang_config_t cfg = BITBANG_CONFIG_DEFAULT();
    cfg.on_state = on_state;      /* to print the settings page link */
    ESP_ERROR_CHECK(bitbang_init(&cfg));

    /* After bitbang_init, because esp_http_server needs the network stack,
     * which comes up in there; before bitbang_start, which is handed the
     * handle. */
    httpd_handle_t landing = NULL;
    ESP_ERROR_CHECK(landing_server_start(&landing));

    /* Before bitbang_start, so the table is there before a browser can ask
     * for it. Registering also applies defaults and saved values. */
    ESP_ERROR_CHECK(settings_table_register());

    /* The handle selects DIRECT mode: requests are injected into the server
     * above with no socket in between. */
    ESP_ERROR_CHECK(bitbang_start(landing));
}
