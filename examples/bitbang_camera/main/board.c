/*
 * The boards this example knows, as a table chosen from at boot. See board.h.
 *
 * Only this chip's boards are compiled in: the camera's pins are GPIO numbers,
 * and an ESP32-CAM's 35 to 39 don't exist on an S3. An entry means someone ran
 * it, not that someone typed it in (the device compatibility page's rule);
 * anything else is Custom, with pins from menuconfig.
 *
 * Pin data for AI-Thinker, XIAO and WROVER-KIT comes from espressif/esp32-camera,
 * examples/camera_example/main/camera_pinout.h (Apache-2.0). The S3-EYE map is
 * the one this example was developed on. The AI-Thinker numbers were checked
 * against arduino-esp32's camera_pins.h and agree on all sixteen pins.
 *
 * Choosing is never guessing. A camera answers on SCCB only with XCLK running,
 * so trying a map drives a clock onto pins that on another board are camera
 * data lines or someone's own circuit (the S3-EYE's XCLK, GPIO 15, is the
 * XIAO's D0; the S3-EYE's SCCB pins are header pins on the XIAO). The installer
 * asks which board it is, by its photo, and stores the answer as camera.board,
 * which app_main reads.
 */
#include <stddef.h>
#include <string.h>

#include "sdkconfig.h"

#include "board.h"

static const camera_board_t BOARDS[] = {
#if CONFIG_IDF_TARGET_ESP32S3
    {
        /* ESP32-S3-EYE. The onboard microphone is from Espressif's own board
         * support package (esp-bsp, bsp/esp32_s3_eye/include/bsp/esp32_s3_eye.h),
         * the only place this board's schematic is written down as code.
         *
         * Standard I2S, not PDM: three wires with a word select line, and
         * esp-bsp configures it with i2s_std_config_t and Philips slots.
         * Opened as PDM it initializes cleanly and returns silence, which looks
         * exactly like a dead microphone. No conflict with the camera: on the
         * S3 esp32-camera drives LCD_CAM, so I2S0 is free. */
        .id = "s3-eye", .name = "ESP32-S3-EYE",
        .pwdn = -1, .reset = -1, .xclk = 15, .sda = 4, .scl = 5,
        .d = { 11, 9, 8, 10, 12, 18, 17, 16 },
        .vsync = 6, .href = 7, .pclk = 13,
        .mic = MIC_I2S, .mic_clk = 41, .mic_ws = 42, .mic_din = 2,
        .flash = -1,
    },
    {
        /* Generic "ESP32-S3-CAM" boards that copy Freenove's ESP32-S3 WROOM
         * CAM. Their camera pins are the S3-EYE's -- Espressif's arduino-esp32
         * camera_pins.h uses the S3-EYE entry for the Freenove board -- and
         * they have no microphone: GPIO 41 and 42, the S3-EYE's microphone
         * clocks, are free pins here that may be wired to something else. */
        .id = "s3-cam", .name = "ESP32-S3-CAM (Freenove-style)",
        .pwdn = -1, .reset = -1, .xclk = 15, .sda = 4, .scl = 5,
        .d = { 11, 9, 8, 10, 12, 18, 17, 16 },
        .vsync = 6, .href = 7, .pclk = 13,
        .mic = MIC_NONE, .mic_clk = -1, .mic_ws = -1, .mic_din = -1,
        .flash = -1,
    },
    {
        /* Seeed Studio XIAO ESP32S3 Sense. The Sense board's microphone is PDM:
         * Seeed's own examples open it with I2S.setPinsPdmRx(42, 41), clock
         * first. Neither pin is the camera's. */
        .id = "xiao-s3", .name = "Seeed Studio XIAO ESP32S3 Sense",
        .pwdn = -1, .reset = -1, .xclk = 10, .sda = 40, .scl = 39,
        .d = { 15, 17, 18, 16, 14, 12, 11, 48 },
        .vsync = 38, .href = 47, .pclk = 13,
        .mic = MIC_PDM, .mic_clk = 42, .mic_ws = -1, .mic_din = 41,
        .flash = -1,
    },
#elif CONFIG_IDF_TARGET_ESP32
    {
        /* AI-Thinker ESP32-CAM. The one most people have. GPIO 4 is the flash
         * LED and GPIO 33 the small red one; 4 is shared with the SD card in
         * 4-bit mode. No microphone; and on this chip the camera driver uses
         * I2S0 itself. */
        .id = "ai-thinker", .name = "AI-Thinker ESP32-CAM",
        .pwdn = 32, .reset = -1, .xclk = 0, .sda = 26, .scl = 27,
        .d = { 5, 18, 19, 21, 36, 39, 34, 35 },
        .vsync = 25, .href = 23, .pclk = 22,
        .mic = MIC_NONE, .mic_clk = -1, .mic_ws = -1, .mic_din = -1,
        .flash = 4,
    },
    {
        /* ESP-WROVER-KIT with the camera daughterboard. */
        .id = "wrover-kit", .name = "ESP-WROVER-KIT",
        .pwdn = -1, .reset = -1, .xclk = 21, .sda = 26, .scl = 27,
        .d = { 4, 5, 18, 19, 36, 39, 34, 35 },
        .vsync = 25, .href = 23, .pclk = 22,
        .mic = MIC_NONE, .mic_clk = -1, .mic_ws = -1, .mic_din = -1,
        .flash = -1,
    },
#endif
#if CONFIG_BITBANG_CAMERA_MODEL_CUSTOM
    {
        /* Pins entered in menuconfig. Nothing here has been run by us -- if it
         * works, the compatibility page wants to hear about it. */
        .id = "custom", .name = "Custom pins (menuconfig)",
        .pwdn = CONFIG_BITBANG_CAMERA_PIN_PWDN, .reset = CONFIG_BITBANG_CAMERA_PIN_RESET,
        .xclk = CONFIG_BITBANG_CAMERA_PIN_XCLK,
        .sda = CONFIG_BITBANG_CAMERA_PIN_SIOD, .scl = CONFIG_BITBANG_CAMERA_PIN_SIOC,
        .d = { CONFIG_BITBANG_CAMERA_PIN_D0, CONFIG_BITBANG_CAMERA_PIN_D1,
               CONFIG_BITBANG_CAMERA_PIN_D2, CONFIG_BITBANG_CAMERA_PIN_D3,
               CONFIG_BITBANG_CAMERA_PIN_D4, CONFIG_BITBANG_CAMERA_PIN_D5,
               CONFIG_BITBANG_CAMERA_PIN_D6, CONFIG_BITBANG_CAMERA_PIN_D7 },
        .vsync = CONFIG_BITBANG_CAMERA_PIN_VSYNC, .href = CONFIG_BITBANG_CAMERA_PIN_HREF,
        .pclk = CONFIG_BITBANG_CAMERA_PIN_PCLK,
        .mic = MIC_NONE, .mic_clk = -1, .mic_ws = -1, .mic_din = -1,
        .flash = -1,
    },
#endif
};
#define NBOARDS (sizeof(BOARDS) / sizeof(BOARDS[0]))

const camera_board_t *camera_board_find(const char *id)
{
    for (size_t i = 0; id != NULL && i < NBOARDS; i++) {
        if (strcmp(BOARDS[i].id, id) == 0) {
            return &BOARDS[i];
        }
    }
    return NULL;
}

const char *const *camera_board_ids(void)
{
    static const char *ids[NBOARDS + 1];
    for (size_t i = 0; i < NBOARDS; i++) {
        ids[i] = BOARDS[i].id;
    }
    ids[NBOARDS] = NULL;
    return ids;
}
