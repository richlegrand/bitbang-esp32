/*
 * Setup over the serial port (bb_serial.c). Not public: the protocol is the
 * interface, and web-installer.md in bitbang-docs is the design.
 */
#pragma once

#include <stdbool.h>

/* Start taking "bb> " lines off the serial input. Called from bitbang_init on
 * the owned network path, before Wi-Fi comes up, so a device with nothing
 * stored can be set up while it waits in provisioning. A no-op with
 * CONFIG_BITBANG_SERIAL_SETUP off. */
void bb_serial_start(void);

/* Whether the device is registered and reachable. Called from bitbang.c on
 * every signaling state change, so `hello` never reports a link that is down;
 * on registering, says the owner link on the serial port once, after a set
 * over serial worked. */
void bb_serial_registered(bool registered);
