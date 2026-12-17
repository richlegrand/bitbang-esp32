/*
 * ESP-IDF's file_serving example, reached over BitBang instead of Wi-Fi.
 *
 * file_server.c and mount.c come from examples/protocols/http_server/
 * file_serving, with as little changed as possible (each change is marked
 * "Added to the upstream example"). That is the point: an existing
 * esp_http_server program works over a data channel without being rewritten.
 * All this file adds is BitBang: bitbang_init for NVS, identity and Wi-Fi,
 * and bitbang_start with the server's handle.
 *
 * Requests reach the server by direct injection, with no socket in between,
 * unless BITBANG_HTTPD_LOOPBACK is on in menuconfig; then they go over
 * loopback to 127.0.0.1:80, for code that calls send() or recv() on the
 * request's socket.
 */

#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "bitbang.h"
#include "bitbang_settings.h"
#include "file_serving_example_common.h"

static const char *TAG = "file_server";

static void on_state(bitbang_state_t state, void *user)
{
    (void) user;
    /* The URL is the library's to print, in a box, when
     * this reports CONNECTED. */
    if (state == BITBANG_STATE_DISCONNECTED) {
        ESP_LOGW(TAG, "signaling: disconnected");
    }
}

void app_main(void)
{
    /* bitbang_init will not erase NVS, since a library should not throw away
     * a sketch's data. This one keeps only its identity there, so it makes
     * that call. */
    ESP_ERROR_CHECK(bitbang_nvs_init());
    ESP_LOGI(TAG, "bitBang file server, build %s", bitbang_build_id());

    bitbang_config_t cfg = BITBANG_CONFIG_DEFAULT();
    cfg.on_state = on_state;
    ESP_ERROR_CHECK(bitbang_init(&cfg));             /* returns with an address */

    /* The file server needs the network, and has to be listening before a
     * request can arrive. */
    ESP_ERROR_CHECK(example_mount_storage("/data"));
    ESP_ERROR_CHECK(example_start_file_server("/data"));

    ESP_ERROR_CHECK(bitbang_start(example_file_server_handle));

    while (1) {
        bitbang_log_heap(TAG);
        vTaskDelay(pdMS_TO_TICKS(10000));
    }
}
