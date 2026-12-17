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
 *     bitbang_stream_register(&video, &s_video);   // between init and start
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
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_netif.h"
#include "sdkconfig.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Where the connection to the signaling server is. Reported to on_state. */
typedef enum {
    BITBANG_STATE_DISCONNECTED = 0,
    BITBANG_STATE_CONNECTING,
    BITBANG_STATE_CONNECTED,    /* registered: reachable at bitbang_url() */
} bitbang_state_t;

typedef void (*bitbang_on_state_t)(bitbang_state_t state, void *user);

/* An inbound control message from the server, as JSON. Not NUL-terminated. */
typedef void (*bitbang_on_message_t)(const char *json, size_t len, void *user);

/* Where the network is, on the owned path. Reported to on_net as it moves. */
typedef enum {
    BITBANG_NET_CONNECTING,     /* station trying the stored network */
    BITBANG_NET_CONNECTED,      /* an address, and the server reachable */
    BITBANG_NET_PROVISIONING,   /* access point and portal up; info->ap_ssid set */
    BITBANG_NET_APPLYING,       /* trying a network staged on the settings page */
} bitbang_net_state_t;

typedef struct {
    const char *ap_ssid;        /* PROVISIONING: the access point to join */
    const char *ap_ip;          /* PROVISIONING: where the portal is, "192.168.4.1" */
    const char *ap_url;         /* PROVISIONING: the page, "http://192.168.4.1/" at
                                   boot, on port 8080 after it (port 80 is the
                                   sketch's then) */
} bitbang_net_info_t;

typedef void (*bitbang_net_cb_t)(bitbang_net_state_t state,
                                 const bitbang_net_info_t *info, void *user);


typedef struct {
    /* NULL: BitBang owns Wi-Fi. It connects to the network stored in settings
     * (wifi.ssid and wifi.pass), falling back on Kconfig BITBANG_WIFI_SSID
     * when that is set and the stored one isn't connecting, declares the
     * Wi-Fi settings, and
     * provisions a device that cannot get online -- see bitbang_init.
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

    /* How long to wait for signaling before giving up. 0 for the default,
     * 10 s. */
    uint32_t connect_timeout_ms;

    /* Watch connection state and inbound control messages, without owning
     * the callbacks -- app_webrtc installs the real handlers, and these are
     * called after it. Knowing when registration lands is the usual reason:
     * on CONNECTED the device is reachable at bitbang_url(), and the library
     * has printed it (print_url, below).
     *
     * Here rather than a call of your own because the observer has to be in
     * place before app_webrtc_run, which bitbang_start calls and after which
     * registration may land at any moment. */
    bitbang_on_state_t   on_state;
    bitbang_on_message_t on_message;
    void                *observer_user;

    /* -- provisioning, on the owned path only (netif NULL) -- */

    /* The access point a device opens when it cannot get online. NULL is
     * "bitbang-" and the first four characters of the uid. */
    const char *ap_ssid;

    /* Its password, 8 to 63 characters, or NULL for an open access point.
     *
     * The library cannot choose this for you. Open is the easiest to use and
     * lets anyone in range give a new device a network -- which is all the
     * portal does: it shows no link and grants no access. A per-device password
     * printed on the console suits a developer and fails a device in a box. A
     * product prints one on its label. */
    const char *ap_password;

    /* How long the stored network gets, at boot or after it drops, before the
     * access point opens beside it. 0 is five minutes -- long enough for a
     * router that lost power with the device to come back first. */
    uint32_t ap_after_ms;

    /* Network state, as it moves: where a board shows a QR code for the access
     * point, or starts blinking. Called with observer_user. May be called from
     * inside bitbang_init, which is where provisioning happens. */
    bitbang_net_cb_t on_net;

    /* -- the device's links, at each registration with the signaling server -- */

    /* Print both, owner and share, labeled, in a box on the serial port.
     * Written to the port directly, never into the console's log, so a remote
     * viewer never reads the owner link; and no log level hides it.
     * Default true. */
    bool print_url;

    /* Print the owner link as a QR code too, the first time after each boot,
     * drawn for a dark terminal: the code to scan at the bench is the one for
     * whoever is holding the board. Default: BITBANG_URL_QR in menuconfig
     * (on).
     *
     * For a display or a label of the app's own, see bitbang_url and
     * bitbang_qr, which are the share link's. */
    bool print_qr;

    /* A PIN each browser session must give before anything is served, beside
     * the access code: the browser asks for it. NULL takes Kconfig
     * BITBANG_PIN; "" is none. Only its SHA-256 is kept. */
    const char *pin;

    /* -- updates -- */

    /* False (the default): bitBang accepts an image that arrived by update
     * the first time it registers with the server, and restarts it to roll
     * back if it hasn't registered in 10 minutes. True: the app does both,
     * with bitbang_ota_watch_probation and bitbang_ota_accept, on its own
     * terms (docs/ota.md, *Probation and acceptance*). */
    bool own_acceptance;
} bitbang_config_t;

