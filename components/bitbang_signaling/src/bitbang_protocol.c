/*
 * BitBang signaling protocol over one WebSocket.
 *
 * wss://<server>/ws/device/<uid>, JSON both ways. We register, then the
 * server routes us a `request` per connector and relays `answer` and
 * `candidate` between us and them.
 *
 * Two messages are consumed here rather than passed up, because they are
 * about this device rather than about a peer connection:
 *
 *   registered  carries the pairing code (and a version table we ignore)
 *   request     carries ice_servers the signaling server stamped on, which
 *               is where a device's relay config comes from -- not from
 *               `registered`, which is the natural guess and is wrong.
 *
 * `request` is still forwarded after the stash, since the peer connection
 * needs it to know a connector arrived.
 */

#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_websocket_client.h"
#include "esp_tls_errors.h"
#include "esp_crt_bundle.h"
#include "cJSON.h"
#include <stdbool.h>
#include "app_webrtc.h"
#include <inttypes.h>

#include "bitbang_protocol.h"

static const char *TAG = "bitbang_protocol";

/* An SDP offer runs to a few KB and esp_websocket_client hands long frames
 * over in pieces, so anything but the smallest message needs reassembling
 * before it is valid JSON. */
#define BB_RX_MAX      (16 * 1024)
#define BB_WS_TIMEOUT  pdMS_TO_TICKS(5000)

/* How long to wait before trying the signaling server again.
 *
 * esp_websocket_client retries on a fixed interval -- wait_timeout_ms is set
 * once at init and never changes -- and this was pinned at 5 s. That is wrong
 * at both ends. A server restart left the device unreachable for five seconds
 * when the socket would have been accepted almost immediately. And a fixed
 * interval is the worse half: every device connected when the server went
 * down starts its timer at the same instant and keeps the same period, so a
 * fleet arrives in lockstep and stays there. If the server is still warming
 * and refuses them, they all return together five seconds later, forever.
 *
 * Start short, so the common case -- a deploy, a brief drop -- is close to
 * invisible. Double up to a cap, so a real outage costs the server nothing.
 * Jitter every wait, which is the part that actually breaks the lockstep; a
 * backoff without jitter just gives a fleet a longer shared period.
 *
 * The floor is restored on `registered` rather than on the socket opening. A
 * server that accepts a connection and then drops it would otherwise reset
 * the backoff on every attempt and hammer it at the floor indefinitely --
 * which is the behavior this exists to prevent. */
#define BB_RECONNECT_MIN_MS 500
#define BB_RECONNECT_MAX_MS 30000

static struct {
    esp_websocket_client_handle_t ws;
    bitbang_signaling_config_t    cfg;
    char                         *uri;

    bitbang_msg_cb_t   on_msg;
    bitbang_state_cb_t on_state;
    void              *user;

    SemaphoreHandle_t  lock;
    bitbang_protocol_state_t state;

    char    *rx;          /* reassembly buffer, PSRAM */
    size_t   rx_len;

    bitbang_state_cb_t obs_state;
    bitbang_msg_cb_t   obs_msg;
    void              *obs_user;

    char     pairing_code[8];
    char    *ice_servers_json;   /* raw array from the last `request` */

    /* Unjittered backoff, doubling per failed attempt. The wait actually
       handed to the client is drawn from it; see reconnect_backoff. */
    uint32_t reconnect_ms;

    /* Connection attempts in a row that failed to look up the server's
       name; zero once one gets further. See bitbang_protocol_dns_failures. */
    volatile int dns_failures;

    /* Set by the shutdown handler: the socket is being closed on purpose,
       so its going down is neither news nor a reason to reconnect. */
    volatile bool shutting_down;
    /* The websocket client's own task, which can't close its client. */
    TaskHandle_t  ws_task;

    /* The server said this firmware speaks too old a protocol. Terminal:
       the socket is stopped and connect refuses until the next init. */
    volatile bool too_old;
    /* A task of its own is stopping the client (too_old_stop), and free
       has to wait for it before destroying what it is stopping. */
    volatile bool stopping;
} g;

