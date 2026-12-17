/*
 * The board this image is built for: its camera pins, microphone, flash LED
 * and screen, as data (board.c). Chosen at build time, in menuconfig
 * (bitBang camera > Board, after idf.py set-target), so an image knows its
 * board from the first instruction and carries nothing for any other. The
 * camera server, the microphone and the screen are each handed it, and know
 * nothing of how it was chosen.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    MIC_NONE,
    MIC_I2S,        /* standard I2S: bit clock, word select, data (the S3-EYE) */
    MIC_PDM,        /* PDM: clock and data, no word select (the XIAO Sense) */
} mic_kind_t;

/* A screen. One driver so far; a board with another (the ILI9341 on the
 * ESP32-S3-BOX, the GC9A01 on the XIAO's round display) adds a kind here, a
 * case in display.c, and itself to BITBANG_CAMERA_BOARD_HAS_SCREEN. */
typedef enum {
    LCD_NONE,
    LCD_ST7789,     /* SPI, as on the ESP32-S3-EYE */
} lcd_kind_t;

typedef struct {
    lcd_kind_t kind;
    int8_t sclk, mosi, dc, cs;
    int8_t rst;             /* -1 for none */
    int8_t backlight;       /* -1 for none */
    bool backlight_low;     /* lit when the backlight pin is low */
    bool invert;            /* the panel's colors come out inverted */
    uint16_t width, height;
    uint32_t pclk_hz;
} camera_lcd_t;

typedef struct {
    const char *name;       /* for a person, and the boot log */
    int8_t pwdn, reset, xclk, sda, scl;
    int8_t d[8];            /* D0..D7, which arduino-esp32 calls Y2..Y9 */
    int8_t vsync, href, pclk;
    mic_kind_t mic;
    int8_t mic_clk;         /* I2S bit clock, or PDM clock */
    int8_t mic_ws;          /* I2S word select; -1 for PDM */
    int8_t mic_din;
    /* The flash LED, a light for the picture, driven high to light; -1 for
     * none. Every board sets it: one left out would be 0, which is a camera
     * pin (the AI-Thinker's XCLK). */
    int8_t flash;
    /* The screen. Left out, it is LCD_NONE. */
    camera_lcd_t lcd;
} camera_board_t;

extern const camera_board_t camera_board;