#if CONFIG_BITBANG_URL_QR
#define BITBANG_PRINT_QR_DEFAULT true
#else
#define BITBANG_PRINT_QR_DEFAULT false
#endif

/* The defaults a zero can't express. A field left 0 or NULL takes its
 * default in bitbang_init: bridge_host, bridge_port, connect_timeout_ms. */
#define BITBANG_CONFIG_DEFAULT() (bitbang_config_t){  \
    .console = true,                                  \
    .settings = true,                                 \
    .bridge = true,                                   \
    .print_url = true,                                \
    .print_qr = BITBANG_PRINT_QR_DEFAULT,             \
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
 * On the owned path, a device that cannot get online is provisioned here,
 * before this returns. With no network stored, or a stored one that hasn't
 * answered within ap_after_ms, it opens an access point (ap_ssid,
 * ap_password) with a captive portal: join it, and a phone shows a page for
 * choosing a network. The station keeps trying the stored network meanwhile,
 * and whichever succeeds first -- the stored network coming back, or one given
 * in the portal and confirmed to reach the server -- closes the access point
 * and lets this return. So this still returns only with an address.
 *
 * The same access point opens after boot when the network has been gone
 * ap_after_ms, without stopping the sketch. The sketch's server holds port 80
 * by then, so the portal is on 8080 and the server passed to bitbang_start
 * answers phones' connectivity checks with a redirect there, for as long as
 * the access point is up.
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
 * whose handlers reach for httpd_req_to_sockfd(). BITBANG_HTTPD_LOOPBACK, under
 * BitBang > Diagnostics in menuconfig, does the same without changing the app.
 *
 * It also holds the kvs_webrtc log tag to WARN (bitbang_settings_log_pin),
 * since its two lines per data-channel message cost milliseconds of console
 * each. BITBANG_KVS_DEBUG_LOG lifts that and turns on the SDK's debug log.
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

/*
 * The device's share link, https://<server>/<uid>#<share code>, into buf.
 * Returns its length, as snprintf does, so a short buf is detectable. Valid
 * from bitbang_init on: the identity exists by then, though the device is
 * only reachable at it once on_state has reported CONNECTED.
 *
 * The link to show on the device's own screen or label: it uses the device
 * but can't change or maintain it -- no settings, console, restart or
 * updates (bitbang-docs device-access.md). Whatever shows it still lets
 * anyone who sees it in.
 *
 * Empty, returning 0, while the share link is off (the Device tab's switch,
 * or CONFIG_BITBANG_SHARE_LINK), and so is bitbang_share_code.
 */
size_t bitbang_url(char *buf, size_t cap);

/*
 * The owner link, https://<server>/<uid>#<owner code>: everything the share
 * link can do and all the rest, firmware updates included. The serial port
 * prints it at each registration, and the installer shows it over USB. Treat
 * it as a key, and think twice before putting it anywhere but the serial port:
 * never into the console's log, which a remote viewer reads.
 */
size_t bitbang_owner_url(char *buf, size_t cap);

