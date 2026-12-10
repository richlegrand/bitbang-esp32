/*
 * The smallest BitBang device worth having: a page of its own, an LED you can
 * switch from anywhere, and one value that changes by itself.
 *
 * bitbang_init brings up NVS, the device's identity and Wi-Fi. An ordinary
 * esp_http_server serves the page. Two settings tables, both on the Hello tab,
 * put the free memory and the board's LED on the device's settings page.
 * bitbang_start connects and serves. The settings page and the console come
 * with BitBang; nothing here builds them.
 *
 * The LED (led.c): its pin is the led.pin setting, which the web installer
 * stores from the board picked, and HELLO_LED_GPIO in menuconfig for an
 * idf.py build. With no pin, the default, the switch is there and says why
 * nothing lights.
 */
#include <stdio.h>
#include "esp_log.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "bitbang.h"
#include "bitbang_settings.h"
#include "led.h"

static const char *TAG = "hello";

/* -- the page -- */

static const char PAGE[] =
    "<!doctype html>"
    "<meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>Hello</title>"
    "<style>body{font:16px/1.5 system-ui,sans-serif;margin:0;padding:2rem;"
    "color-scheme:light dark;max-width:34rem}</style>"
    "<h1>Hello from an ESP32</h1>"
    "<p>This page is served by the device's own web server, reached through"
    " bitBang from wherever you are."
    /* A plain relative href: the service worker serves any path whose first
       segment starts with '*' as one of BitBang's pages. */
    "<p><a href=\"/*settings\">Settings</a> has the LED switch and the"
    " device's free memory (Hello).";

static esp_err_t root_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, PAGE, HTTPD_RESP_USE_STRLEN);
}

static httpd_handle_t page_start(void)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.max_uri_handlers = 1;
    httpd_handle_t server = NULL;
    ESP_ERROR_CHECK(httpd_start(&server, &cfg));
    httpd_uri_t root = { .uri = "/", .method = HTTP_GET, .handler = root_get };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &root));
    return server;
}

/* -- the settings -- */

static long free_get(void)
{
    return (long) heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
}

static const bitbang_setting_t SETTINGS[] = {
    /* No setter, so readonly. `live` because it moves with nobody writing
       it, which tells the page to refetch it. */
    { .key = "free_heap", .type = BITBANG_SETTING_INT, .group = "Hello",
      .name = "Free memory", .unit = "bytes", .live = true,
      .get_int = free_get },
};

/* -- startup -- */

static void on_state(bitbang_state_t state, void *user)
{
    (void) user;
    /* The URL is the library's to print, in a box, when
     * this reports CONNECTED. */
    if (state == BITBANG_STATE_DISCONNECTED) {
        ESP_LOGW(TAG, "signaling: disconnected");
    }
}

/* Internal RAM and PSRAM: free now, and the lowest either has been. The low
 * marks are the ones to watch -- a session peaks and then frees. */
static void heap_report(void)
{
    ESP_LOGI(TAG, "heap: internal %u/%u free (low %u) | psram %u/%u free (low %u)",
             (unsigned) heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned) heap_caps_get_total_size(MALLOC_CAP_INTERNAL),
             (unsigned) heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
             (unsigned) heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned) heap_caps_get_total_size(MALLOC_CAP_SPIRAM),
             (unsigned) heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM));
}

void app_main(void)
{
    /* bitbang_init will not erase NVS, since a library should not throw away
     * a sketch's data. This sketch keeps only BitBang's own there -- its
     * identity and settings -- so it makes that call. */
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
    ESP_LOGI(TAG, "bitBang hello, build %s", build_id);

    bitbang_config_t cfg = BITBANG_CONFIG_DEFAULT();
    cfg.on_state = on_state;
    ESP_ERROR_CHECK(bitbang_init(&cfg));             /* returns with an address */

    httpd_handle_t page = page_start();              /* needs the network */
    ESP_ERROR_CHECK(bitbang_settings_register(SETTINGS,
                                              sizeof SETTINGS / sizeof SETTINGS[0],
                                              BITBANG_SETTINGS_INIT_AS_FOUND));
    ESP_ERROR_CHECK(led_register_settings());        /* the LED, under it */

    /* The handle puts requests straight into the server above, with no
     * socket in between. */
    ESP_ERROR_CHECK(bitbang_start(page));

    while (1) {
        heap_report();
        vTaskDelay(pdMS_TO_TICKS(10000));
    }
}
