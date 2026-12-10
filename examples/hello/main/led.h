/*
 * The board's LED, as settings on the Hello tab (led.c): its pin, which way
 * round it lights, open drain, and a switch. The pin starts from the stored
 * led.pin setting (the web installer's board profile), else the build's
 * (HELLO_LED_GPIO). Register before bitbang_start.
 */
#pragma once

#include "esp_err.h"

esp_err_t led_register_settings(void);
