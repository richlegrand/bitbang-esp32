#pragma once
#include "esp_err.h"
#include "esp_http_server.h"
#include "board.h"

/* Bring up the camera on `board`'s pins and start an ordinary esp_http_server
 * on 127.0.0.1:80. Nothing here knows about BitBang, or where the board was
 * chosen. */
esp_err_t camera_server_start(const camera_board_t *board);

/* The running instance, so the bridge can inject requests straight into it
 * rather than going through a loopback socket. Valid after start. */
extern httpd_handle_t camera_server_handle;

/* Register this presentation's streams -- video here, audio through
 * audio_stream. Between bitbang_init and bitbang_start, which is where they
 * get declared: a channel reaches the SDP only in the pre-offer window, and a
 * browser may connect as soon as signaling is up. */
esp_err_t camera_server_register_streams(void);