/* Widen the backoff and give the client the next jittered wait.
 *
 * Full jitter over the lower half rather than a fixed fraction: two devices
 * that start together have to be able to end up anywhere in the interval, or
 * they stay correlated at a coarser grain. */
static void reconnect_backoff(void)
{
    uint32_t base = g.reconnect_ms ? g.reconnect_ms : BB_RECONNECT_MIN_MS;
    uint32_t half = base / 2;
    uint32_t wait = half + (half ? (esp_random() % half) : 0);

    esp_websocket_client_set_reconnect_timeout(g.ws, (int) wait);

    g.reconnect_ms = (base >= BB_RECONNECT_MAX_MS) ? BB_RECONNECT_MAX_MS
                                                   : base * 2;
    if (g.reconnect_ms > BB_RECONNECT_MAX_MS) {
        g.reconnect_ms = BB_RECONNECT_MAX_MS;
    }
    ESP_LOGI(TAG, "reconnecting in %u ms (backoff now %u)",
             (unsigned) wait, (unsigned) g.reconnect_ms);
}

/* Back to the floor, once the connection has proved itself. */
static void reconnect_reset(void)
{
    g.reconnect_ms = BB_RECONNECT_MIN_MS;
    esp_websocket_client_set_reconnect_timeout(g.ws, BB_RECONNECT_MIN_MS);
}

static void set_state(bitbang_protocol_state_t s)
{
    g.state = s;
    if (g.on_state) {
        g.on_state(s, g.user);
    }
    if (g.obs_state) {
        g.obs_state(s, g.obs_user);
    }
}

void bitbang_protocol_set_observer(bitbang_state_cb_t on_state,
                                   bitbang_msg_cb_t on_msg, void *user)
{
    g.obs_state = on_state;
    g.obs_msg   = on_msg;
    g.obs_user  = user;
}

/* The other half of protocol_too_old, in a task of its own. The stop waits
 * for the websocket task to end, which can sit out up to half a reconnect
 * wait first, so not on the esp_timer task, whose callbacks it would hold up
 * system-wide. */
static void too_old_stop(void *arg)
{
    (void) arg;
    esp_websocket_client_stop(g.ws);
    g.stopping = false;
    vTaskDelete(NULL);
}

/* Returns true when the message was for us alone and must not go further. */
static bool consume_device_message(const char *json, size_t len)
{
    cJSON *root = cJSON_ParseWithLength(json, len);
    if (root == NULL) {
        return false;
    }
    const cJSON *type = cJSON_GetObjectItem(root, "type");
    if (!cJSON_IsString(type)) {
        cJSON_Delete(root);
        return false;
    }
    const char *t = cJSON_GetStringValue(type);
    bool swallow = false;

    if (strcmp(t, "registered") == 0) {
        const cJSON *code = cJSON_GetObjectItem(root, "code");
        g.pairing_code[0] = '\0';
        if (cJSON_IsString(code)) {
            strncpy(g.pairing_code, cJSON_GetStringValue(code),
                    sizeof(g.pairing_code) - 1);
            ESP_LOGI(TAG, "registered, pairing code %s", g.pairing_code);
        } else {
            ESP_LOGI(TAG, "registered (no pairing code issued)");
        }
        /* Here rather than on WEBSOCKET_EVENT_CONNECTED: this is the point
           the server has actually accepted the device, so it is the only
           evidence that retrying quickly is warranted. */
        reconnect_reset();
        set_state(BITBANG_PROTO_CONNECTED);
        swallow = true;

    } else if (strcmp(t, "request") == 0) {
        const cJSON *ice = cJSON_GetObjectItem(root, "ice_servers");
        if (ice != NULL) {
            free(g.ice_servers_json);
            g.ice_servers_json = cJSON_PrintUnformatted(ice);
        }
        /* forwarded as well: the peer connection has to hear about it */

    } else if (strcmp(t, "error") == 0) {
        const cJSON *m = cJSON_GetObjectItem(root, "message");
        const char *s = cJSON_IsString(m) ? cJSON_GetStringValue(m) : "(none)";
        ESP_LOGE(TAG, "server error: %s", s);
        /* protocol_too_old is terminal: a retry cannot fix a version. This
           is the websocket task, which the client won't let stop itself, so
           push the next attempt back and stop it from a task of its own. */
        if (strcmp(s, "protocol_too_old") == 0 && !g.too_old) {
            ESP_LOGE(TAG, "this build is too old for %s; not retrying",
                     g.cfg.server);
            g.too_old = true;
            /* Past the stop, which comes at once. Not longer: the client
               sleeps half of this between checks, and the stop waits for
               that sleep to end. */
            esp_websocket_client_set_reconnect_timeout(g.ws, BB_RECONNECT_MAX_MS);
            g.stopping = true;
            if (xTaskCreate(too_old_stop, "bb_ws_stop", 3072, NULL, 5, NULL) != pdPASS) {
                g.stopping = false;
                /* Nothing will stop it, so an hour between tries instead. */
                esp_websocket_client_set_reconnect_timeout(g.ws, 60 * 60 * 1000);
                ESP_LOGE(TAG, "no memory to stop the socket; retrying hourly instead");
            }
            set_state(BITBANG_PROTO_DISCONNECTED);
        }
        /* Logged once, here. The peer connection has nothing to do with it,
           and passed on it would only be logged again and reported to the
           SDK as a rejected message. */
        swallow = true;
    }

    cJSON_Delete(root);
    return swallow;
}

