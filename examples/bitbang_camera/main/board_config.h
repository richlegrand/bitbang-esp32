/*
 * Camera pin maps, selected in menuconfig under "BitBang camera".
 *
 * Four boards and a custom option, rather than the seventeen arduino-esp32
 * lists. The device compatibility page's rule applies here too: an entry means
 * someone ran it, not that someone typed it in. Custom covers everything else
 * honestly.
 *
 * Pin data for AI-Thinker, XIAO and WROVER-KIT comes from
 * espressif/esp32-camera, examples/camera_example/main/camera_pinout.h
 * (Apache-2.0). The S3-EYE map is the one this example has been running on.
 * The AI-Thinker numbers were checked against arduino-esp32's camera_pins.h
 * and agree on all sixteen pins.
 *
 * Symbol names follow arduino-esp32 (CAMERA_MODEL_*, Y2..Y9_GPIO_NUM) because
 * that is the spelling every ESP32-CAM tutorial uses, and a sketch ported here
 * should not have to learn a second one.
 */
#ifndef BOARD_CONFIG_H
#define BOARD_CONFIG_H

#if defined(CONFIG_BITBANG_CAMERA_MODEL_ESP32S3_EYE)
#define CAMERA_MODEL_ESP32S3_EYE
#elif defined(CONFIG_BITBANG_CAMERA_MODEL_AI_THINKER)
#define CAMERA_MODEL_AI_THINKER
#elif defined(CONFIG_BITBANG_CAMERA_MODEL_XIAO_ESP32S3)
#define CAMERA_MODEL_XIAO_ESP32S3
#elif defined(CONFIG_BITBANG_CAMERA_MODEL_WROVER_KIT)
#define CAMERA_MODEL_WROVER_KIT
#elif defined(CONFIG_BITBANG_CAMERA_MODEL_CUSTOM)
#define CAMERA_MODEL_CUSTOM
#endif

#if defined(CAMERA_MODEL_ESP32S3_EYE)
/* ESP32-S3-EYE. Hardware-verified: this is the board the example was
 * developed on. */
#define PWDN_GPIO_NUM  -1
#define RESET_GPIO_NUM -1
#define XCLK_GPIO_NUM  15
#define SIOD_GPIO_NUM   4
#define SIOC_GPIO_NUM   5
#define Y9_GPIO_NUM    16
#define Y8_GPIO_NUM    17
#define Y7_GPIO_NUM    18
#define Y6_GPIO_NUM    12
#define Y5_GPIO_NUM    10
#define Y4_GPIO_NUM     8
#define Y3_GPIO_NUM     9
#define Y2_GPIO_NUM    11
#define VSYNC_GPIO_NUM  6
#define HREF_GPIO_NUM   7
#define PCLK_GPIO_NUM  13

/* The onboard MEMS microphone, taken from Espressif's own board support
 * package (esp-bsp, bsp/esp32_s3_eye/include/bsp/esp32_s3_eye.h), which is
 * the only place this board's schematic is written down as code.
 *
 * Standard I2S, not PDM. Three wires with a word select line, and esp-bsp
 * configures it with i2s_std_config_t and Philips slots. Reaching for
 * i2s_pdm_rx_config_t instead yields a channel that initializes cleanly and
 * returns silence, which looks exactly like a dead microphone.
 *
 * No conflict with the camera on this part: esp32-camera drives LCD_CAM on
 * the S3, so I2S0 is free. That is not true on the original ESP32, where the
 * camera driver does use I2S0. */
#define MIC_I2S_BCLK_GPIO  41
#define MIC_I2S_WS_GPIO    42
#define MIC_I2S_DIN_GPIO    2

#elif defined(CAMERA_MODEL_AI_THINKER)
/* AI-Thinker ESP32-CAM. The one most people have. GPIO 4 is the flash LED and
 * GPIO 33 the small red one; 4 is shared with the SD card in 4-bit mode. */
#define PWDN_GPIO_NUM  32
#define RESET_GPIO_NUM -1
#define XCLK_GPIO_NUM   0
#define SIOD_GPIO_NUM  26
#define SIOC_GPIO_NUM  27
#define Y9_GPIO_NUM    35
#define Y8_GPIO_NUM    34
#define Y7_GPIO_NUM    39
#define Y6_GPIO_NUM    36
#define Y5_GPIO_NUM    21
#define Y4_GPIO_NUM    19
#define Y3_GPIO_NUM    18
#define Y2_GPIO_NUM     5
#define VSYNC_GPIO_NUM 25
#define HREF_GPIO_NUM  23
#define PCLK_GPIO_NUM  22
#define LED_GPIO_NUM    4

