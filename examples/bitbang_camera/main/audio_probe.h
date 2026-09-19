/*
 * Step 0 of bringing audio up: the microphone, with no network.
 *
 * Captures from the onboard I2S microphone and logs what it heard once a
 * second. Nothing is sent anywhere and nothing else depends on it, so a
 * failure here is a failure of exactly one thing -- which is the point. See
 * av-streaming-api.md.
 *
 * Off unless BITBANG_AUDIO_PROBE is set in menuconfig.
 */
#pragma once

#include "esp_err.h"

/* Start capturing and logging. Call once; safe to call on a board with no
 * microphone pins declared, where it logs why it did nothing and returns. */
esp_err_t audio_probe_start(void);
