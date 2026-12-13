/*
 * The board's screen, if it has one: what the camera shows on it (display.c).
 *
 *   setting up Wi-Fi   a Wi-Fi QR code for the setup access point
 *   connecting         "Connecting..."
 *   online             the share link as a QR code, "Scan to watch"
 *   connected to       the same, captioned with how many: "2 connected"
 *
 * White text on black, and each QR code black on a white tile of its own,
 * since not every scanner reads one inverted.
 *
 * Everything here is the example's. bitBang only supplies QR codes as data
 * (bitbang_qr_encode), so an app that wants the screen for something else
 * replaces this file and keeps the rest.
 *
 * The state calls are safe from any task, and before display_init: they only
 * record what to show, and a task of display.c's draws it.
 */
#pragma once

#include "esp_err.h"
#include "board.h"

/* Brings up the board's screen and shows the current state.
 * ESP_ERR_NOT_SUPPORTED, and nothing done, for a board without a screen or
 * with BITBANG_CAMERA_SCREEN off. */
esp_err_t display_init(const camera_board_t *board);

/* Provisioning: the access point to join, and its password (NULL or "" for
 * an open one), as a QR code a phone's camera offers to join. */
void display_wifi(const char *ap_ssid, const char *ap_password);

/* Getting online, or back online. */
void display_connecting(void);

/* Registered: the share link. */
void display_link(void);