#elif defined(CAMERA_MODEL_XIAO_ESP32S3)
/* Seeed Studio XIAO ESP32S3 Sense. */
#define PWDN_GPIO_NUM  -1
#define RESET_GPIO_NUM -1
#define XCLK_GPIO_NUM  10
#define SIOD_GPIO_NUM  40
#define SIOC_GPIO_NUM  39
#define Y9_GPIO_NUM    48
#define Y8_GPIO_NUM    11
#define Y7_GPIO_NUM    12
#define Y6_GPIO_NUM    14
#define Y5_GPIO_NUM    16
#define Y4_GPIO_NUM    18
#define Y3_GPIO_NUM    17
#define Y2_GPIO_NUM    15
#define VSYNC_GPIO_NUM 38
#define HREF_GPIO_NUM  47
#define PCLK_GPIO_NUM  13

/* The Sense board's microphone is PDM: a clock and a data line, no word
 * select. Seeed's own examples open it with I2S.setPinsPdmRx(42, 41), clock
 * first. Neither pin is the camera's. */
#define MIC_PDM_CLK_GPIO   42
#define MIC_PDM_DIN_GPIO   41

#elif defined(CAMERA_MODEL_WROVER_KIT)
/* ESP-WROVER-KIT with the camera daughterboard. */
#define PWDN_GPIO_NUM  -1
#define RESET_GPIO_NUM -1
#define XCLK_GPIO_NUM  21
#define SIOD_GPIO_NUM  26
#define SIOC_GPIO_NUM  27
#define Y9_GPIO_NUM    35
#define Y8_GPIO_NUM    34
#define Y7_GPIO_NUM    39
#define Y6_GPIO_NUM    36
#define Y5_GPIO_NUM    19
#define Y4_GPIO_NUM    18
#define Y3_GPIO_NUM     5
#define Y2_GPIO_NUM     4
#define VSYNC_GPIO_NUM 25
#define HREF_GPIO_NUM  23
#define PCLK_GPIO_NUM  22

#elif defined(CAMERA_MODEL_CUSTOM)
/* Pins entered in menuconfig. Nothing here has been run by us -- if it works,
 * the compatibility page wants to hear about it. */
#define PWDN_GPIO_NUM  CONFIG_BITBANG_CAMERA_PIN_PWDN
#define RESET_GPIO_NUM CONFIG_BITBANG_CAMERA_PIN_RESET
#define XCLK_GPIO_NUM  CONFIG_BITBANG_CAMERA_PIN_XCLK
#define SIOD_GPIO_NUM  CONFIG_BITBANG_CAMERA_PIN_SIOD
#define SIOC_GPIO_NUM  CONFIG_BITBANG_CAMERA_PIN_SIOC
#define Y9_GPIO_NUM    CONFIG_BITBANG_CAMERA_PIN_D7
#define Y8_GPIO_NUM    CONFIG_BITBANG_CAMERA_PIN_D6
#define Y7_GPIO_NUM    CONFIG_BITBANG_CAMERA_PIN_D5
#define Y6_GPIO_NUM    CONFIG_BITBANG_CAMERA_PIN_D4
#define Y5_GPIO_NUM    CONFIG_BITBANG_CAMERA_PIN_D3
#define Y4_GPIO_NUM    CONFIG_BITBANG_CAMERA_PIN_D2
#define Y3_GPIO_NUM    CONFIG_BITBANG_CAMERA_PIN_D1
#define Y2_GPIO_NUM    CONFIG_BITBANG_CAMERA_PIN_D0
#define VSYNC_GPIO_NUM CONFIG_BITBANG_CAMERA_PIN_VSYNC
#define HREF_GPIO_NUM  CONFIG_BITBANG_CAMERA_PIN_HREF
#define PCLK_GPIO_NUM  CONFIG_BITBANG_CAMERA_PIN_PCLK

#else
#error "No camera model selected. Run idf.py menuconfig -> BitBang camera."
#endif

#endif /* BOARD_CONFIG_H */