static void deliver(const char *json, size_t len)
{
    bool swallowed = consume_device_message(json, len);
    if (!swallowed && g.on_msg) {
        g.on_msg(json, len, g.user);
    }
    /* The observer sees everything, swallowed or not: `registered` is the
     * message it most wants and the one the peer connection never gets. */
    if (g.obs_msg) {
        g.obs_msg(json, len, g.obs_user);
    }
}

/*
 * Which run of the firmware this is.
 *
 * Generated once, on the first register after a boot, and sent unchanged on
 * every reconnection until the chip restarts. The server relays it to browsers,
 * and a browser compares it against the one it has been talking to: the same
 * value means signaling reconnected under a device that never stopped running,
 * and a different one means the device restarted and everything the page is
 * holding -- an iframe rendered by the old firmware, stream elements bound to
 * presentations that run declared, a settings table and its revision -- belongs
 * to something that no longer exists. The page reloads on the second.
 *
 * Nothing else can answer that. A new websocket connection does not mean a
 * restart, since a dropped wss or a server redeploy makes one with the firmware
 * still running; and a browser having to renegotiate does not mean it either,
 * since a relay expiry or a NAT change forces a new offer with the device none
 * the wiser. Only the device knows when it booted.
 *
 * esp_random rather than a counter in NVS: this needs to differ from the
 * previous run, not to count them, and a flash write per boot to answer a
 * question nobody asks twice would be the wrong trade. Sixteen hex characters
 * of the hardware RNG, which after wifi is up is a real entropy source.
 */
static const char *boot_id(void)
{
    static char id[17];

    if (id[0] == '\0') {
        snprintf(id, sizeof(id), "%08" PRIx32 "%08" PRIx32,
                 esp_random(), esp_random());
    }
    return id;
}

static void send_register(void)
{
    cJSON *reg = cJSON_CreateObject();
    cJSON_AddStringToObject(reg, "type", "register");
    cJSON_AddStringToObject(reg, "uid", g.cfg.uid);
    cJSON_AddStringToObject(reg, "public_key", g.cfg.public_key_b64);
    cJSON_AddNumberToObject(reg, "protocol", g.cfg.protocol_version);
    cJSON_AddStringToObject(reg, "boot", boot_id());
    if (g.cfg.want_code) {
        cJSON_AddBoolToObject(reg, "want_code", true);
    }

    char *s = cJSON_PrintUnformatted(reg);
    cJSON_Delete(reg);
    if (s == NULL) {
        return;
    }
    esp_websocket_client_send_text(g.ws, s, strlen(s), BB_WS_TIMEOUT);
    ESP_LOGI(TAG, "sent register for %s", g.cfg.uid);
    cJSON_free(s);
}

