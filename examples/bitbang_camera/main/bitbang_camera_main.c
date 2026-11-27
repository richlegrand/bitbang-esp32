/*
 * A camera you can watch from anywhere: live video, the sensor's controls on
 * the settings page, the device's log, and firmware updates, all over BitBang.
 *
 * bitbang_init brings up NVS, identity and Wi-Fi. camera_server.c is an
 * ordinary esp_http_server camera server that registers the "cam" stream;
 * camera_settings.c puts the sensor's controls in a settings table; flash.c
 * adds the flash LED's brightness on a board that has one; audio_stream.c
 * adds the microphone when it is turned on in menuconfig.
 * bitbang_start connects and serves.
 *
 * Updates arrive through the device's firmware update page. An image that came
 * that way boots on probation and is accepted only once it registers with the
 * server; one that has not within ten minutes restarts, and the bootloader
 * rolls back to the previous image (see watch_probation below).
 */

#include <string.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "esp_ota_ops.h"
#include "esp_app_desc.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "soc/soc_caps.h"
#if SOC_TEMP_SENSOR_SUPPORTED
#include "driver/temperature_sensor.h"
#endif
#include "bitbang.h"
#include "bitbang_settings.h"
#include "bitbang_console.h"

#include "board.h"
#include "camera_server.h"
#include "camera_settings.h"
#include "flash.h"
#include "audio_stream.h"

static const char *TAG = "bitbang_camera";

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

static void on_state(bitbang_state_t state, void *user)
{
    (void) user;
    switch (state) {
    case BITBANG_STATE_CONNECTING:
        ESP_LOGI(TAG, "signaling: connecting");
        break;

    case BITBANG_STATE_CONNECTED: {
        /* The URL is the library's to print, in a box. */
        ESP_LOGI(TAG, "signaling: registered");
        /* Here, and nowhere earlier. See mark_running_image_valid. */
        mark_running_image_valid();
        break;
    }
    case BITBANG_STATE_DISCONNECTED:
        ESP_LOGW(TAG, "signaling: disconnected");
        break;
    }
}

/* -- the board --
 *
 * Which board this is decides the camera's pins and the microphone, and it is
 * a setting, camera.board, so one image serves every board of its chip: the
 * web installer stores it from the board picked by its photo, and the Camera
 * tab can change it. Read here and handed to the camera and the microphone,
 * which know nothing about settings (board.h).
 *
 * The camera starts before its settings register, and they register after
 * BitBang's own, which keeps the tabs in their order; so the stored value is
 * read directly, and the setting is declared later, for the page. */

#define BOARD_KEY "camera.board"

/* With nothing stored, or nothing this image knows: menuconfig's choice. */
#if CONFIG_BITBANG_CAMERA_MODEL_ESP32S3_EYE
#define BUILD_BOARD "s3-eye"
#elif CONFIG_BITBANG_CAMERA_MODEL_ESP32S3_CAM
#define BUILD_BOARD "s3-cam"
#elif CONFIG_BITBANG_CAMERA_MODEL_XIAO_ESP32S3
#define BUILD_BOARD "xiao-s3"
#elif CONFIG_BITBANG_CAMERA_MODEL_AI_THINKER
#define BUILD_BOARD "ai-thinker"
#elif CONFIG_BITBANG_CAMERA_MODEL_WROVER_KIT
#define BUILD_BOARD "wrover-kit"
#else
#define BUILD_BOARD "custom"
#endif

static const camera_board_t *s_board;        /* what the camera started on */
static const camera_board_t *s_board_next;   /* the setting: from the next boot */

static const camera_board_t *choose_board(void)
{
    char stored[32];
    const camera_board_t *b = NULL;
    if (bitbang_settings_stored(BOARD_KEY, stored, sizeof(stored))) {
        b = camera_board_find(stored);
        if (b == NULL) {
            ESP_LOGW(TAG, "%s \"%s\" isn't a board this image knows; using the build's",
                     BOARD_KEY, stored);
        }
    }
    if (b == NULL) {
        b = camera_board_find(BUILD_BOARD);
    }
    if (b == NULL) {
        /* menuconfig chose a board of another chip. The first of this chip's
         * is the best guess, and worth saying so. */
        b = camera_board_find(camera_board_ids()[0]);
        ESP_LOGE(TAG, "the build's board \"%s\" isn't one for this chip; using \"%s\"",
                 BUILD_BOARD, b->id);
    }
    s_board = s_board_next = b;
    return b;
}

static const char *board_get(void)
{
    return s_board_next->id;
}

static esp_err_t board_set(const char *v, char *err, size_t n)
{
    const camera_board_t *b = camera_board_find(v);
    if (b == NULL) {
        snprintf(err, n, "not a board this image knows");
        return ESP_ERR_INVALID_ARG;
    }
    s_board_next = b;
    if (b != s_board) {
        ESP_LOGW(TAG, "%s: %s from the next restart", BOARD_KEY, b->name);
    }
    return ESP_OK;
}

