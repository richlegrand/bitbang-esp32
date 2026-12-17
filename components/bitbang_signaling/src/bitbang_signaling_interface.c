/*
 * The webrtc_signaling_client_if_t vtable for BitBang.
 *
 * Deliberately thin, like apprtc_signaling_interface.c: it adapts between
 * the SDK's callbacks and the protocol layer and holds no logic of its own.
 * One client per device, so the state is a file-scope singleton even though
 * the interface passes a handle -- the same shape the AppRTC port uses.
 */

#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "cJSON.h"
#include "app_webrtc_if.h"
#include "bitbang_signaling.h"
#include "bitbang_conversion.h"
#include "app_webrtc.h"
#include "bitbang_protocol.h"
#include "bitbang_verify.h"

static const char *TAG = "bitbang_signaling_if";

static struct {
    bitbang_signaling_config_t cfg;
    bool connected;
    webrtc_channel_role_type_t role;

    /* Offers are made on our own task, never on the websocket event task.
     * Creating a peer connection generates a DTLS certificate and starts
     * ICE -- seconds of work. Doing that inside the event callback holds
     * esp_websocket_client's task long enough to trip the interrupt
     * watchdog, which is what a crash right after "Creating KVS peer
     * connection" turned out to be. */
    QueueHandle_t offer_q;
    TaskHandle_t  offer_task;

    uint64_t custom_data;
    WEBRTC_STATUS (*on_msg_received)(uint64_t, webrtc_message_t *);
    WEBRTC_STATUS (*on_state_changed)(uint64_t, webrtc_signaling_state_t);
    WEBRTC_STATUS (*on_error)(uint64_t, WEBRTC_STATUS, char *, uint32_t);
} g;

/* The offer task's control block and stack. Outside g, which bbInit and
 * bbFree wipe: allocated once and reused by every init after, rather than
 * leaked by each free. */
static StaticTask_t *s_offer_tcb;
static void         *s_offer_stack;

static void on_dc_open(uint64_t custom, void *dc, const char *peer_id);
static void on_dc_message(uint64_t custom, void *dc, const char *peer_id,
                          bool is_binary, uint8_t *msg, uint32_t len);

/* Deep enough that a burst of browsers does not reach the drop rule below.
 *
 * Eight filled in 160 ms when three tabs reconnected together -- eleven ICE
 * candidates and a fresh request -- and what got dropped was an answer, which
 * ends that session with no recovery. Candidates arrive in bursts because a
 * browser gathers host, srflx and relay for every interface; the consumer runs
 * SetRemoteDescription and ICE setup, which is slow. So the producer is bursty
 * and the consumer is not, which is what a queue is for, and eight was not
 * enough of one.
 *
 * Each slot is a length and a pointer. The JSON is in PSRAM already, so this is
 * a few hundred bytes of internal RAM. */
#define BB_OFFER_Q_LEN     32
/* Creating a peer connection is the deepest thing this component does:
 * DTLS setup, the ICE agent, and SDP generation. 8 KB corrupted the
 * scheduler's lists silently; 16 KB tripped the canary by name. The stack
 * lives in PSRAM, so headroom is nearly free.
 *
 * Measured peak is 19,088 bytes, identical across 462 samples, so 48K is
 * about 2.6x what the offer path needs. Kept anyway: the high-water mark
 * only covers paths actually exercised, and reclaiming 16K of an 8MB pool
 * buys nothing. The mark is logged after each offer, so a deeper path
 * would show up rather than corrupt something. */
#define BB_OFFER_STACK     (48 * 1024)
#define BB_OFFER_PRIO      5

typedef struct {
    char  *json;   /* PSRAM, owned by the worker */
    size_t len;
} bb_work_t;

/* Tell one peer that its connection attempt was refused, and why.
 *
 * The same envelope the server already relays for answers and candidates:
 * a type, the client it is meant for, and a short machine-readable reason
 * the browser maps to something a person can read. Best effort -- if this
 * cannot be sent the browser falls back to timing out, which is exactly
 * where it was before. */
