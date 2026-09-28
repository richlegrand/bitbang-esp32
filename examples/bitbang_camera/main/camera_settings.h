#ifndef CAMERA_SETTINGS_H
#define CAMERA_SETTINGS_H

#include "esp_err.h"

/* Declare the sensor's controls as a settings table.
 *
 * Call after the camera is initialized -- the getters read the driver's status
 * and a declaration is built the first time a page asks -- and between
 * bitbang_init and bitbang_start, like any other registration. */
esp_err_t camera_settings_register(void);

#endif /* CAMERA_SETTINGS_H */
