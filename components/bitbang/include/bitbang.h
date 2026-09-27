/*
 * Two calls, and the ordering between them.
 *
 * Bringing a BitBang device up means nvs, identity, a network, signaling,
 * WebRTC, the bridge and whichever modules the sketch wants -- in an order
 * with about ten constraints in it, every one of which was a comment in an
 * example's app_main rather than anything the library enforced. This is that
 * ordering, moved somewhere it can be got right once.
 *
 *     bitbang_init(NULL);                     // nvs, identity, network
 *     camera_server_start();                  // the sketch's own server
 *     bb_stream_register(&video, &s_video);   // between init and start
 *     bitbang_start(camera_server_handle);    // declare, connect, serve
 *
 * Why two calls rather than one: a data channel reaches the SDP only before
 * the first offer is generated, so stream registration has to happen after
 * the network is up and before signaling connects. That window is the reason
 * for the split, and expressing it structurally beats documenting it.
 */
#ifndef BITBANG_H
#define BITBANG_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_netif.h"
#include "bitbang_protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    /* NULL: bring up netif and Wi-Fi from sdkconfig and connect, and wait for
     * an address before returning.
     *
     * Non-NULL: a network is already up, and BitBang touches nothing -- no
     * esp_netif_init, no esp_wifi_start, no waiting. Named for the netif
     * rather than the radio because it covers ethernet and existing
     * provisioning too.
     *
     * A pointer rather than a bool because esp_netif_create_default_wifi_sta
     * makes a singleton: a bool would tell the library not to create one
     * while leaving it unable to find the one that exists.
     *
     * On the owned path BitBang sets WIFI_ALL_CHANNEL_SCAN and
     * WIFI_CONNECT_AP_BY_SIGNAL, because the default takes the first AP
     * matching the SSID in channel order, and on a mesh that means attaching
     * to whichever node answers first and never roaming off it. When you
     * supply the netif, scan policy is yours -- and worth a look, because it
     * is not a thing anyone thinks to set until it has cost them an evening.
     */
    esp_netif_t *netif;

    /* Ask the server for a pairing code during registration. One extra field
     * in the register message. Not the access code, which exists whether or
     * not anyone asked -- see bitbang_identity_access_code(). */
    bool want_code;

    /* Whether to start each module. Not whether to link it: a runtime flag
     * cannot make --gc-sections drop code that a reachable branch calls, and
     * these are small. What the flag saves is the starting -- a UART claimed,
     * endpoints registered, a task spawned, a ring buffer allocated. */
    bool console;        /* default true */
    bool settings;       /* default true: the page. The registry is always
                          * live, so bitbang_settings_set works either way. */

    /* Where a browser request for one of the sketch's own paths goes. See
     * bitbang_start.
     *
     * False means nowhere: such a request gets a 404, which is the right answer
     * for a device whose whole interface is the settings or console page.
     *
     * It does not turn off settings, console or updates. Those live under
     * /__bitbang/ and are answered before any bridging is considered, so they
     * work either way -- use the `console` and `settings` flags above for them.
     * This read as "start the HTTP machinery" and was implemented that way, so
     * clearing it took the settings page with it and the 404 came back naming
     * the settings path. */
    bool        bridge;      /* default true */
    const char *bridge_host; /* loopback only; default "127.0.0.1" */
    uint16_t    bridge_port; /* loopback only; default 80 */

    /* How long to wait for signaling before giving up. 0 for the default. */
    uint32_t connect_timeout_ms;

    /* Watch connection state and inbound control messages, without owning
     * the callbacks -- app_webrtc installs the real handlers, and these are
     * called after it. Printing the device URL and pairing code once
     * registration lands is the usual reason.
     *
     * Here rather than a call of your own because the window is narrow and
     * entirely inside bitbang_start: the observer has to go in after
     * app_webrtc_init, which zeroes the protocol state and would drop one set
     * earlier, and before app_webrtc_run, after which a browser may already
     * be connecting. Both of those happen in there. */
    bitbang_state_cb_t on_state;
    bitbang_msg_cb_t   on_message;
    void              *observer_user;
} bitbang_config_t;

#define BITBANG_CONFIG_DEFAULT() (bitbang_config_t){  \
    .netif = NULL,                                    \
    .want_code = true,                                \
    .console = true,                                  \
    .settings = true,                                 \
    .bridge = true,                                   \
    .bridge_host = "127.0.0.1",                       \
    .bridge_port = 80,                                \
    .connect_timeout_ms = 10000,                      \
}

/*
 * NVS, identity, and a network.
 *
 * Returns once there is an address, so anything after it may assume one.
 *
 * NVS is initialized unconditionally and owned by nobody: nvs_flash_init
 * prepares the partition process-wide and returns ESP_OK if that is already
 * done, and handles are per-namespace and private. A caller who did it
 * already is unaffected. What this deliberately does not do is the
 * NO_FREE_PAGES erase-and-retry -- that wipes user data, and a library
 * should not decide it quietly. If NVS needs erasing this says so and fails.
 *
 * Identity comes next, because everything downstream reads the uid. On a
 * blank device this generates a keypair, which takes long enough to be worth
 * the log line it prints.
 *
 * `cfg` NULL is BITBANG_CONFIG_DEFAULT().
 */
esp_err_t bitbang_init(const bitbang_config_t *cfg);

/*
 * Declare the registered streams, connect, and start serving.
 *
 * Everything registered between init and start goes into the offer here.
 * After this returns the device is reachable and nothing else may declare a
 * channel.
 *
 * `local_server` is an httpd_handle_t for the sketch's own esp_http_server,
 * and browser requests are injected straight into it with no socket in
 * between. Pass NULL to bridge over loopback to bridge_host:bridge_port
 * instead, which is what a server that is not esp_http_server needs, or one
 * whose handlers reach for httpd_req_to_sockfd().
 *
 * A device with no server of its own sets cfg.bridge = false and passes NULL.
 * The reserved paths still answer, so the settings and console pages work; a
 * request for anything else gets a 404 instead of four worker tasks spawned to
 * carry it to a loopback port where nothing is listening. Passing a handle with
 * bridge = false is a contradiction: the false wins and a warning says so.
 *
 * It is an argument rather than a config field because it is genuinely late:
 * an esp_http_server needs lwIP, lwIP comes up inside bitbang_init on the
 * owned path, so the handle cannot exist when init is called.
 */
esp_err_t bitbang_start(void *local_server);

/* The device's uid, and the access code that goes after '#' in its URL.
 * Valid after bitbang_init. */
const char *bitbang_uid(void);
const char *bitbang_access_code(void);

#ifdef __cplusplus
}
#endif
#endif /* BITBANG_H */
