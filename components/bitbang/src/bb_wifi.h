/*
 * Wi-Fi on the owned path (bitbang_config_t.netif NULL), between bitbang.c,
 * bb_wifi.c and the provisioning portal. Not public: bitbang.h is the
 * interface, and device-wifi.md in bitbang-docs is the design.
 */
#pragma once

#include <stdbool.h>
#include "esp_err.h"
#include "bitbang.h"

/* Bring Wi-Fi up, provisioning first if the device cannot get online, and
 * return with an address. Called from bitbang_init. */
esp_err_t bb_wifi_up(const bitbang_config_t *cfg);

/* Declare wifi.ssid, wifi.pass, wifi.apply and wifi.result. Called from
 * bitbang_start, after the builtins, on the owned path only. */
esp_err_t bb_wifi_register_settings(void);

/* -- for the portal -- */

#define BB_WIFI_SSID_MAX 32   /* the 802.11 limit, NUL not included */
#define BB_WIFI_PASS_MAX 64   /* WPA2: 8 to 63 characters, or 64 hex digits */

/* The networks in range, strongest first, deduplicated by name. Scanning moves
 * the radio across channels, and the access point with it, so a phone on the
 * portal can drop for a moment; a scan that can't run right now (the station
 * busy connecting) returns the last list instead. */
int bb_wifi_scan(char ssids[][BB_WIFI_SSID_MAX + 1], int max);

/* Try a network given in the portal: connect, and confirm the server is
 * reachable from it. Runs in a task of its own; bb_wifi_try_status says how it
 * went. ESP_ERR_INVALID_STATE while a try is already running. */
esp_err_t bb_wifi_try(const char *ssid, const char *pass);

typedef enum {
    BB_TRY_IDLE,
    BB_TRY_RUNNING,
    BB_TRY_OK,
    BB_TRY_FAILED,
} bb_try_t;

/* The last try's outcome: on FAILED, `reason` says why in words a person can
 * act on ("wrong password"); `ssid` is the network it was for. */
bb_try_t bb_wifi_try_status(const char **reason, const char **ssid);

/* bb_portal.c: the captive portal -- DNS that answers every name with the
 * access point's address, and a web server on port 80 with the page. */
esp_err_t bb_portal_start(const char *ap_ip);
void      bb_portal_stop(void);
