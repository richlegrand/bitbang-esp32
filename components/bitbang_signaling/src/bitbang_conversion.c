/*
 * BitBang JSON <-> webrtc_message_t.
 *
 * The SDK treats payload as an opaque blob and re-parses it downstream, so
 * this only has to classify the message and hand the original JSON through.
 * That is what apprtc_signaling does, and it is why no SDP is parsed here.
 */

#include <string.h>
#include <stdlib.h>
#include "cJSON.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "app_webrtc_if.h"
#include "bitbang_conversion.h"
#include "bitbang_verify.h"

static const char *TAG = "bitbang_conversion";

/* Payloads live in PSRAM: signaling traffic must not spend the ~280 KiB of
 * internal heap the WebRTC session needs. Freed by the caller after the
 * on_msg_received callback returns. */
static char *dup_psram(const char *src, size_t len)
{
    char *p = heap_caps_calloc(1, len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p) {
        memcpy(p, src, len);
    }
    return p;
}

int bitbang_json_to_webrtc_message(const char *json, size_t json_len,
                                   webrtc_message_t *out)
{
    if (json == NULL || out == NULL) {
        return -1;
    }

    cJSON *root = cJSON_Parse(json);
    if (root == NULL) {
        ESP_LOGE(TAG, "not JSON");
        return -1;
    }

    const cJSON *type = cJSON_GetObjectItem(root, "type");
    if (!cJSON_IsString(type)) {
        ESP_LOGE(TAG, "no 'type'");
        cJSON_Delete(root);
        return -1;
    }
    const char *t = cJSON_GetStringValue(type);

    memset(out, 0, sizeof(*out));

    /* BitBang addresses peers by client_id; the SDK calls it peer_client_id. */
    const cJSON *cid = cJSON_GetObjectItem(root, "client_id");
    if (cJSON_IsString(cid)) {
        strncpy(out->peer_client_id, cJSON_GetStringValue(cid),
                APP_WEBRTC_MAX_SIGNALING_CLIENT_ID_LEN);
        out->peer_client_id[APP_WEBRTC_MAX_SIGNALING_CLIENT_ID_LEN] = '\0';
    }

    if (strcmp(t, "request") == 0) {
        /* Not an SDP message. A connector has arrived and it is our turn to
         * offer -- which is exactly what TRIGGER_OFFER means to the SDK. */
        out->message_type = WEBRTC_MESSAGE_TYPE_TRIGGER_OFFER;
    } else if (strcmp(t, "answer") == 0) {
        out->message_type = WEBRTC_MESSAGE_TYPE_ANSWER;
    } else if (strcmp(t, "candidate") == 0) {
        out->message_type = WEBRTC_MESSAGE_TYPE_ICE_CANDIDATE;
    } else if (strcmp(t, "error") == 0) {
        const cJSON *m = cJSON_GetObjectItem(root, "message");
        ESP_LOGE(TAG, "server error: %s",
                 cJSON_IsString(m) ? cJSON_GetStringValue(m) : "(none)");
        cJSON_Delete(root);
        return -1;
    } else {
        /* registered, code_issued, pair_* and anything a newer server adds:
         * handled by the protocol layer, not the peer connection. */
        cJSON_Delete(root);
        return 1;
    }

    /* A candidate is the browser's RTCIceCandidateInit, carried as an object
     * under "candidate" -- the shape the outbound side below sends, and what
     * the browser and the Go connectors send. The SDK expects that object on
     * its own, so hand it just that. Given the whole envelope, the SDK's
     * parser (before the fork fixed it) read the nested object as the
     * candidate and left JSON on the end of every one.
     *
     * A connector that sends the candidate string itself, flat in the
     * envelope, already matches what the SDK parses, so that goes through
     * whole, as everything did before. */
    if (out->message_type == WEBRTC_MESSAGE_TYPE_ICE_CANDIDATE) {
        const cJSON *inner = cJSON_GetObjectItem(root, "candidate");
        const cJSON *str = cJSON_IsObject(inner)
                         ? cJSON_GetObjectItem(inner, "candidate") : inner;
        /* Firefox ends gathering with an empty candidate. Nothing to add,
         * and the SDK would report it as an error. */
        if (!cJSON_IsString(str) || cJSON_GetStringValue(str)[0] == '\0') {
            ESP_LOGD(TAG, "candidate with no candidate string; ignored");
            cJSON_Delete(root);
            return 1;
        }
    }
    if (out->message_type == WEBRTC_MESSAGE_TYPE_ICE_CANDIDATE &&
        cJSON_IsObject(cJSON_GetObjectItem(root, "candidate"))) {
        char *init = cJSON_PrintUnformatted(cJSON_GetObjectItem(root, "candidate"));
        if (init == NULL) {
            ESP_LOGE(TAG, "candidate: out of memory");
            cJSON_Delete(root);
            return -1;
        }
        out->payload = dup_psram(init, strlen(init));
        out->payload_len = (uint32_t) strlen(init);
        cJSON_free(init);
        if (out->payload == NULL) {
            ESP_LOGE(TAG, "payload alloc failed");
            cJSON_Delete(root);
            return -1;
        }
        cJSON_Delete(root);
        return 0;
    }

    out->payload = dup_psram(json, json_len);
    if (out->payload == NULL) {
        ESP_LOGE(TAG, "payload alloc failed (%u bytes)", (unsigned) json_len);
        cJSON_Delete(root);
        return -1;
    }
    out->payload_len = (uint32_t) json_len;

    cJSON_Delete(root);
    return 0;
}

