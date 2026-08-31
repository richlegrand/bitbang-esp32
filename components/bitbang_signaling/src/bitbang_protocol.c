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
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_websocket_client.h"
#include "esp_crt_bundle.h"
#include "cJSON.h"
#include <stdbool.h>
#include "app_webrtc.h"
#include "bitbang_protocol.h"

static const char *TAG = "bitbang_protocol";

/* An SDP offer runs to a few KB and esp_websocket_client hands long frames
 * over in pieces, so anything but the smallest message needs reassembling
 * before it is valid JSON. */
#define BB_RX_MAX      (16 * 1024)
#define BB_WS_TIMEOUT  pdMS_TO_TICKS(5000)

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
} g;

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
        /* protocol_too_old is terminal: a retry cannot fix a version. */
        if (strcmp(s, "protocol_too_old") == 0) {
            ESP_LOGE(TAG, "this build is too old for %s; not retrying",
                     g.cfg.server);
            esp_websocket_client_stop(g.ws);
        }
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

static void send_register(void)
{
    cJSON *reg = cJSON_CreateObject();
    cJSON_AddStringToObject(reg, "type", "register");
    cJSON_AddStringToObject(reg, "uid", g.cfg.uid);
    cJSON_AddStringToObject(reg, "public_key", g.cfg.public_key_b64);
    cJSON_AddNumberToObject(reg, "protocol", g.cfg.protocol_version);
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

    switch (id) {
    case WEBSOCKET_EVENT_CONNECTED:
        ESP_LOGI(TAG, "websocket up");
        /* Not CONNECTED yet: the device is not usable until `registered`. */
        send_register();
        break;

    case WEBSOCKET_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "websocket down");
        g.rx_len = 0;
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

    case WEBSOCKET_EVENT_ERROR:
        ESP_LOGE(TAG, "websocket error");
        break;

    default:
        break;
    }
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
        .reconnect_timeout_ms = 5000,
    };
    g.ws = esp_websocket_client_init(&ws_cfg);
    if (g.ws == NULL) {
        ESP_LOGE(TAG, "websocket init failed");
        return -1;
    }
    esp_websocket_register_events(g.ws, WEBSOCKET_EVENT_ANY, ws_event, NULL);
    ESP_LOGI(TAG, "%s", g.uri);
    return 0;
}

int bitbang_protocol_connect(void)
{
    if (g.ws == NULL) {
        return -1;
    }
    set_state(BITBANG_PROTO_CONNECTING);
    return esp_websocket_client_start(g.ws) == ESP_OK ? 0 : -1;
}

void bitbang_protocol_disconnect(void)
{
    if (g.ws) {
        esp_websocket_client_stop(g.ws);
    }
    set_state(BITBANG_PROTO_DISCONNECTED);
}

void bitbang_protocol_free(void)
{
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
