#pragma once
#include "esp_err.h"

/* Bring up the camera and start an ordinary esp_http_server on 127.0.0.1:80.
 * Nothing here knows about BitBang. */
esp_err_t camera_server_start(void);
