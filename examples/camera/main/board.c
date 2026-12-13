/*
 * The board this image is for (board.h), one of these, by the Kconfig choice
 * that boards/<id>.defaults sets. A board here means someone ran it, not that
 * someone typed it in (the device compatibility page's rule); anything else
 * is Custom, with pins from menuconfig.
 *
 * Pin data for AI-Thinker, XIAO and WROVER-KIT comes from espressif/esp32-camera,
 * examples/camera_example/main/camera_pinout.h (Apache-2.0). The S3-EYE map is
 * the one this example was developed on. The AI-Thinker numbers were checked
 * against arduino-esp32's camera_pins.h and agree on all sixteen pins.
 *
 * Fixed at build time because a board can't be told from another safely at
 * run time: a camera answers on SCCB only with XCLK running, so trying a map
 * drives a clock onto pins that on another board are camera data lines or
 * someone's own circuit (the S3-EYE's XCLK, GPIO 15, is the XIAO's D0), and a
 * screen's pins on one board are camera pins on the next (the S3-EYE's LCD
 * uses 47 and 48, the XIAO's HREF and D7).
 */
#include "sdkconfig.h"

#include "board.h"

#if CONFIG_BITBANG_CAMERA_BOARD_ESP32S3_EYE
/* ESP32-S3-EYE. The onboard microphone is from Espressif's own board
 * support package (esp-bsp, bsp/esp32_s3_eye/include/bsp/esp32_s3_eye.h),
 * the only place this board's schematic is written down as code.
 *
 * Standard I2S, not PDM: three wires with a word select line, and
 * esp-bsp configures it with i2s_std_config_t and Philips slots.
 * Opened as PDM it initializes cleanly and returns silence, which looks
 * exactly like a dead microphone. No conflict with the camera: on the
 * S3 esp32-camera drives LCD_CAM, so I2S0 is free. */
const camera_board_t camera_board = {
    .name = "ESP32-S3-EYE",
    .pwdn = -1, .reset = -1, .xclk = 15, .sda = 4, .scl = 5,
    .d = { 11, 9, 8, 10, 12, 18, 17, 16 },
    .vsync = 6, .href = 7, .pclk = 13,
    .mic = MIC_I2S, .mic_clk = 41, .mic_ws = 42, .mic_din = 2,
    .flash = -1,
    /* The 1.3" ST7789, 240x240, from the same board support package
     * (esp32_s3_eye.h and bsp_display.c): SPI on 21 and 47, DC 43, CS 44
     * (UART0's pins, free with the console on USB), no reset, colors
     * inverted, and a backlight on 48 that lights when the pin is low.
     * 40 MHz rather than the BSP's 80, which the panel takes but which
     * buys nothing for a picture drawn a handful of times. */
    .lcd = { .kind = LCD_ST7789, .sclk = 21, .mosi = 47, .dc = 43, .cs = 44,
             .rst = -1, .backlight = 48, .backlight_low = true,
             .invert = true, .width = 240, .height = 240,
             .pclk_hz = 40 * 1000 * 1000 },
};

#elif CONFIG_BITBANG_CAMERA_BOARD_ESP32S3_CAM
/* Generic "ESP32-S3-CAM" boards that copy Freenove's ESP32-S3 WROOM
 * CAM. Their camera pins are the S3-EYE's -- Espressif's arduino-esp32
 * camera_pins.h uses the S3-EYE entry for the Freenove board -- and
 * they have no microphone: GPIO 41 and 42, the S3-EYE's microphone
 * clocks, are free pins here that may be wired to something else. */
const camera_board_t camera_board = {
    .name = "ESP32-S3-CAM (Freenove-style)",
    .pwdn = -1, .reset = -1, .xclk = 15, .sda = 4, .scl = 5,
    .d = { 11, 9, 8, 10, 12, 18, 17, 16 },
    .vsync = 6, .href = 7, .pclk = 13,
    .mic = MIC_NONE, .mic_clk = -1, .mic_ws = -1, .mic_din = -1,
    .flash = -1,
};

#elif CONFIG_BITBANG_CAMERA_BOARD_XIAO_ESP32S3_SENSE
/* Seeed Studio XIAO ESP32S3 Sense. The Sense board's microphone is PDM:
 * Seeed's own examples open it with I2S.setPinsPdmRx(42, 41), clock
 * first. Neither pin is the camera's. */
const camera_board_t camera_board = {
    .name = "Seeed Studio XIAO ESP32S3 Sense",
    .pwdn = -1, .reset = -1, .xclk = 10, .sda = 40, .scl = 39,
    .d = { 15, 17, 18, 16, 14, 12, 11, 48 },
    .vsync = 38, .href = 47, .pclk = 13,
    .mic = MIC_PDM, .mic_clk = 42, .mic_ws = -1, .mic_din = 41,
    .flash = -1,
};

#elif CONFIG_BITBANG_CAMERA_BOARD_ESP32_CAM_AI_THINKER
/* AI-Thinker ESP32-CAM. The one most people have. GPIO 4 is the flash
 * LED and GPIO 33 the small red one; 4 is shared with the SD card in
 * 4-bit mode. No microphone; and on this chip the camera driver uses
 * I2S0 itself. */
const camera_board_t camera_board = {
    .name = "AI-Thinker ESP32-CAM",
    .pwdn = 32, .reset = -1, .xclk = 0, .sda = 26, .scl = 27,
    .d = { 5, 18, 19, 21, 36, 39, 34, 35 },
    .vsync = 25, .href = 23, .pclk = 22,
    .mic = MIC_NONE, .mic_clk = -1, .mic_ws = -1, .mic_din = -1,
    .flash = 4,
};

#elif CONFIG_BITBANG_CAMERA_BOARD_ESP32_WROVER_KIT
/* ESP-WROVER-KIT with the camera daughterboard. */
const camera_board_t camera_board = {
    .name = "ESP-WROVER-KIT",
    .pwdn = -1, .reset = -1, .xclk = 21, .sda = 26, .scl = 27,
    .d = { 4, 5, 18, 19, 36, 39, 34, 35 },
    .vsync = 25, .href = 23, .pclk = 22,
    .mic = MIC_NONE, .mic_clk = -1, .mic_ws = -1, .mic_din = -1,
    .flash = -1,
};

#elif CONFIG_BITBANG_CAMERA_BOARD_CUSTOM
/* Pins entered in menuconfig. Nothing here has been run by us -- if it
 * works, the compatibility page wants to hear about it. */
const camera_board_t camera_board = {
    .name = "Custom pins (menuconfig)",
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
};

#else
#error "no camera board chosen: build with -D BITBANG_BOARD=<id> (README.md, Boards)"
#endif