/*
 * The share link as a QR code, for an app to draw on a display or a label at
 * whatever scale suits it: a new array of size*size bytes, row by row, 1 where
 * a module is dark, which the caller frees. *size is set to the modules per
 * side, 33 for a URL of ours (so 1089 bytes, from PSRAM where there is some).
 *
 *     int n;
 *     uint8_t *qr = bitbang_qr(&n);
 *     if (qr != NULL) {
 *         for (int y = 0; y < n; y++)
 *             for (int x = 0; x < n; x++)
 *                 if (qr[y * n + x]) draw_square(x, y);
 *         free(qr);
 *     }
 *
 * Encoded on each call and kept by nobody but the caller, as cJSON_Print does
 * with its string. Leave a light margin around it, four modules by the
 * standard; scanners manage with two. NULL, with *size 0, before
 * bitbang_init, while the share link is off, if it cannot be encoded, or if
 * there is no memory. Safe from any task.
 */
uint8_t *bitbang_qr(int *size);

/*
 * Any text as a QR code, in the same form as bitbang_qr: a new array of
 * size*size bytes the caller frees. For something bitBang doesn't make
 * itself, such as the provisioning access point as a Wi-Fi QR code
 * ("WIFI:T:nopass;S:<ssid>;;"), which a phone's camera offers to join.
 * Usable from the start of bitbang_init, including from on_net while it
 * provisions. NULL, with *size 0, before then, for text too long to encode
 * (versions up to 10, low error correction: about 270 bytes), or if there is
 * no memory.
 */
uint8_t *bitbang_qr_encode(const char *text, int *size);

/* The device's uid, and the share code that goes after '#' in its share link.
 * Valid after bitbang_init. */
const char *bitbang_uid(void);
const char *bitbang_share_code(void);

/* How many browsers are connected now, on either link: each one counts from
 * the moment it gets through until it leaves or its connection fails. For a
 * status line, such as the camera's screen. Safe from any task. */
int bitbang_connections(void);

/* -- an app's own web files --
 *
 * bitbang_embed_web(<prefix> [DIR <dir>]) in a component's CMakeLists.txt,
 * after idf_component_register, compiles every file under <dir> (default
 * web/, subfolders included) into the firmware: text gzipped, formats that
 * are compressed already (JPEG, PNG, fonts) as they are. BITBANG_WEB(<prefix>)
 * declares the lookup it generates, and a handler sends a file by its path
 * under <dir>:
 *
 *     BITBANG_WEB(camera)
 *
 *     static esp_err_t index_get(httpd_req_t *req)
 *     {
 *         return bitbang_send_web(req, camera_web_find, "index.html");
 *     }
 *
 * It sets the Content-Type, and Content-Encoding: gzip for a file stored
 * gzipped, which browsers decompress; nothing is decompressed on the device.
 * The same over bitBang and over the LAN. */
#include "bitbang_web.h"    /* bitbang_web_fn, the lookup's type */

#define BITBANG_WEB(prefix)                                                   \
    extern const char prefix##_web_build[];                                   \
    bool prefix##_web_find(const char *name, size_t name_len,                 \
                           const uint8_t **data, size_t *data_len,            \
                           const char **type, bool *gzipped);

/* Sends `name` from `find`'s files as the whole response. ESP_ERR_NOT_FOUND,
 * after answering 404, when there is no such file. */
struct httpd_req;
esp_err_t bitbang_send_web(struct httpd_req *req, bitbang_web_fn find,
                           const char *name);

/* Sends `o` as the whole response, as application/json with Cache-Control:
 * no-store, since a handler's JSON is a reading of the moment. Takes `o` and
 * deletes it; NULL, or one that will not print, answers 500. */
struct cJSON;
esp_err_t bitbang_send_json(struct httpd_req *req, struct cJSON *o);

/* -- startup, for a sketch's app_main -- */

/* nvs_flash_init, erasing and starting over when the partition is full or
 * from a newer NVS version. bitbang_init initializes NVS but never erases it,
 * since that would take a sketch's own data with it; a sketch that keeps
 * nothing in NVS but bitBang's identity and settings may call this first. */
esp_err_t bitbang_nvs_init(void);

/* The running image's build: the first 16 hex digits of its ELF hash, which
 * changes on every link, unlike the boot banner's compile time. Compare it
 * with what `idf.py build` printed to know the flash took. */
const char *bitbang_build_id(void);

/* One line, at INFO under `tag`: internal RAM free of total and its largest
 * free block, which is what decides whether an internal allocation fails,
 * and PSRAM free of total and its low-water mark. */
void bitbang_log_heap(const char *tag);

#ifdef __cplusplus
}
#endif
#endif /* BITBANG_H */
