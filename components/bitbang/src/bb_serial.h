/*
 * Setup over the serial port (bb_serial.c). Not public: the protocol is the
 * interface, and web-installer.md in bitbang-docs is the design.
 */
#pragma once

/* Start taking "bb> " lines off the serial input. Called from bitbang_init on
 * the owned network path, before Wi-Fi comes up, so a device with nothing
 * stored can be set up while it waits in provisioning. A no-op with
 * CONFIG_BITBANG_SERIAL_SETUP off. */
void bb_serial_start(void);

/* The device has registered and is reachable at bitbang_url(). Called from
 * bitbang.c on every registration; says the URL on the serial port once,
 * after a set over serial worked. */
void bb_serial_registered(void);
