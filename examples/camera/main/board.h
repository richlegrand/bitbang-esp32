/*
 * The boards this camera knows: each one's camera pins and microphone, as
 * data. Nothing here knows where the choice comes from -- a setting, the
 * build, a test -- which is app_main's business; the camera server and the
 * microphone are handed the board to use (bitbang-docs web-installer.md,
 * *Board profile*).
 */
#pragma once

#include <stdint.h>

typedef enum {
    MIC_NONE,
    MIC_I2S,        /* standard I2S: bit clock, word select, data (the S3-EYE) */
    MIC_PDM,        /* PDM: clock and data, no word select (the XIAO Sense) */
} mic_kind_t;

typedef struct {
    const char *id;         /* "s3-eye", "xiao-s3", ...: what camera.board holds */
    const char *name;       /* for a person */
    int8_t pwdn, reset, xclk, sda, scl;
    int8_t d[8];            /* D0..D7, which arduino-esp32 calls Y2..Y9 */
    int8_t vsync, href, pclk;
    mic_kind_t mic;
    int8_t mic_clk;         /* I2S bit clock, or PDM clock */
    int8_t mic_ws;          /* I2S word select; -1 for PDM */
    int8_t mic_din;
    /* The flash LED, a light for the picture, driven high to light; -1 for
     * none. Every entry sets it: one left out would be 0, which is a camera
     * pin (the AI-Thinker's XCLK). */
    int8_t flash;
} camera_board_t;

/* The board with this id, among this chip's; NULL if there is none. */
const camera_board_t *camera_board_find(const char *id);

/* This chip's boards' ids, NULL-terminated: a setting's choices. */
const char *const *camera_board_ids(void);