static void send_peer_error(const char *peer_id, const char *reason)
{
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return;
    }
    cJSON_AddStringToObject(root, "type", "error");
    cJSON_AddStringToObject(root, "client_id", peer_id ? peer_id : "");
    cJSON_AddStringToObject(root, "message", reason);

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json == NULL) {
        return;
    }
    if (bitbang_protocol_send(json, strlen(json)) != 0) {
        ESP_LOGW(TAG, "could not tell %s about %s", peer_id ? peer_id : "?", reason);
    }
    free(json);
}

static void offer_task_fn(void *arg)
{
    (void) arg;
    bb_work_t w;
    for (;;) {
        if (xQueueReceive(g.offer_q, &w, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        webrtc_message_t msg;
        const char *w_json_for_verify = w.json;
        size_t      w_len_for_verify  = w.len;
        int rc = bitbang_json_to_webrtc_message(w.json, w.len, &msg);
        if (rc != 0) {
            if (rc < 0 && g.on_error) {
                g.on_error(g.custom_data, WEBRTC_STATUS_INTERNAL_ERROR,
                           "signaling message rejected", 0);
            }
            free(w.json);
            continue;
        }

        if (msg.message_type == WEBRTC_MESSAGE_TYPE_ANSWER) {
            /* Decrypt and check the verify payload before the SDK sets the
             * remote description, so a bad access code never reaches the
             * peer connection. The nonce is held for the data channel. */
            int vrc = bitbang_verify_handle_answer(w_json_for_verify, w_len_for_verify);
            if (vrc != 0) {
                ESP_LOGE(TAG, "verify failed; dropping answer from %s",
                         msg.peer_client_id);
                /* A wrong code is the person's to fix, so say so rather than
                 * leave the page waiting out its timeout. Other failures stay
                 * in the log. */
                if (vrc == BITBANG_VERIFY_BAD_CODE) {
                    send_peer_error(msg.peer_client_id, "bad_code");
                } else if (vrc == BITBANG_VERIFY_SHARE_OFF) {
                    send_peer_error(msg.peer_client_id, "share_off");
                }
                free(msg.payload);
                free(w.json);
                continue;
            }
            /* Registered before the SDK processes the answer, so the open
             * callback cannot fire before there is something to receive it. */
            app_webrtc_set_data_channel_callbacks(msg.peer_client_id,
                                                  on_dc_open, on_dc_message, 0);
            if (g.on_msg_received) {
                g.on_msg_received(g.custom_data, &msg);
            }
        } else if (msg.message_type == WEBRTC_MESSAGE_TYPE_TRIGGER_OFFER) {
            /* app_webrtc has no handler for TRIGGER_OFFER -- it exists only
             * for split mode, where one chip tells another to offer. The
             * public entry point is app_webrtc_trigger_offer. */
            ESP_LOGD(TAG, "offering to %s", msg.peer_client_id);
            int orc = app_webrtc_trigger_offer(msg.peer_client_id);
            if (orc == WEBRTC_STATUS_SESSIONS_FULL) {
                /* Said, rather than left for the browser to time out and
                 * report the device as not responding: it is responding, it
                 * just has no room. Other failures are internal and stay in
                 * the log. */
                ESP_LOGW(TAG, "refusing %s: every session slot in use", msg.peer_client_id);
                send_peer_error(msg.peer_client_id, "device_busy");
            } else if (orc != 0) {
                ESP_LOGE(TAG, "trigger_offer failed: %d", orc);
            }
        } else if (g.on_msg_received) {
            g.on_msg_received(g.custom_data, &msg);
        }
        free(msg.payload);
        free(w.json);

        ESP_LOGD(TAG, "signaling task stack: %u of %u bytes unused",
                 (unsigned) uxTaskGetStackHighWaterMark(NULL),
                 (unsigned) BB_OFFER_STACK);
    }
}

/* -- who is connected --
 *
 * A peer counts from its bitBang channel opening, the point a browser has
 * actually got through, to the SDK reporting it gone. Eight slots against a
 * cap of a few sessions; a departure reported twice, or for a peer never
 * counted, finds nothing to remove. */

#define SESSION_SLOTS 8

static char s_session[SESSION_SLOTS][APP_WEBRTC_MAX_SIGNALING_CLIENT_ID_LEN + 1];
static portMUX_TYPE s_session_lock = portMUX_INITIALIZER_UNLOCKED;

static void session_add(const char *peer)
{
    portENTER_CRITICAL(&s_session_lock);
    int free_at = -1;
    bool have = false;
    for (int i = 0; i < SESSION_SLOTS && !have; i++) {
        if (s_session[i][0] == '\0') {
            if (free_at < 0) {
                free_at = i;
            }
        } else if (strcmp(s_session[i], peer) == 0) {
            have = true;
        }
    }
    if (!have && free_at >= 0) {
        strlcpy(s_session[free_at], peer, sizeof(s_session[free_at]));
    }
    portEXIT_CRITICAL(&s_session_lock);
}

static void session_remove(const char *peer)
{
    portENTER_CRITICAL(&s_session_lock);
    for (int i = 0; i < SESSION_SLOTS; i++) {
        if (strcmp(s_session[i], peer) == 0) {
            s_session[i][0] = '\0';
        }
    }
    portEXIT_CRITICAL(&s_session_lock);
}

int bitbang_signaling_sessions(void)
{
    int n = 0;
    portENTER_CRITICAL(&s_session_lock);
    for (int i = 0; i < SESSION_SLOTS; i++) {
        n += s_session[i][0] != '\0';
    }
    portEXIT_CRITICAL(&s_session_lock);
    return n;
}

/* -- data channel -- */

static void on_dc_open(uint64_t custom, void *dc, const char *peer_id)
{
    (void) custom;
    const char *label = app_webrtc_data_channel_label(dc);
    ESP_LOGI(TAG, "data channel '%s' open for %s",
             label ? label : "?", peer_id ? peer_id : "?");

    /* Only the SWSP channel gets the verify handshake. With more than one
     * channel this fires once per channel, and sending the reply on the wrong
     * one leaves the browser holding its page forever. A device that declared
     * nothing gets one channel named "bitbang", so the unlabelled case is the
     * same channel by another route. */
    if (label == NULL || strcmp(label, BITBANG_SWSP_CHANNEL) == 0) {
        if (peer_id != NULL) {
            session_add(peer_id);
        }
        bitbang_verify_send_reply(peer_id, dc);
        return;
    }

    bitbang_channel_open_fn fn = bitbang_get_channel_open_handler();
    if (fn != NULL) {
        fn(dc, label, peer_id);
    }
}

/* The SDK reports peer disconnects as events, which is the only departure
 * notice available: its data channel close callback exists as a type and is
 * documented as not supported.
 *
 * DISCONNECTED and FAILED both arrive here as the same event, which is what a
 * holder of resources wants -- a peer that failed and a peer that left are
 * equally gone. */
static void on_webrtc_event(app_webrtc_event_data_t *ev, void *ctx)
{
    (void) ctx;
    if (ev == NULL || ev->event_id != APP_WEBRTC_EVENT_PEER_DISCONNECTED) {
        return;
    }
    if (ev->peer_id[0] == '\0') {
        /* Bridge mode raises this with no peer named. Nothing to release. */
        return;
    }

    session_remove(ev->peer_id);
    /* The application's handler and any component's. */
    bitbang_peer_gone_notify(ev->peer_id);
}

static void on_dc_message(uint64_t custom, void *dc, const char *peer_id,
                          bool is_binary, uint8_t *msg, uint32_t len)
{
    (void) custom; (void) dc; (void) peer_id; (void) is_binary;
    /* Every frame's header, at DEBUG: stream id, flags, length. */
    if (len >= 8) {
        uint32_t sid = msg[0] | (msg[1] << 8) | (msg[2] << 16) | ((uint32_t) msg[3] << 24);
        uint16_t flags = msg[4] | (msg[5] << 8);
        uint16_t plen  = msg[6] | (msg[7] << 8);
        ESP_LOGD(TAG, "swsp in: stream=%u flags=0x%04x len=%u (%u bytes total)",
                 (unsigned) sid, flags, plen, (unsigned) len);
        if (sid == 0) {
            bitbang_swsp_handle_control(peer_id, dc, msg, len);
        } else if (!bitbang_swsp_peer_authed(peer_id)) {
            /* No PIN yet: nothing on any stream does any work. See "the PIN"
             * in bitbang_verify.c. */
            ESP_LOGW(TAG, "stream %u from %s before the PIN; dropped",
                     (unsigned) sid, peer_id);
        } else {
            /* The bridge wants every frame on a stream, not just the SYN --
             * a request body arrives as DAT frames after it. Without a
             * bridge, only the SYN means anything to the built-in answer. */
            bitbang_swsp_stream_fn fn = bitbang_swsp_get_stream_handler();
            if (fn != NULL) {
                /* plen, not len - 8: the header's length is authoritative
                 * and a frame can arrive with padding after it. */
                size_t avail = len - 8;
                fn(peer_id, dc, sid, flags, msg + 8,
                   plen < avail ? plen : avail);
            } else if (flags & 0x0001) {
                bitbang_http_handle_request(peer_id, dc, sid, msg, len);
            }
        }
    } else {
        ESP_LOGI(TAG, "swsp in: runt frame, %u bytes", (unsigned) len);
    }
}

/* -- callbacks from the protocol layer -- */

/* Is this message an ICE candidate?
 *
 * The distinction the drop rule needs: a lost candidate costs nothing, since a
 * browser sends many and ICE retries, while a lost answer ends the session with
 * nothing to notice it.
 *
 * Scanned rather than parsed, because this runs on the websocket task -- the
 * task whose 4 KB stack is the reason messages are queued instead of handled
 * here. Tolerant of whitespace around the colon so that a server that starts
 * pretty-printing does not silently turn every answer into a droppable
 * candidate, which is exactly the failure this exists to prevent. */
static bool is_candidate(const char *json)
{
    const char *p = strstr(json, "\"type\"");
    if (p == NULL) {
        return false;   /* unknown: treat as worth keeping */
    }
    p += 6;
    while (*p == ' ' || *p == '\t') p++;
    if (*p++ != ':') return false;
    while (*p == ' ' || *p == '\t') p++;
    if (*p++ != '"') return false;
    return strncmp(p, "candidate\"", 10) == 0;
}


static void on_ws_message(const char *json, size_t len, void *user)
{
    (void) user;

    /* Copy and queue, nothing else. Answers and candidates reach the peer
     * connection, and SetRemoteDescription plus ICE setup is far more than
     * esp_websocket_client's task can carry -- it gets 4 KB by default, and
     * doing the work here overflowed it. */
    bb_work_t w;
    w.len  = len;
    w.json = heap_caps_calloc(1, len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (w.json == NULL) {
        ESP_LOGE(TAG, "no memory for %u-byte message", (unsigned) len);
        return;
    }
    memcpy(w.json, json, len);

    if (g.offer_q == NULL) {
        free(w.json);
        return;
    }
    if (xQueueSend(g.offer_q, &w, 0) == pdTRUE) {
        return;
    }

    /* Full. Something has to go, and which one is not arbitrary.
     *
     * The type is named in the log because the old message was not: "signaling
     * queue full; dropping message" meant reading the surrounding hundred lines
     * to work out that an answer had been lost. */
    if (is_candidate(w.json)) {
        ESP_LOGW(TAG, "signaling queue full; dropped a candidate");
        free(w.json);
        return;
    }

    /* An offer, an answer or a request. Make room by taking the oldest, which
     * is a candidate in every case this has been seen in. */
    bb_work_t old_item;
    if (xQueueReceive(g.offer_q, &old_item, 0) == pdTRUE) {
        if (is_candidate(old_item.json)) {
            ESP_LOGW(TAG, "signaling queue full; dropped a queued candidate "
                          "to make room for a control message");
            free(old_item.json);
            if (xQueueSend(g.offer_q, &w, 0) == pdTRUE) {
                return;
            }
        } else {
            /* Thirty-two control messages outstanding means something is wrong
             * that this cannot fix. Put it back -- at the tail, which delays it
             * rather than losing it -- and drop the arrival. */
            if (xQueueSend(g.offer_q, &old_item, 0) != pdTRUE) {
                free(old_item.json);
            }
        }
    }
    ESP_LOGE(TAG, "signaling queue full; dropped a control message -- "
                  "that session will not connect");
    free(w.json);
}

static void on_ws_state(bitbang_protocol_state_t state, void *user)
{
    (void) user;
    g.connected = (state == BITBANG_PROTO_CONNECTED);

    if (g.on_state_changed == NULL) {
        return;
    }
    webrtc_signaling_state_t s;
    switch (state) {
    case BITBANG_PROTO_CONNECTING:   s = WEBRTC_SIGNALING_STATE_CONNECTING; break;
    case BITBANG_PROTO_CONNECTED:    s = WEBRTC_SIGNALING_STATE_CONNECTED;  break;
    case BITBANG_PROTO_DISCONNECTED: s = WEBRTC_SIGNALING_STATE_DISCONNECTED; break;
    default:                         s = WEBRTC_SIGNALING_STATE_DISCONNECTED; break;
    }
    g.on_state_changed(g.custom_data, s);
}

/* -- the interface -- */

/* Stop the offer task and drop its queue, leaving the task's buffers free to
 * reuse at once.
 *
 * vTaskDelete alone isn't enough for that: a task deleted while it runs on
 * the other core is only cleaned up later, by the idle task, and a new task
 * built on the same buffers before then would be the one cleaned up. So it is
 * suspended first and waited off every core, which makes the delete finish
 * before it returns -- what vTaskDeleteWithCaps does for the same reason. */
static void offer_task_end(void)
{
    TaskHandle_t t = g.offer_task;
    if (t != NULL && t != xTaskGetCurrentTaskHandle()) {
        vTaskSuspend(t);
        for (;;) {
            bool running = false;
            for (int core = 0; core < configNUMBER_OF_CORES; core++) {
                running |= xTaskGetCurrentTaskHandleForCore(core) == t;
            }
            if (!running) {
                break;
            }
            taskYIELD();
        }
        vTaskDelete(t);
    }
    g.offer_task = NULL;
    if (g.offer_q != NULL) {
        bb_work_t w;
        while (xQueueReceive(g.offer_q, &w, 0) == pdTRUE) {
            free(w.json);
        }
        vQueueDelete(g.offer_q);
        g.offer_q = NULL;
    }
}

static WEBRTC_STATUS bbInit(void *signaling_cfg, void **ppClient)
{
    if (signaling_cfg == NULL || ppClient == NULL) {
        return WEBRTC_STATUS_NULL_ARG;
    }
    const bitbang_signaling_config_t *cfg = signaling_cfg;
    if (cfg->server == NULL || cfg->uid == NULL || cfg->public_key_b64 == NULL) {
        ESP_LOGE(TAG, "server, uid and public_key_b64 are all required");
        return WEBRTC_STATUS_INVALID_ARG;
    }

    /* An init without a free in between would otherwise build a new task on
     * the buffers the old one is still running on. */
    offer_task_end();
    memset(&g, 0, sizeof(g));
    g.cfg = *cfg;
    /* VIEWER, not MASTER. The enum names who starts the SDP exchange, not
     * who gets reached: in KVS the viewer offers and the master answers. A
     * BitBang device offers, so it is the viewer here even though it is the
     * end someone connects to. */
    g.role = WEBRTC_CHANNEL_ROLE_TYPE_VIEWER;

    g.offer_q = xQueueCreate(BB_OFFER_Q_LEN, sizeof(bb_work_t));
    if (g.offer_q == NULL) {
        ESP_LOGE(TAG, "offer queue alloc failed");
        return WEBRTC_STATUS_INTERNAL_ERROR;
    }
    /* Stack in PSRAM, control block internal -- the allocation the SDK uses
     * for its own task, so 16 KB does not come out of the internal heap the
     * session needs.
     *
     * MALLOC_CAP_8BIT on both: on the original ESP32, MALLOC_CAP_INTERNAL
     * alone can return spare IRAM, which takes only 32-bit accesses, and the
     * first byte FreeRTOS writes into the TCB faults (LoadStoreError). */
    if (s_offer_tcb == NULL) {
        s_offer_tcb = heap_caps_calloc(1, sizeof(StaticTask_t),
                                       MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (s_offer_stack == NULL) {
        s_offer_stack = heap_caps_calloc_prefer(1, BB_OFFER_STACK, 2,
                                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                                MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (s_offer_tcb == NULL || s_offer_stack == NULL) {
        ESP_LOGE(TAG, "offer task buffers alloc failed");
        offer_task_end();
        return WEBRTC_STATUS_NOT_ENOUGH_MEMORY;
    }
    g.offer_task = xTaskCreateStatic(offer_task_fn, "bb_offer", BB_OFFER_STACK,
                                     NULL, BB_OFFER_PRIO,
                                     (StackType_t *) s_offer_stack, s_offer_tcb);
    if (g.offer_task == NULL) {
        ESP_LOGE(TAG, "offer task create failed");
        offer_task_end();
        return WEBRTC_STATUS_INTERNAL_ERROR;
    }

    /* The SDK doesn't call free after a failed init, so undo it here: a
     * retry must not find the task still running on its buffers. */
    if (bitbang_protocol_init(&g.cfg, on_ws_message, on_ws_state, NULL) != 0) {
        bitbang_protocol_free();
        offer_task_end();
        return WEBRTC_STATUS_INTERNAL_ERROR;
    }

    /* Not fatal if it fails: everything else works, components just go back
       to inferring a departure from a send that failed. */
    if (app_webrtc_register_event_callback(on_webrtc_event, NULL) != 0) {
        ESP_LOGW(TAG, "peer disconnect events unavailable; "
                      "slots will only be reclaimed when a send fails");
    }

    *ppClient = &g;
    ESP_LOGI(TAG, "initialized for uid %s on %s", cfg->uid, cfg->server);
    return WEBRTC_STATUS_SUCCESS;
}

static WEBRTC_STATUS bbConnect(void *pClient)
{
    if (pClient == NULL) {
        return WEBRTC_STATUS_NULL_ARG;
    }
    return bitbang_protocol_connect() == 0 ? WEBRTC_STATUS_SUCCESS
                                           : WEBRTC_STATUS_INTERNAL_ERROR;
}

static WEBRTC_STATUS bbDisconnect(void *pClient)
{
    if (pClient == NULL) {
        return WEBRTC_STATUS_NULL_ARG;
    }
    bitbang_protocol_disconnect();
    g.connected = false;
    return WEBRTC_STATUS_SUCCESS;
}

static WEBRTC_STATUS bbSendMessage(void *pClient, webrtc_message_t *pMessage)
{
    if (pClient == NULL || pMessage == NULL) {
        return WEBRTC_STATUS_NULL_ARG;
    }

    char *json = bitbang_webrtc_message_to_json(pMessage);
    if (json == NULL) {
        return WEBRTC_STATUS_INVALID_ARG;
    }

    /* Our own candidates leave through here and nowhere else, so this is the
     * only place they can be observed. Kept at DEBUG: this runs on the KVS
     * ICE agent's timer-queue task, the same task driving gathering and
     * connectivity checks, and a synchronous serial write per candidate has
     * no business on that path when we are not watching. Raise the level for
     * this tag to see them. */
    if (pMessage->message_type == WEBRTC_MESSAGE_TYPE_ICE_CANDIDATE) {
        ESP_LOGD(TAG, "local candidate: %.120s",
                 pMessage->payload ? pMessage->payload : "(none)");
    } else {
        ESP_LOGD(TAG, "-> type %d to %s", (int) pMessage->message_type,
                 pMessage->peer_client_id);
    }

    /* 0 sent, 1 queued while reconnecting -- both are success, matching the
     * contract the AppRTC port established. */
    int rc = bitbang_protocol_send(json, strlen(json));
    cJSON_free(json);

    if (rc != 0 && rc != 1) {
        ESP_LOGE(TAG, "send failed: %d", rc);
        return WEBRTC_STATUS_INTERNAL_ERROR;
    }
    return WEBRTC_STATUS_SUCCESS;
}

static WEBRTC_STATUS bbFree(void *pClient)
{
    if (pClient == NULL) {
        return WEBRTC_STATUS_NULL_ARG;
    }
    bitbang_protocol_free();
    offer_task_end();
    memset(&g, 0, sizeof(g));
    return WEBRTC_STATUS_SUCCESS;
}

static WEBRTC_STATUS bbSetCallbacks(void *pClient, uint64_t customData,
        WEBRTC_STATUS (*on_msg)(uint64_t, webrtc_message_t *),
        WEBRTC_STATUS (*on_state)(uint64_t, webrtc_signaling_state_t),
        WEBRTC_STATUS (*on_err)(uint64_t, WEBRTC_STATUS, char *, uint32_t))
{
    if (pClient == NULL) {
        return WEBRTC_STATUS_NULL_ARG;
    }
    g.custom_data     = customData;
    g.on_msg_received = on_msg;
    g.on_state_changed = on_state;
    g.on_error        = on_err;
    return WEBRTC_STATUS_SUCCESS;
}

static WEBRTC_STATUS bbSetRoleType(void *pClient, webrtc_channel_role_type_t role)
{
    if (pClient == NULL) {
        return WEBRTC_STATUS_NULL_ARG;
    }
    if (role != WEBRTC_CHANNEL_ROLE_TYPE_VIEWER) {
        /* The device generates the offer, which is the viewer's job in this
         * SDK. Answering instead would leave both ends waiting. */
        ESP_LOGD(TAG, "forcing VIEWER; a bitBang device offers");
        role = WEBRTC_CHANNEL_ROLE_TYPE_VIEWER;
    }
    g.role = role;
    return WEBRTC_STATUS_SUCCESS;
}

static WEBRTC_STATUS bbGetIceServers(void *pClient, uint32_t *pCount, void *pArray)
{
    if (pClient == NULL || pCount == NULL) {
        return WEBRTC_STATUS_NULL_ARG;
    }
    /* They arrive on `request`, not on `registered`, and the protocol layer
     * stashes them there. Same list a Go listener gets. */
    return bitbang_protocol_get_ice_servers(pCount, pArray) == 0
               ? WEBRTC_STATUS_SUCCESS
               : WEBRTC_STATUS_INTERNAL_ERROR;
}

/* Without this slot the SDK never asks us for servers at all: it sets one
 * hardcoded public STUN, looks for a refresh hook, finds none, and logs
 * "Will use default STUN only". app_webrtc_update_ice_servers is what calls
 * back into get_ice_servers and pushes the result onto live sessions.
 *
 * Called from inside the offer and answer paths, so this runs on those
 * tasks. It takes no lock the caller holds, and the caller has already made
 * the same set_ice_servers call with its default one line earlier. */
__attribute__((unused))
static WEBRTC_STATUS bbRefreshIceConfiguration(void *pClient)
{
    if (pClient == NULL) {
        return WEBRTC_STATUS_NULL_ARG;
    }
    return app_webrtc_update_ice_servers();
}

static webrtc_signaling_client_if_t g_if = {
    .init           = bbInit,
    .connect        = bbConnect,
    .disconnect     = bbDisconnect,
    .send_message   = bbSendMessage,
    .free           = bbFree,
    .set_callbacks  = bbSetCallbacks,
    .set_role_type  = bbSetRoleType,
    .get_ice_servers = bbGetIceServers,
    /* Off while we find out whether it caused a regression. With it, the
     * device gathers against turn.bitba.ng and 0 of 4 connections came
     * up; without it the SDK's own default STUN is used and 7 of 8 did.
     * bbGetIceServers stays implemented -- unhooked, nothing calls it. */
    /* .refresh_ice_configuration = bbRefreshIceConfiguration, */
};

webrtc_signaling_client_if_t *bitbang_signaling_client_if_get(void)
{
    return &g_if;
}