static void ws_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void) arg; (void) base;
    esp_websocket_event_data_t *e = data;

    g.ws_task = xTaskGetCurrentTaskHandle();
    switch (id) {
    case WEBSOCKET_EVENT_CONNECTED:
        g.dns_failures = 0;
        ESP_LOGI(TAG, "websocket up");
        /* Not CONNECTED yet: the device is not usable until `registered`. */
        send_register();
        break;

    case WEBSOCKET_EVENT_DISCONNECTED:
        if (g.shutting_down) {
            break;
        }
        g.rx_len = 0;
        if (g.too_old) {
            /* The stop is on its way; no backoff, no news. */
            break;
        }
        ESP_LOGW(TAG, "websocket down");
        /* Set before the client consults it: this runs on the websocket task
           itself, ahead of the wait it is about to begin. */
        reconnect_backoff();
        set_state(BITBANG_PROTO_DISCONNECTED);
        break;

    case WEBSOCKET_EVENT_DATA:
        if (e->op_code == 0x8) {           /* close */
            break;
        }
        if (e->data_len == 0) {
            break;
        }
        /* payload_offset/payload_len describe the whole message; data_ptr is
         * this piece of it. Accumulate until we have all of it. */
        if (e->payload_offset == 0) {
            g.rx_len = 0;
        }
        if (g.rx_len + e->data_len < BB_RX_MAX) {
            memcpy(g.rx + g.rx_len, e->data_ptr, e->data_len);
            g.rx_len += e->data_len;
            if (g.rx_len >= (size_t) e->payload_len) {
                g.rx[g.rx_len] = '\0';
                deliver(g.rx, g.rx_len);
                g.rx_len = 0;
            }
        } else {
            ESP_LOGE(TAG, "message over %d bytes, dropped", BB_RX_MAX);
            g.rx_len = 0;
        }
        break;

    case WEBSOCKET_EVENT_ERROR: {
        if (g.shutting_down) {
            break;
        }
        /* Before the DISCONNECTED that follows, so an observer of that sees
           this attempt counted. */
        const esp_websocket_event_data_t *e = data;
        bool dns = e != NULL
                   && e->error_handle.esp_tls_last_esp_err == ESP_ERR_ESP_TLS_CANNOT_RESOLVE_HOSTNAME;
        g.dns_failures = dns ? g.dns_failures + 1 : 0;
        ESP_LOGE(TAG, "websocket error%s", dns ? ": the server's name didn't resolve" : "");
        break;
    }

    default:
        break;
    }
}

/* Close the socket before esp_restart stops Wi-Fi.
 *
 * Otherwise a restart the app asked for -- the settings page's Restart
 * button, an update -- ends with Wi-Fi stopping under an open TLS socket, and
 * esp-tls, the transport and the websocket client each log the read that
 * failed as an error: six red lines that look like a crash in the log of a
 * restart that went fine. Closing first also tells the server at once that
 * the device is going, rather than leaving it to notice by a missed ping.
 *
 * esp_restart runs the handlers last-registered first, and this one is
 * registered after Wi-Fi's (bitbang_start comes after Wi-Fi is up), so it
 * runs while the network is still there. The close is bounded: a server that
 * doesn't answer the close frame within a second is cut off, as it would
 * have been anyway. */
#define BB_CLOSE_TIMEOUT pdMS_TO_TICKS(1000)

static void protocol_shutdown(void)
{
    /* Not from an interrupt, before the scheduler, or from a handler of this
     * socket's own events (an app restarting from a signaling callback):
     * none of those can wait for the close, so they get the old way. And not
     * after protocol_too_old, which has stopped the socket already. */
    if (g.ws == NULL || g.too_old || xPortInIsrContext() ||
        xTaskGetSchedulerState() != taskSCHEDULER_RUNNING ||
        xTaskGetCurrentTaskHandle() == g.ws_task) {
        return;
    }
    g.shutting_down = true;
    /* The client and its transport still warn about how the far end closed
     * (data after the close frame, no clean TCP close), which on the way to
     * a restart is no one's concern. Errors still show. */
    esp_log_level_set("websocket_client", ESP_LOG_ERROR);
    esp_log_level_set("transport_ws", ESP_LOG_ERROR);
    if (esp_websocket_client_is_connected(g.ws)) {
        esp_websocket_client_close(g.ws, BB_CLOSE_TIMEOUT);
    } else {
        esp_websocket_client_stop(g.ws);
    }
    ESP_LOGI(TAG, "closed for restart");
}