char *bitbang_webrtc_message_to_json(const webrtc_message_t *msg)
{
    if (msg == NULL) {
        return NULL;
    }

    /* An outbound payload is already the JSON the SDK wants sent; the only
     * thing missing is BitBang's envelope. Parse it back so the two are
     * merged rather than nested. */
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return NULL;
    }

    switch (msg->message_type) {
    case WEBRTC_MESSAGE_TYPE_OFFER:
        cJSON_AddStringToObject(root, "type", "offer");
        break;
    case WEBRTC_MESSAGE_TYPE_ICE_CANDIDATE:
        cJSON_AddStringToObject(root, "type", "candidate");
        break;
    case WEBRTC_MESSAGE_TYPE_ANSWER:
        /* A device answers only when it did not offer. Left in so the case
         * is explicit rather than silently falling through to unsupported. */
        cJSON_AddStringToObject(root, "type", "answer");
        break;
    default:
        ESP_LOGW(TAG, "not sendable: message type %d", (int) msg->message_type);
        cJSON_Delete(root);
        return NULL;
    }

    if (msg->peer_client_id[0] != '\0') {
        cJSON_AddStringToObject(root, "client_id", msg->peer_client_id);
    }

    if (msg->payload != NULL && msg->payload_len > 0) {
        cJSON *inner = cJSON_ParseWithLength(msg->payload, msg->payload_len);
        if (inner != NULL) {
            /* Lift sdp / candidate up beside our envelope fields. */
            const cJSON *sdp = cJSON_GetObjectItem(inner, "sdp");
            if (cJSON_IsString(sdp)) {
                cJSON_AddStringToObject(root, "sdp", cJSON_GetStringValue(sdp));
            }
            if (msg->message_type == WEBRTC_MESSAGE_TYPE_ICE_CANDIDATE) {
                /* The whole object, not the string inside it. The SDK hands
                 * us {"candidate":"candidate:...","sdpMid":...,"sdpMLineIndex":...}
                 * and BitBang carries that object verbatim under "candidate",
                 * the same shape icehelper.CandidateMap produces on the Go
                 * side. Sending the bare string instead is accepted by the
                 * server and dropped by the browser, so the device's address
                 * never reaches it: no TURN permission gets installed, every
                 * relay check is discarded without a reply, and only a lucky
                 * direct hole-punch ever connects. */
                cJSON_AddItemToObject(root, "candidate", inner);
                inner = NULL;
            } else {
                const cJSON *cand = cJSON_GetObjectItem(inner, "candidate");
                if (cand != NULL) {
                    cJSON_AddItemToObject(root, "candidate",
                                          cJSON_Duplicate(cand, true));
                }
            }
            cJSON_Delete(inner);
        } else {
            /* Not JSON: for an offer the SDK may hand us bare SDP. */
            if (msg->message_type == WEBRTC_MESSAGE_TYPE_OFFER) {
                cJSON_AddStringToObject(root, "sdp", msg->payload);
            }
        }
    }

    if (msg->message_type == WEBRTC_MESSAGE_TYPE_OFFER) {
        /* The browser expects the field even when empty; a device with no
         * media still has to say so. */
        cJSON_AddItemToObject(root, "streams", cJSON_CreateObject());

        /* A fresh challenge per offer, which the answer's encrypted payload
         * has to name: a payload captured on its way out of the device page
         * is then good for this connection only. Without a peer to hold it
         * for there is nothing to answer it, so the offer goes without, and
         * only an old-form payload can answer it. */
        char challenge[BITBANG_CHALLENGE_B64_LEN];
        if (bitbang_verify_issue_challenge(msg->peer_client_id, challenge) == 0) {
            cJSON_AddStringToObject(root, "challenge", challenge);
        } else {
            ESP_LOGE(TAG, "offer has no peer; sent without a challenge");
        }
    }

    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}
