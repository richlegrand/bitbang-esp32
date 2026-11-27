/*
 * The board's flash LED, as a brightness on the Camera tab. A light for the
 * picture, not a status light: that is bb_led's, on the Device tab.
 */
#pragma once

#include "esp_err.h"

#include "board.h"

/* Declares camera.flash for a board with a flash LED (board->flash), and
 * nothing for one without. Between bitbang_init and bitbang_start, like any
 * other registration. */
esp_err_t flash_register(const camera_board_t *board);