int bitbang_protocol_init(const bitbang_signaling_config_t *cfg,
                          bitbang_msg_cb_t on_msg,
                          bitbang_state_cb_t on_state, void *user)
{
    if (cfg == NULL) {
        return -1;
    }
    /* An observer may already be registered: app_webrtc_init returns before
     * it calls the vtable's init, so an application that registers straight
     * after would otherwise be erased by a memset that happens later. */
    bitbang_state_cb_t keep_state = g.obs_state;
    bitbang_msg_cb_t   keep_msg   = g.obs_msg;
    void              *keep_user  = g.obs_user;

    memset(&g, 0, sizeof(g));
    g.obs_state = keep_state;
    g.obs_msg   = keep_msg;
    g.obs_user  = keep_user;
    g.cfg      = *cfg;
    g.on_msg   = on_msg;
    g.on_state = on_state;
    g.user     = user;

    g.lock = xSemaphoreCreateMutex();
    g.rx   = heap_caps_calloc(1, BB_RX_MAX + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (g.lock == NULL || g.rx == NULL) {
        ESP_LOGE(TAG, "out of memory");
        return -1;
    }

    if (asprintf(&g.uri, "wss://%s/ws/device/%s", cfg->server, cfg->uid) < 0) {
        return -1;
    }

    esp_websocket_client_config_t ws_cfg = {
        .uri                 = g.uri,
        .crt_bundle_attach   = esp_crt_bundle_attach,
        .buffer_size         = 4096,
        .network_timeout_ms  = cfg->connect_timeout_ms ? cfg->connect_timeout_ms
                                                       : 10000,
        /* The floor; every later wait is set at runtime. See
           BB_RECONNECT_MIN_MS. */
        .reconnect_timeout_ms = BB_RECONNECT_MIN_MS,
        /* A ping every 10 s (the client's default), and the connection given
         * up after 30 s with no pong rather than the default 120. On an
         * S3-EYE whose network went bad for 13 minutes, the socket stayed
         * "connected" and deaf for two minutes at a time, three times over --
         * no browser could reach the device in those minutes, and it only
         * started over when the 120 s ran out. A healthy server answers a
         * ping within a second, even with video filling the separate UDP
         * path, so three missed pings is a dead connection, not a slow one. */
        .ping_interval_sec    = 10,
        .pingpong_timeout_sec = 30,
        /* 6 KB, not the client's default 4: the memory report measured 3.5 KB
         * used of 4 on an S3-EYE (86%), and this task also runs the TLS
         * handshake on every reconnect. Internal RAM, as the client allocates
         * it; 2 KB is the price of not finding out by overflow. */
        .task_stack           = 6144,
    };
    g.reconnect_ms = BB_RECONNECT_MIN_MS;
    g.ws = esp_websocket_client_init(&ws_cfg);
    if (g.ws == NULL) {
        ESP_LOGE(TAG, "websocket init failed");
        return -1;
    }
    esp_websocket_register_events(g.ws, WEBSOCKET_EVENT_ANY, ws_event, NULL);
    /* INVALID_STATE is a second init, already registered. */
    esp_register_shutdown_handler(protocol_shutdown);
    ESP_LOGI(TAG, "%s", g.uri);
    return 0;
}

int bitbang_protocol_connect(void)
{
    if (g.ws == NULL) {
        return -1;
    }
    if (g.too_old) {
        /* The SDK retries a signaling client that went quiet; this one
           stays quiet until new firmware. */
        ESP_LOGD(TAG, "not connecting: this build is too old for the server");
        return -1;
    }
    set_state(BITBANG_PROTO_CONNECTING);
    return esp_websocket_client_start(g.ws) == ESP_OK ? 0 : -1;
}

void bitbang_protocol_disconnect(void)
{
    /* Too old means already stopped, and a second stop only logs. */
    if (g.ws && !g.too_old) {
        esp_websocket_client_stop(g.ws);
    }
    set_state(BITBANG_PROTO_DISCONNECTED);
}

void bitbang_protocol_free(void)
{
    esp_unregister_shutdown_handler(protocol_shutdown);
    /* too_old_stop may still be inside the stop of the client destroyed
     * below. */
    while (g.stopping) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (g.ws) {
        esp_websocket_client_destroy(g.ws);
    }
    if (g.lock) {
        vSemaphoreDelete(g.lock);
    }
    free(g.uri);
    free(g.ice_servers_json);
    heap_caps_free(g.rx);
    memset(&g, 0, sizeof(g));
}

int bitbang_protocol_send(const char *json, size_t len)
{
    if (json == NULL || g.ws == NULL) {
        return -1;
    }
    if (g.state != BITBANG_PROTO_CONNECTED) {
        /* The SDK treats 1 as success. Dropping is honest for signaling --
         * an offer that arrives after the connector gave up is worse than
         * none -- and the reconnect will bring a fresh request. */
        ESP_LOGW(TAG, "not registered; dropping %u bytes", (unsigned) len);
        return 1;
    }

    xSemaphoreTake(g.lock, portMAX_DELAY);
    int sent = esp_websocket_client_send_text(g.ws, json, len, BB_WS_TIMEOUT);
    xSemaphoreGive(g.lock);

    return sent < 0 ? -1 : 0;
}

/* One entry of the SDK's array, from one URL string plus the optional
 * credentials that came with it. */
static void ice_fill(app_webrtc_ice_server_t *dst, const cJSON *url,
                     const cJSON *user, const cJSON *cred)
{
    memset(dst, 0, sizeof(*dst));
    strncpy(dst->urls, cJSON_GetStringValue(url), sizeof(dst->urls) - 1);
    if (cJSON_IsString(user)) {
        strncpy(dst->username, cJSON_GetStringValue(user),
                sizeof(dst->username) - 1);
    }
    if (cJSON_IsString(cred)) {
        strncpy(dst->credential, cJSON_GetStringValue(cred),
                sizeof(dst->credential) - 1);
    }
}

/* Copy the servers the signaling server stamped on the last `request` into
 * the SDK's array. `urls` is a string or an array of them, browser-native
 * shape; the SDK holds one URL per entry, so an array becomes several.
 * Silence here is not neutral: with no servers the SDK falls back to a
 * single hardcoded public STUN, which is a name it has to resolve before
 * it can gather anything. */
int bitbang_protocol_get_ice_servers(uint32_t *count, void *array)
{
    if (count == NULL || array == NULL) {
        return -1;
    }
    *count = 0;

    app_webrtc_ice_server_t *out = (app_webrtc_ice_server_t *) array;
    if (g.ice_servers_json == NULL) {
        return 0;
    }

    cJSON *root = cJSON_Parse(g.ice_servers_json);
    if (!cJSON_IsArray(root)) {
        cJSON_Delete(root);
        return 0;
    }

    uint32_t n = 0;
    const cJSON *entry = NULL;
    cJSON_ArrayForEach(entry, root) {
        const cJSON *urls = cJSON_GetObjectItem(entry, "urls");
        const cJSON *user = cJSON_GetObjectItem(entry, "username");
        const cJSON *cred = cJSON_GetObjectItem(entry, "credential");

        if (cJSON_IsString(urls)) {
            if (n < APP_WEBRTC_MAX_ICE_SERVERS_COUNT) {
                ice_fill(&out[n++], urls, user, cred);
            }
        } else if (cJSON_IsArray(urls)) {
            const cJSON *u = NULL;
            cJSON_ArrayForEach(u, urls) {
                if (cJSON_IsString(u) && n < APP_WEBRTC_MAX_ICE_SERVERS_COUNT) {
                    ice_fill(&out[n++], u, user, cred);
                }
            }
        }
    }
    cJSON_Delete(root);

    for (uint32_t i = 0; i < n; i++) {
        ESP_LOGI(TAG, "ice server %u: %s%s", (unsigned) i, out[i].urls,
                 out[i].username[0] ? " (with credentials)" : "");
    }
    *count = n;
    return 0;
}

const char *bitbang_protocol_pairing_code(void)
{
    return g.pairing_code;
}

int bitbang_protocol_dns_failures(void)
{
    return g.dns_failures;
}