/* Not const: the choices are this chip's boards, filled in at registration. */
static bitbang_setting_t BOARD_SETTING[] = {
    {
        .key = BOARD_KEY, .type = BITBANG_SETTING_ENUM, .group = "Camera",
        .section = "Board", .name = "Board",
        .hint = "Which board this is: where its camera and microphone are "
                "wired. Takes effect at the next restart",
        .defval = BUILD_BOARD, .config = true,
        .get_str = board_get, .set_str = board_set,
    },
};

static esp_err_t board_setting_register(void)
{
    BOARD_SETTING[0].choices = camera_board_ids();
    return bitbang_settings_register_component(BOARD_SETTING,
                                               sizeof(BOARD_SETTING) / sizeof(BOARD_SETTING[0]),
                                               BITBANG_SETTINGS_INIT_AS_FOUND);
}

/* Internal DRAM and PSRAM, current free and lowest ever seen. */
#if SOC_TEMP_SENSOR_SUPPORTED
/* The chip's own temperature, on the same line as memory. It reads the die,
 * not the board or the camera, and is only as accurate as the factory offset
 * the driver takes from eFuse (it logs "Calibration failed" when a chip has
 * none), so read it as a trend over a run rather than an absolute number. It
 * is here because a XIAO streaming for an hour started losing frames at the
 * sensor and on the radio, and heat was the leading suspect with nothing to
 * measure it. Range 20-100 C: a board that is streaming is warm. */
static temperature_sensor_handle_t s_tsens;

static void tsens_start(void)
{
    temperature_sensor_config_t cfg = TEMPERATURE_SENSOR_CONFIG_DEFAULT(20, 100);
    if (temperature_sensor_install(&cfg, &s_tsens) != ESP_OK ||
        temperature_sensor_enable(s_tsens) != ESP_OK) {
        ESP_LOGW(TAG, "no chip temperature: the sensor did not start");
        s_tsens = NULL;
    }
}
#endif

static void heap_report(const char *tag)
{
    size_t i_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t i_min  = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
    size_t i_tot  = heap_caps_get_total_size(MALLOC_CAP_INTERNAL);
    size_t p_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    size_t p_min  = heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM);
    size_t p_tot  = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);

    char temp[24] = "";
#if SOC_TEMP_SENSOR_SUPPORTED
    float c;
    if (s_tsens != NULL && temperature_sensor_get_celsius(s_tsens, &c) == ESP_OK) {
        snprintf(temp, sizeof(temp), " | chip %.1f C", c);
    }
#endif

    ESP_LOGI(TAG, "%s: internal %u/%u free (low %u) | psram %u/%u free (low %u)%s",
             tag,
             (unsigned) i_free, (unsigned) i_tot, (unsigned) i_min,
             (unsigned) p_free, (unsigned) p_tot, (unsigned) p_min, temp);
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
#if SOC_TEMP_SENSOR_SUPPORTED
    tsens_start();
#endif

    /* Early, so the clock on a bad update starts before anything that could
     * hang. Arms nothing unless this image arrived by OTA and is unaccepted. */
    watch_probation();

    bitbang_config_t cfg = BITBANG_CONFIG_DEFAULT();
    cfg.on_state       = on_state;      /* to know when it registers */
    cfg.on_message     = on_message;

    /* nvs, identity, and the network. Returns with an address. */
    ESP_ERROR_CHECK(bitbang_init(&cfg));

    /* Which board: after bitbang_init, which brought up NVS -- and which, on
     * a device being set up, waited while the installer stored the board. */
    const camera_board_t *board = choose_board();

    /* This sketch's own server and camera. After bitbang_init, because
     * esp_http_server needs lwIP and lwIP came up in there; before
     * bitbang_start, because the bridge injects into this handle. */
    ESP_ERROR_CHECK(camera_server_start(board));

    /* Between init and start: a channel reaches the SDP only in the
     * pre-offer window, and bitbang_start is where the offer is made. The
     * microphone registers nothing on a board without one. */
    ESP_ERROR_CHECK(camera_server_register_streams());
    ESP_ERROR_CHECK(audio_stream_register_stream(board));

    /* The sensor's controls, as a table the settings page renders. After
     * camera_server_start, because the getters read the driver's status. */
    ESP_ERROR_CHECK(camera_settings_register());

    /* The flash LED, on the same tab, on a board that has one. After
     * camera_server_start, which took its own LEDC timer for XCLK. */
    ESP_ERROR_CHECK(flash_register(board));

    /* The board, on the same tab, below the sensor's controls. */
    ESP_ERROR_CHECK(board_setting_register());

    /* Declares the streams, connects, and starts serving. The handle makes
     * it inject straight into the server above. bitbang_start also holds
     * kvs_webrtc's log lines to WARN, which on a 115200 console was most of
     * the gap between frames; BitBang > Diagnostics in menuconfig turns
     * them, and the SDK's debug log, back on. */
    ESP_ERROR_CHECK(bitbang_start(camera_server_handle));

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
