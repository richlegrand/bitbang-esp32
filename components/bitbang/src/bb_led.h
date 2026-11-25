/*
 * The board's LED on the Device tab (bb_led.c). Not public: the settings are
 * the interface.
 */
#pragma once

#include "esp_err.h"

/* Declare led.pin, led.active_low and led.on, and take the pin: the stored one,
 * else the build's (BITBANG_LED_GPIO). Called from bitbang_start with the
 * other builtins. */
esp_err_t bb_led_register_settings(void);
