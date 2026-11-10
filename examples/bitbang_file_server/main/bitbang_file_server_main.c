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
 * unless BITBANG_HTTPD_DIRECT is off in menuconfig; then they go over
 * loopback to 127.0.0.1:80, for code that calls send() or recv() on the
 * request's socket.
 */

#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "bitbang.h"
#include "bitbang_settings.h"
#include "loopback_bench.h"
#include "file_serving_example_common.h"
#if CONFIG_BITBANG_KVS_DEBUG_LOG
#include "com/amazonaws/kinesis/video/utils/Include.h"   /* LOG_LEVEL_DEBUG */
#include "app_webrtc.h"
#endif

static const char *TAG = "bitbang_file_server";

static void on_state(bitbang_protocol_state_t state, void *user)
{
    (void) user;
    if (state == BITBANG_PROTO_CONNECTED) {
        ESP_LOGI(TAG, "open https://%s/%s#%s", CONFIG_BITBANG_SERVER,
                 bitbang_uid(), bitbang_access_code());
        const char *code = bitbang_protocol_pairing_code();
        if (code && code[0]) {
            ESP_LOGI(TAG, "pairing code %s", code);
        }
    } else if (state == BITBANG_PROTO_DISCONNECTED) {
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
     * a sketch's data. This one keeps only its identity there, so it makes
     * that call. */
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
    ESP_LOGI(TAG, "BitBang file server, build %s", build_id);

    bitbang_config_t cfg = BITBANG_CONFIG_DEFAULT();
    cfg.on_state = on_state;
    ESP_ERROR_CHECK(bitbang_init(&cfg));             /* returns with an address */

    /* The file server needs the network, and has to be listening before a
     * request can arrive. */
    ESP_ERROR_CHECK(example_mount_storage("/data"));
    ESP_ERROR_CHECK(example_start_file_server("/data"));

    /* kvs_webrtc logs two INFO lines per data-channel message. At 115200
     * that is ~15 ms of blocking UART per frame -- measured as a 14.2 ms
     * average gap between frames, which was most of the time a 40 KB image
     * took to send. Pinned so raising the log level on the settings page
     * leaves it quiet. */
#if !CONFIG_BITBANG_KVS_DEBUG_LOG
    bitbang_settings_log_pin("kvs_webrtc", ESP_LOG_WARN);
#endif

    /* The loopback hop measured at boot, with nothing else running; GET
     * /bench repeats it during a session. */
    loopback_bench_run();

#if CONFIG_BITBANG_HTTPD_DIRECT
    ESP_ERROR_CHECK(bitbang_start(example_file_server_handle));
#else
    ESP_ERROR_CHECK(bitbang_start(NULL));            /* loopback to 127.0.0.1:80 */
#endif

#if CONFIG_BITBANG_KVS_DEBUG_LOG
    /* After bitbang_start, which runs app_webrtc_init: init sets the KVS log
     * level itself and discards anything set earlier. */
    app_webrtc_set_log_level(LOG_LEVEL_DEBUG);
    ESP_LOGW(TAG, "KVS debug logging on -- noisy, and it logs from the ICE task");
#endif

    while (1) {
        heap_report();
        vTaskDelay(pdMS_TO_TICKS(10000));
    }
}
