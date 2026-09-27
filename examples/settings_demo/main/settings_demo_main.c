/*
 * A device that exists to be configured, and nothing else.
 *
 * No camera, no audio, no page of its own -- so the settings meta-page is the
 * entire device. Flash this when working on the renderer or the settings wire
 * format: it boots in a couple of seconds, declares every element of the
 * vocabulary (see settings_table.c), and there is nothing else on screen to
 * confuse a rendering defect with a device defect.
 *
 * It is also the smallest complete BitBang sketch there is. bitbang_init
 * brings up nvs, identity and the network; the table registers; bitbang_start
 * connects and serves. Three calls, and the only ordering constraint is that
 * registration happens between them.
 */
#include <stdio.h>
#include "esp_log.h"
#include "esp_app_desc.h"
#include "nvs_flash.h"
#include "bitbang.h"
#include "bitbang_settings.h"

static const char *TAG = "settings_demo";

/* bitbang.h's own re-exports rather than bitbang_identity_*, which is what the
 * older examples reach for. A sketch on the bitbang component should not have
 * to know which component underneath it owns the keypair. */
#define BB_SERVER   CONFIG_BITBANG_SERVER
#define BB_UID      bitbang_uid()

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
        ESP_LOGI(TAG, "  URL:  https://%s/%s#%s", BB_SERVER, BB_UID,
                 bitbang_access_code());
        if (code && code[0]) {
            ESP_LOGI(TAG, "  code: %s", code);
        }
        /* This device has no page of its own, so the bare URL reaches nothing.
         * Print the one that goes somewhere. */
        ESP_LOGI(TAG, "  settings:  https://%s/%s#%s/*settings", BB_SERVER,
                 BB_UID, bitbang_access_code());
        break;
    }
    case BITBANG_PROTO_DISCONNECTED:
        ESP_LOGW(TAG, "signaling: disconnected");
        break;
    }
}

void app_main(void)
{
    /* bitbang_init initializes NVS but will not erase it -- that would take a
     * sketch's own data with it, which is not a library's call to make. This
     * sketch keeps nothing in NVS but its identity, so it makes that call. */
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    }

    /* The build's ELF hash, not its compile time: IDF only regenerates the app
     * descriptor when its own source changes, so the boot banner can name an
     * older build than the one running. Compare this against what the build
     * printed to know the flash actually took. */
    const esp_app_desc_t *desc = esp_app_get_description();
    char build_id[17];
    for (int i = 0; i < 8; i++) {
        snprintf(build_id + i * 2, 3, "%02x", desc->app_elf_sha256[i]);
    }
    ESP_LOGI(TAG, "BitBang settings demo, build %s", build_id);

    bitbang_config_t cfg = BITBANG_CONFIG_DEFAULT();
    cfg.on_state = on_state;      /* to print the URL and pairing code */

    /* No sketch server to bridge to. The default would have BitBang try
     * loopback:80 for any path that is not one of its own, which here means
     * every request for the device's page failing slowly instead of at once. */
    cfg.bridge = false;

    ESP_ERROR_CHECK(bitbang_init(&cfg));

    /* Between init and start. Nothing here needs the pre-offer window -- no
     * streams are declared -- but the settings table has to be registered
     * before a browser can ask for it, and this is where that belongs. */
    ESP_ERROR_CHECK(settings_table_register());

    /* kvs_webrtc logs two INFO lines per data-channel message, which on a
     * 115200 console is milliseconds of blocking UART per message. Pinned
     * rather than set, because choosing a log level on the settings page calls
     * esp_log_level_set("*", ...) and overwrites every per-tag level -- and
     * this device's whole purpose is that someone will be changing that
     * setting. */
    bitbang_settings_log_pin("kvs_webrtc", ESP_LOG_WARN);

    /* NULL: no local HTTP server to inject into. */
    ESP_ERROR_CHECK(bitbang_start(NULL));
}
