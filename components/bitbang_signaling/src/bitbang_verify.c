/*
 * Bidirectional verify: proving to the browser that this device holds the
 * private key its UID was derived from.
 *
 * Each offer carries a fresh challenge. The browser puts {fp, nonce, code,
 * challenge} in the answer, RSA-OAEP encrypted to our public key. We decrypt
 * it, check the access code, then that the payload is this connection's: its
 * challenge is the one our offer carried, and fp is the answer SDP's DTLS
 * fingerprint (verify_binding.c). The moment the data channel opens we send
 * sha256(nonce) back as a stream-0 SYN frame. Until that frame arrives the
 * browser shows nothing -- which is what makes a relay that swapped the
 * fingerprints visible.
 *
 * SWSP frame: 4-byte stream id, 2-byte flags, 2-byte length, all little
 * endian, then the payload.
 */

#include <string.h>
#include <stdlib.h>
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "mbedtls/base64.h"
#include "mbedtls/sha256.h"
#include "cJSON.h"
#include "app_webrtc.h"
#include "bitbang_identity.h"
#include "bitbang_verify.h"
#include "verify_binding.h"

static const char *TAG = "bitbang_verify";

#define SWSP_FLAG_SYN   0x0001
#define SWSP_FLAG_FIN   0x0004
#define SWSP_HEADER     8
#define SWSP_STREAM_CTL 0        /* stream 0 carries control */

/*
 * One pending verify per browser whose answer has been accepted and whose data
 * channel has not opened yet.
 *
 * This was a single struct, on the assumption that one browser connects at a
 * time. Two at once is ordinary -- two tabs, two people, or every open window
 * reloading together because the device has just reset -- and with one slot
 * the second answer overwrote the first's nonce. The first browser's channel
 * then opened, was sent the hash of the *second* browser's nonce, and closed
 * with "device identity could not be verified": a device that holds the right
 * key, reported to a person as possibly not being the device. The struct even
 * carried a `peer` field, but nothing ever compared it.
 *
 * Keyed by the client id the answer names, which is the same string the data
 * channel opens under. Written only once an answer is accepted, so a rejected
 * answer -- a wrong access code, a bad decrypt -- can no longer disturb another
 * browser's pending verify, which it could before because the peer was copied
 * in first. Locked, because answers arrive on the signaling task and channels
 * open on the WebRTC one.
 *
 * Four, against a cap of two sessions: the spare slots cover an answer whose
 * channel never opens, and if all four are somehow in use the oldest goes,
 * since a verify nobody has claimed in the time three more arrived is not
 * going to be.
 */
#define VERIFY_SLOTS 4

typedef struct {
    bool    used;
    int64_t at;                 /* esp_timer_get_time() when accepted */
    char    peer[APP_WEBRTC_MAX_SIGNALING_CLIENT_ID_LEN + 1];
    uint8_t nonce[64];
    size_t  nonce_len;
} pending_verify_t;

static pending_verify_t s_pending[VERIFY_SLOTS];
static portMUX_TYPE     s_pending_lock = portMUX_INITIALIZER_UNLOCKED;

/* Hold a verify for `peer`, replacing one already held for the same peer. */
static void pending_put(const char *peer, const uint8_t *nonce, size_t n)
{
    portENTER_CRITICAL(&s_pending_lock);
    pending_verify_t *slot = NULL;
    for (int i = 0; i < VERIFY_SLOTS && slot == NULL; i++) {
        if (s_pending[i].used && strcmp(s_pending[i].peer, peer) == 0) {
            slot = &s_pending[i];
        }
    }
    for (int i = 0; i < VERIFY_SLOTS && slot == NULL; i++) {
        if (!s_pending[i].used) {
            slot = &s_pending[i];
        }
    }
    if (slot == NULL) {
        slot = &s_pending[0];
        for (int i = 1; i < VERIFY_SLOTS; i++) {
            if (s_pending[i].at < slot->at) {
                slot = &s_pending[i];
            }
        }
    }
    slot->used = true;
    slot->at = esp_timer_get_time();
    strlcpy(slot->peer, peer, sizeof(slot->peer));
    memcpy(slot->nonce, nonce, n);
    slot->nonce_len = n;
    portEXIT_CRITICAL(&s_pending_lock);
}

/* Take the verify held for `peer`, if there is one. One use: a channel opening
 * twice for one answer should not be able to prove anything twice. */
static bool pending_take(const char *peer, uint8_t *nonce, size_t *n)
{
    bool found = false;
    portENTER_CRITICAL(&s_pending_lock);
    for (int i = 0; i < VERIFY_SLOTS; i++) {
        if (s_pending[i].used && strcmp(s_pending[i].peer, peer) == 0) {
            memcpy(nonce, s_pending[i].nonce, s_pending[i].nonce_len);
            *n = s_pending[i].nonce_len;
            s_pending[i].used = false;
            found = true;
            break;
        }
    }
    portEXIT_CRITICAL(&s_pending_lock);
    return found;
}

/*
 * The challenge each offer carried, per peer, until that peer's answer spends
 * it. Kept apart from s_pending, which holds only accepted answers: a
 * challenge is held from the offer, before anything has been accepted. The
 * same lock, the same keys, and the same reasoning about how many: four
 * against a cap of two sessions, oldest out if all are in use.
 */
typedef struct {
    bool    used;
    int64_t at;
    char    peer[APP_WEBRTC_MAX_SIGNALING_CLIENT_ID_LEN + 1];
    uint8_t bytes[VERIFY_CHALLENGE_LEN];
} held_challenge_t;

static held_challenge_t s_challenge[VERIFY_SLOTS];

int bitbang_verify_issue_challenge(const char *peer, char out[BITBANG_CHALLENGE_B64_LEN])
{
    if (peer == NULL || peer[0] == '\0') {
        return -1;
    }
    uint8_t c[VERIFY_CHALLENGE_LEN];
    esp_fill_random(c, sizeof(c));

    size_t olen = 0;
    if (mbedtls_base64_encode((unsigned char *) out, BITBANG_CHALLENGE_B64_LEN, &olen,
                              c, sizeof(c)) != 0) {
        return -1;
    }
    out[olen] = '\0';

    portENTER_CRITICAL(&s_pending_lock);
    held_challenge_t *slot = NULL;
    for (int i = 0; i < VERIFY_SLOTS && slot == NULL; i++) {
        if (s_challenge[i].used && strcmp(s_challenge[i].peer, peer) == 0) {
            slot = &s_challenge[i];
        }
    }
    for (int i = 0; i < VERIFY_SLOTS && slot == NULL; i++) {
        if (!s_challenge[i].used) {
            slot = &s_challenge[i];
        }
    }
    if (slot == NULL) {
        slot = &s_challenge[0];
        for (int i = 1; i < VERIFY_SLOTS; i++) {
            if (s_challenge[i].at < slot->at) {
                slot = &s_challenge[i];
            }
        }
    }
    slot->used = true;
    slot->at = esp_timer_get_time();
    strlcpy(slot->peer, peer, sizeof(slot->peer));
    memcpy(slot->bytes, c, sizeof(c));
    portEXIT_CRITICAL(&s_pending_lock);
    return 0;
}

/* Take the challenge held for `peer` out of its slot, if there is one. Called
 * as soon as that peer's answer arrives, whatever then happens to the answer,
 * so no second answer can name the same challenge. */
static bool challenge_take(const char *peer, uint8_t out[VERIFY_CHALLENGE_LEN])
{
    bool found = false;
    portENTER_CRITICAL(&s_pending_lock);
    for (int i = 0; i < VERIFY_SLOTS; i++) {
        if (s_challenge[i].used && strcmp(s_challenge[i].peer, peer) == 0) {
            memcpy(out, s_challenge[i].bytes, VERIFY_CHALLENGE_LEN);
            memset(s_challenge[i].bytes, 0, VERIFY_CHALLENGE_LEN);
            s_challenge[i].used = false;
            found = true;
            break;
        }
    }
    portEXIT_CRITICAL(&s_pending_lock);
    return found;
}

/*
 * Each verified peer's permission mask, from the code its answer carried
 * (device-access.md, *Authentication is separate from authorization*).
 *
 * Written when an answer is accepted, which is before the data channel opens
 * and so before any door can be asked; forgotten when the peer is gone. Eight,
 * against a cap of two sessions, for the same reason the verify slots have
 * spares: an answer whose channel never opens leaves an entry no departure will
 * clear. When all eight are in use the oldest goes, and a session that loses
 * its entry that way is left with no access, never someone else's.
 */
#define ACCESS_SLOTS 8

typedef struct {
    bool     used;
    int64_t  at;
    char     peer[APP_WEBRTC_MAX_SIGNALING_CLIENT_ID_LEN + 1];
    uint64_t mask;
} peer_access_t;

static peer_access_t s_access[ACCESS_SLOTS];

static void access_forget(const char *peer)
{
    if (peer == NULL) {
        return;
    }
    portENTER_CRITICAL(&s_pending_lock);
    for (int i = 0; i < ACCESS_SLOTS; i++) {
        if (s_access[i].used && strcmp(s_access[i].peer, peer) == 0) {
            memset(&s_access[i], 0, sizeof(s_access[i]));
        }
    }
    portEXIT_CRITICAL(&s_pending_lock);
}

static void access_put(const char *peer, uint64_t mask)
{
    static bool listening;
    if (!listening) {
        listening = bitbang_add_peer_gone_handler(access_forget) == ESP_OK;
    }
    portENTER_CRITICAL(&s_pending_lock);
    peer_access_t *slot = NULL;
    for (int i = 0; i < ACCESS_SLOTS && slot == NULL; i++) {
        if (s_access[i].used && strcmp(s_access[i].peer, peer) == 0) {
            slot = &s_access[i];
        }
    }
    for (int i = 0; i < ACCESS_SLOTS && slot == NULL; i++) {
        if (!s_access[i].used) {
            slot = &s_access[i];
        }
    }
    if (slot == NULL) {
        slot = &s_access[0];
        for (int i = 1; i < ACCESS_SLOTS; i++) {
            if (s_access[i].at < slot->at) {
                slot = &s_access[i];
            }
        }
    }
    slot->used = true;
    slot->at = esp_timer_get_time();
    strlcpy(slot->peer, peer, sizeof(slot->peer));
    slot->mask = mask;
    portEXIT_CRITICAL(&s_pending_lock);
}

int bitbang_verify_close_share_sessions(void)
{
    /* Copied out under the lock and closed after it: closing reports the
     * peer gone, which comes back here to forget it. */
    char peers[ACCESS_SLOTS][APP_WEBRTC_MAX_SIGNALING_CLIENT_ID_LEN + 1];
    int n = 0;
    portENTER_CRITICAL(&s_pending_lock);
    for (int i = 0; i < ACCESS_SLOTS; i++) {
        if (s_access[i].used && s_access[i].mask == BB_ACCESS_SHARE) {
            strlcpy(peers[n++], s_access[i].peer, sizeof(peers[0]));
        }
    }
    portEXIT_CRITICAL(&s_pending_lock);
    for (int i = 0; i < n; i++) {
        ESP_LOGI(TAG, "share link off: closing %s", peers[i]);
        app_webrtc_close_peer(peers[i]);
    }
    return n;
}

uint64_t bitbang_access_mask(const char *peer_id)
{
    if (peer_id == NULL) {
        return 0;
    }
    uint64_t mask = 0;
    portENTER_CRITICAL(&s_pending_lock);
    for (int i = 0; i < ACCESS_SLOTS; i++) {
        if (s_access[i].used && strcmp(s_access[i].peer, peer_id) == 0) {
            mask = s_access[i].mask;
            break;
        }
    }
    portEXIT_CRITICAL(&s_pending_lock);
    return mask;
}

int bitbang_verify_handle_answer(const char *answer_json, size_t len)
{
    int rc = -1;
    cJSON *root = cJSON_ParseWithLength(answer_json, len);
    if (root == NULL) {
        return -1;
    }

    const cJSON *enc = cJSON_GetObjectItem(root, "encrypted_request");
    const cJSON *cid = cJSON_GetObjectItem(root, "client_id");
    if (!cJSON_IsString(enc)) {
        /* Verify is required: a browser that sends no payload is either far
         * older than this device or not a browser. */
        ESP_LOGE(TAG, "answer carries no encrypted_request");
        goto done;
    }
    /* The key the pending verify is held under. The server stamps it on
     * every relayed message, so an answer without one is not from a server
     * this firmware knows how to talk to -- and a verify that cannot be
     * matched to a data channel is one that could be handed to the wrong
     * browser, which is the bug this used to have. */
    if (!cJSON_IsString(cid) || cJSON_GetStringValue(cid)[0] == '\0') {
        ESP_LOGE(TAG, "answer carries no client_id");
        goto done;
    }

    /* Spent by this answer whatever becomes of it, before anything can fail:
     * no second answer gets to name it. */
    uint8_t issued[VERIFY_CHALLENGE_LEN];
    bool have_issued = challenge_take(cJSON_GetStringValue(cid), issued);

    const cJSON *sdp = cJSON_GetObjectItem(root, "sdp");

    const char *b64 = cJSON_GetStringValue(enc);
    size_t b64_len = strlen(b64);

    uint8_t *ct = heap_caps_malloc(b64_len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint8_t *pt = heap_caps_malloc(512, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ct == NULL || pt == NULL) {
        ESP_LOGE(TAG, "no memory for verify payload");
        free(ct); free(pt);
        goto done;
    }

    size_t ct_len = 0;
    if (mbedtls_base64_decode(ct, b64_len, &ct_len,
                              (const unsigned char *) b64, b64_len) != 0) {
        ESP_LOGE(TAG, "encrypted_request is not base64");
        free(ct); free(pt);
        goto done;
    }

    int pt_len = bitbang_identity_decrypt_oaep(ct, ct_len, pt, 512);
    free(ct);
    if (pt_len < 0) {
        ESP_LOGE(TAG, "decrypt failed -- wrong key for this UID?");
        free(pt);
        goto done;
    }

    cJSON *req = cJSON_ParseWithLength((const char *) pt, pt_len);
    free(pt);
    if (req == NULL) {
        ESP_LOGE(TAG, "verify payload is not JSON");
        goto done;
    }

    const cJSON *code  = cJSON_GetObjectItem(req, "code");
    const cJSON *nonce = cJSON_GetObjectItem(req, "nonce");

    /* The code is checked before anything else, and a mismatch says nothing
     * about the fingerprint -- a wrong code must not reveal how far it got.
     * Against every code the device has, in constant time, so neither how
     * long it took nor which code a guess was near says anything.
     *
     * Which code it was decides the session's mask (bitbang_access.h), held
     * once the answer is accepted in full, below. */
    const char *codes[BB_CODE_COUNT];
    for (int i = 0; i < BB_CODE_COUNT; i++) {
        codes[i] = bitbang_identity_code((bb_code_role_t) i);
    }
    int role = cJSON_IsString(code)
        ? verify_code_lookup(cJSON_GetStringValue(code), codes, BB_CODE_COUNT) : -1;
    if (role < 0) {
        ESP_LOGE(TAG, "bad access code");
        cJSON_Delete(req);
        rc = BITBANG_VERIFY_BAD_CODE;
        goto done;
    }
    /* The right share code with the share link off: told apart from a wrong
     * code, since the link is fine and only switched off. A build without a
     * share link at all has none to switch, so there it's just wrong. */
    if (role == BB_CODE_SHARE && !bitbang_identity_share_on()) {
        ESP_LOGW(TAG, "share link is off; refusing %s", cJSON_GetStringValue(cid));
        cJSON_Delete(req);
#if CONFIG_BITBANG_SHARE_LINK
        rc = BITBANG_VERIFY_SHARE_OFF;
#else
        rc = BITBANG_VERIFY_BAD_CODE;
#endif
        goto done;
    }
    ESP_LOGI(TAG, "%s came in on the %s link", cJSON_GetStringValue(cid),
             role == BB_CODE_OWNER ? "owner" : "share");

    /* Then that the payload is this connection's: its form, its challenge,
     * and its fingerprint against the answer SDP's. */
    const char *why = NULL;
    binding_result_t bind = verify_check_binding(
        req, cJSON_IsString(sdp) ? cJSON_GetStringValue(sdp) : NULL,
        have_issued ? issued : NULL, &why);
    if (bind == BINDING_REJECT) {
        ESP_LOGE(TAG, "verify payload rejected for %s: %s",
                 cJSON_GetStringValue(cid), why);
        cJSON_Delete(req);
        goto done;
    }

    if (!cJSON_IsString(nonce)) {
        ESP_LOGE(TAG, "verify payload has no nonce");
        cJSON_Delete(req);
        goto done;
    }

    /* The nonce is base64 in the payload; the reply is base64 of its
     * sha-256, over the raw bytes. */
    uint8_t nbuf[64];
    size_t n = 0;
    const char *nb64 = cJSON_GetStringValue(nonce);
    if (mbedtls_base64_decode(nbuf, sizeof(nbuf), &n,
                              (const unsigned char *) nb64, strlen(nb64)) != 0) {
        ESP_LOGE(TAG, "nonce is not base64");
        cJSON_Delete(req);
        goto done;
    }
    cJSON_Delete(req);

    /* Only now, with the answer accepted in full, does anything get held. */
    pending_put(cJSON_GetStringValue(cid), nbuf, n);
    access_put(cJSON_GetStringValue(cid), bb_access_for_role(role));

    ESP_LOGD(TAG, "verify payload accepted (%u-byte nonce) for %s, code ok, %s",
             (unsigned) n, cJSON_GetStringValue(cid),
             bind == BINDING_OK ? "challenge and fingerprint ok" : "fingerprint ok");
    rc = 0;

done:
    cJSON_Delete(root);
    return rc;
}

int bitbang_verify_send_reply(const char *peer_id, void *data_channel)
{
    uint8_t nonce[64];
    size_t  nonce_len = 0;

    /* The verify for *this* browser, or none. There is no fallback to some
     * other held verify: answering with the wrong browser's nonce is exactly
     * the failure this is here to rule out, and a browser that gets no reply
     * closes, which is the honest outcome. */
    if (peer_id == NULL || !pending_take(peer_id, nonce, &nonce_len)) {
        ESP_LOGE(TAG, "data channel open for %s but no verify is held for it; "
                      "not replying, the browser will close",
                 peer_id ? peer_id : "an unnamed peer");
        return -1;
    }

    uint8_t digest[32];
    mbedtls_sha256(nonce, nonce_len, digest, 0);

    char hash_b64[64];
    size_t hb = 0;
    if (mbedtls_base64_encode((unsigned char *) hash_b64, sizeof(hash_b64), &hb,
                              digest, sizeof(digest)) != 0) {
        return -1;
    }
    hash_b64[hb] = '\0';

    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "type", "verify_nonce_hash");
    cJSON_AddStringToObject(o, "hash", hash_b64);
    char *payload = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    if (payload == NULL) {
        return -1;
    }
    size_t plen = strlen(payload);

    uint8_t *frame = malloc(SWSP_HEADER + plen);
    if (frame == NULL) {
        cJSON_free(payload);
        return -1;
    }
    /* stream id (LE32) | flags (LE16) | length (LE16) | payload */
    frame[0] = SWSP_STREAM_CTL & 0xff; frame[1] = 0; frame[2] = 0; frame[3] = 0;
    frame[4] = SWSP_FLAG_SYN & 0xff;   frame[5] = (SWSP_FLAG_SYN >> 8) & 0xff;
    frame[6] = plen & 0xff;            frame[7] = (plen >> 8) & 0xff;
    memcpy(frame + SWSP_HEADER, payload, plen);
    cJSON_free(payload);

    WEBRTC_STATUS st = app_webrtc_send_data_channel_message(
        peer_id, data_channel, true, frame, SWSP_HEADER + plen);
    free(frame);

    if (st != WEBRTC_STATUS_SUCCESS) {
        ESP_LOGE(TAG, "sending verify reply failed: %d", (int) st);
        return -1;
    }
    ESP_LOGD(TAG, "verify_nonce_hash sent to %s (%u bytes)",
             peer_id, (unsigned) (SWSP_HEADER + plen));
    return 0;
}

void bitbang_verify_reset(void)
{
    portENTER_CRITICAL(&s_pending_lock);
    memset(s_pending, 0, sizeof(s_pending));
    memset(s_challenge, 0, sizeof(s_challenge));
    memset(s_access, 0, sizeof(s_access));
    portEXIT_CRITICAL(&s_pending_lock);
}


/* -- the stream-0 handshake --
 *
 * After verify the browser sends `connect` on stream 0 and waits for
 * `ready`. The reply names the SWSP version and the capabilities this
 * device serves; an empty list is legal and gets the browser's "nothing to
 * render" page, which is exactly what a device with no handlers should
 * produce.
 */

/* Reported to whoever queued the frame, because bitbang_swsp_send_frame
 * returns as soon as the frame is queued -- long before the send is tried. A
 * caller with no other signal will happily keep feeding a peer that is gone. */
static bitbang_send_failed_fn s_send_failed_fn;
static uint32_t s_send_fail_run;

void bitbang_swsp_set_send_failed_handler(bitbang_send_failed_fn fn)
{
    s_send_failed_fn = fn;
}

/* Every frame on the SWSP channel goes through one sender task.
 *
 * Not every frame on the connection. A media channel is declared separately --
 * cam/video is unordered with no retransmits -- and its sender writes to it
 * directly. Queueing droppable frames behind 8 KB slots would put back the
 * standing latency the transport work removed, so it should not use this.
 *
 * Why a queue rather than a mutex around the send: serialising with a lock
 * puts the data-channel receive task behind whatever a worker is doing, and
 * that task is the one processing the browser's SACKs and keepalives. Stall it
 * long enough streaming a large response and the association times out -- the
 * browser sees the channel close while the device, which never blocked on
 * anything, sees a healthy session and keeps logging heap stats. A queue gives
 * ordering without that coupling: producers hand over a copy and move on, and
 * the depth bounds how far ahead they can run.
 *
 * It used to say sends had to be serialised at all, because
 * sctpSessionWriteMessage built its parameters in pSctpSession->spa, shared
 * across the session, so two senders overwrote each other's stream id and
 * payload type. Our fork moved spa onto the stack, which is what makes the
 * direct video path safe alongside this one. */
/* Four, not thirty-two.
 *
 * This queue is pure latency when it is full. At 8200 bytes a slot, 32 slots
 * hold 262 KB, which at the rate this link carries is most of a second of
 * video sitting in RAM going stale. Four slots hold 33 KB, about a tenth of a
 * second, which is enough to absorb jitter between the producer and the sender
 * task without storing a backlog.
 *
 * It only fills when the producer outruns the transport, which the byte-rate
 * cap is there to prevent -- so this is what bounds the damage when the link
 * degrades below what the cap assumed. */
#define BB_SEND_Q_DEPTH   4

/* app_webrtc_send_data_channel_message descends through SCTP and DTLS, and
 * 4K overflowed on the second frame -- the same lesson the offer task
 * taught. PSRAM, as there, so headroom costs nothing; the high-water mark
 * is logged so this stays a measurement. */
#define BB_SEND_STACK     (24 * 1024)

typedef struct {
    char     peer[64];
    void    *dc;
    uint8_t *frame;    /* PSRAM, owned by the sender once queued */
    size_t   len;
} bb_send_item_t;

static QueueHandle_t s_send_q;
static StaticTask_t  s_send_tcb;
static StackType_t  *s_send_stack;

/* After a failed send: is anything of ours reaching this peer at all?
 *
 * A send fails when the transport's buffer stayed full for its whole wait,
 * which a slow link does too. What a dead one does and a slow one does not is
 * leave the peer's acknowledgement where it was: on 2026-11-15 an S3-EYE
 * session sat like that for hours, its replies queued behind 22
 * unacknowledged chunks while the browser's requests kept arriving, so the
 * page saw only timeouts and never a closed connection to reconnect from.
 * Closing it here is what hands the page that event. The video stream applies
 * the same rule to its subscribers (bitbang_stream.c, still_listening); this
 * covers a session with no stream open. */
static void close_if_dead(const char *peer, void *dc)
{
    app_webrtc_link_t l;
    if (peer[0] == '\0' || app_webrtc_get_link(peer, dc, &l) != WEBRTC_STATUS_SUCCESS ||
        l.ack_wait_ms < APP_WEBRTC_ACK_DEAD_MS) {
        return;
    }
    ESP_LOGW(TAG, "%s: nothing acknowledged for %u ms (last heard from %u ms ago); closing it",
             peer, (unsigned) l.ack_wait_ms, (unsigned) l.quiet_ms);
    bitbang_peer_gone_notify(peer);
    app_webrtc_close_peer(peer);
}

static void bb_sender_task(void *arg)
{
    (void) arg;
    for (;;) {
        bb_send_item_t it;
        if (xQueueReceive(s_send_q, &it, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        /* Time inside the transport itself: SCTP framing, DTLS encryption,
         * then out through ICE. If this is where a stream's time goes, no
         * amount of work above it -- the httpd hop, the bridge -- matters. */
        int64_t t0 = esp_timer_get_time();
        /* A frame that names no peer is not sent anywhere. This used to fall
         * back to whichever browser's answer had arrived most recently -- and
         * the send selects the session by that name, so with two browsers
         * connected a frame could go out through the wrong one. Nothing queues
         * without a peer today; if something starts to, it fails loudly here
         * instead of quietly picking a recipient. */
        WEBRTC_STATUS st = app_webrtc_send_data_channel_message(
            it.peer[0] ? it.peer : NULL, it.dc, true, it.frame, it.len);
        int64_t dt = esp_timer_get_time() - t0;
        if (st != WEBRTC_STATUS_SUCCESS) {
            /* Once per run of failures, not once per frame.
             *
             * A send that fails for one frame fails for all of them, and at
             * eight frames a tick the repeat is not information -- it is a
             * log flood that drowns whatever else was about to be said. Worse
             * when the console is capturing: its own error text becomes more
             * bytes to send, which fail, which log. */
            if (s_send_fail_run++ == 0) {
                ESP_LOGW(TAG, "send failed: 0x%08x (silencing until it recovers)",
                         (unsigned) st);
            }
            /* Whoever queued this has no other way to learn: the queueing call
             * returned success long before the send was attempted. The stream
             * id is in the frame we built. */
            if (s_send_failed_fn != NULL) {
                uint32_t sid = it.frame[0] | (it.frame[1] << 8) |
                               (it.frame[2] << 16) | ((uint32_t) it.frame[3] << 24);
                s_send_failed_fn(it.peer, it.dc, sid, (int) st);
            }
            close_if_dead(it.peer, it.dc);
        } else if (s_send_fail_run != 0) {
            ESP_LOGI(TAG, "send recovered after %u failures",
                     (unsigned) s_send_fail_run);
            s_send_fail_run = 0;
        }

        static int64_t win_us, win_bytes, win_t0;
        static uint32_t win_n;
        win_us += dt;
        win_bytes += it.len;
        win_n++;
        if (win_t0 == 0) {
            win_t0 = t0;
        }
        int64_t span = esp_timer_get_time() - win_t0;
        if (span >= 5000000) {
            /* swsp, not transport: this counts one channel, and the busier one
             * is invisible here. A near-idle line beside video at 290 KB/s is
             * the control channel resting, not the link. */
            ESP_LOGD(TAG, "swsp: %u frames, %.1f KB/s, %.2f ms/frame in send, %.1f%% busy",
                     (unsigned) win_n,
                     win_bytes / 1024.0 / (span / 1e6),
                     win_us / 1000.0 / win_n,
                     100.0 * win_us / span);
            win_us = win_bytes = win_n = 0;
            win_t0 = 0;
        }
        free(it.frame);

        static uint32_t n;
        if ((++n % 64) == 0) {
            ESP_LOGD(TAG, "sender stack: %u of %u bytes unused",
                     (unsigned) uxTaskGetStackHighWaterMark(NULL),
                     (unsigned) BB_SEND_STACK);
        }
    }
}

/* Started by the first send, from whichever producer that is, so two first
 * sends at once must not both build a queue and a task. One claims the start
 * under the spinlock; any other waits for it to finish. */
enum { SENDER_NONE, SENDER_STARTING, SENDER_READY };
static volatile int s_sender_state;
static portMUX_TYPE s_sender_claim = portMUX_INITIALIZER_UNLOCKED;

static int bb_sender_create(void);

static int bb_sender_start(void)
{
    if (s_sender_state == SENDER_READY) {
        return 0;
    }
    taskENTER_CRITICAL(&s_sender_claim);
    bool mine = s_sender_state == SENDER_NONE;
    if (mine) {
        s_sender_state = SENDER_STARTING;
    }
    taskEXIT_CRITICAL(&s_sender_claim);

    if (!mine) {
        while (s_sender_state == SENDER_STARTING) {
            vTaskDelay(1);
        }
        return s_sender_state == SENDER_READY ? 0 : -1;
    }
    int rc = bb_sender_create();
    taskENTER_CRITICAL(&s_sender_claim);
    s_sender_state = rc == 0 ? SENDER_READY : SENDER_NONE;
    taskEXIT_CRITICAL(&s_sender_claim);
    return rc;
}

static int bb_sender_create(void)
{
    s_send_q = xQueueCreate(BB_SEND_Q_DEPTH, sizeof(bb_send_item_t));
    if (s_send_q == NULL) {
        return -1;
    }
    s_send_stack = heap_caps_calloc_prefer(1, BB_SEND_STACK, 2,
                                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                           MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (s_send_stack == NULL) {
        vQueueDelete(s_send_q);
        s_send_q = NULL;
        return -1;
    }
    /* Below connListener, which runs at the pthread default of 5 and receives
     * every inbound packet -- including the peer's connectivity checks.
     *
     * At 6 this task outranked it. Under load it is runnable almost
     * continuously, so it preempted the receiver, the socket mailbox backed
     * up, and lwIP dropped what arrived next. Measured: Chrome sent 20 checks
     * during a transfer and the device saw 10, while every response the device
     * sent did arrive. Pushing data must yield to keeping the connection. */
    if (xTaskCreateStatic(bb_sender_task, "bb_send", BB_SEND_STACK, NULL, 4,
                          s_send_stack, &s_send_tcb) == NULL) {
        heap_caps_free(s_send_stack);
        vQueueDelete(s_send_q);
        s_send_q = NULL;
        return -1;
    }
    return 0;
}

int bitbang_swsp_send_frame(const char *peer_id, void *dc,
                            uint32_t stream, uint16_t flags,
                            const char *payload, size_t plen)
{
    /* The header holds the length in 16 bits. */
    if (plen > UINT16_MAX) {
        ESP_LOGE(TAG, "stream %u frame of %u bytes is over the 64 KB limit",
                 (unsigned) stream, (unsigned) plen);
        return -1;
    }
    if (bb_sender_start() != 0) {
        return -1;
    }

    /* Internal RAM: what usrsctp does with the buffer before it drains is
     * not something to find out the hard way. */
    uint8_t *frame = malloc(SWSP_HEADER + plen);
    if (frame == NULL) {
        return -1;
    }
    frame[0] = stream & 0xff;
    frame[1] = (stream >> 8) & 0xff;
    frame[2] = (stream >> 16) & 0xff;
    frame[3] = (stream >> 24) & 0xff;
    frame[4] = flags & 0xff;
    frame[5] = (flags >> 8) & 0xff;
    frame[6] = plen & 0xff;
    frame[7] = (plen >> 8) & 0xff;
    memcpy(frame + SWSP_HEADER, payload, plen);

    bb_send_item_t it = { .dc = dc, .frame = frame, .len = SWSP_HEADER + plen };
    if (peer_id != NULL) {
        strncpy(it.peer, peer_id, sizeof(it.peer) - 1);
    }

    /* A full queue means the sender is behind. Waiting here is the
     * backpressure -- but bounded, so a wedged channel cannot park a
     * worker forever. */
    if (xQueueSend(s_send_q, &it, pdMS_TO_TICKS(10000)) != pdTRUE) {
        ESP_LOGW(TAG, "send queue full, dropping stream %u frame",
                 (unsigned) stream);
        free(frame);
        return -1;
    }
    return 0;
}

static bitbang_swsp_control_fn s_control_fn;
static void *s_control_user;

/* Stream types other components serve, for ready.caps. Four is room for the
 * console and a few more; a component past that is told so rather than
 * silently left out. */
#define MAX_EXTRA_CAPS 4
static const char *s_extra_caps[MAX_EXTRA_CAPS];
static uint64_t    s_extra_cap_need[MAX_EXTRA_CAPS];
static int s_extra_cap_count;

void bitbang_swsp_advertise(const char *cap, uint64_t need)
{
    if (cap == NULL) {
        return;
    }
    for (int i = 0; i < s_extra_cap_count; i++) {
        if (strcmp(s_extra_caps[i], cap) == 0) {
            return;
        }
    }
    if (s_extra_cap_count == MAX_EXTRA_CAPS) {
        ESP_LOGE(TAG, "cannot advertise %s: all %d cap slots are taken",
                 cap, MAX_EXTRA_CAPS);
        return;
    }
    s_extra_cap_need[s_extra_cap_count] = need;
    s_extra_caps[s_extra_cap_count++] = cap;
}

static const char *s_ui_build;

void bitbang_swsp_set_ui(const char *build)
{
    s_ui_build = build;
}

void bitbang_swsp_set_control_handler(bitbang_swsp_control_fn fn, void *user)
{
    s_control_fn = fn;
    s_control_user = user;
}

/* -- the PIN ---------------------------------------------------------------
 *
 * A second factor beside the access code, the way the CLI's --pin is: the
 * access code gets a browser as far as a data channel, and the PIN decides
 * whether anything is served on it. The exchange is bitbang-python's
 * (adapter.py), which the browser already speaks:
 *
 *   connect -> auth_required          (instead of ready)
 *   auth {pin} -> auth_result {success}, then ready, or after a pause a
 *   failure; three failures close the session
 *
 * Until a peer has given it, only stream 0's connect and auth are heard:
 * every other frame on any stream is dropped (bitbang_signaling_interface.c,
 * on_dc_message) and every other control message ignored, so nothing --
 * an HTTP request, a stream subscription, console input -- does any work for
 * a peer without the PIN. That ordering is the one bitbangproxy's C1 gets
 * wrong (security-todo.md).
 *
 * The pause on a wrong PIN bounds guessing at a few a minute. It is a timer,
 * not a sleep: this runs on the task that receives every packet, and sleeping
 * there would stall every session's inbound traffic for the pause. */

#define BB_AUTH_PEERS     8
#define BB_AUTH_MAX_FAILS 3
#define BB_AUTH_FAIL_MS   2000

typedef struct {
    char    peer[64];
    bool    authed;
    bool    pending;    /* a failure's reply is waiting out its pause */
    uint8_t fails;
    int     version;    /* from connect, for the ready that follows auth */
} bb_auth_t;

static bool         s_pin_set;
static uint8_t      s_pin_hash[32];
static bb_auth_t    s_auth[BB_AUTH_PEERS];
static portMUX_TYPE s_auth_lock = portMUX_INITIALIZER_UNLOCKED;

static void pin_hash(const char *pin, uint8_t out[32])
{
    mbedtls_sha256((const unsigned char *) pin, strlen(pin), out, 0);
}

/* The peer's entry, made if asked and there is room. Under s_auth_lock. */
static bb_auth_t *auth_find(const char *peer, bool make)
{
    bb_auth_t *empty = NULL;
    for (int i = 0; i < BB_AUTH_PEERS; i++) {
        if (s_auth[i].peer[0] == '\0') {
            if (empty == NULL) {
                empty = &s_auth[i];
            }
        } else if (strcmp(s_auth[i].peer, peer) == 0) {
            return &s_auth[i];
        }
    }
    if (make && empty != NULL) {
        memset(empty, 0, sizeof(*empty));
        strlcpy(empty->peer, peer, sizeof(empty->peer));
        return empty;
    }
    return NULL;
}

static void auth_forget(const char *peer)
{
    portENTER_CRITICAL(&s_auth_lock);
    bb_auth_t *a = auth_find(peer, false);
    if (a != NULL) {
        memset(a, 0, sizeof(*a));
    }
    portEXIT_CRITICAL(&s_auth_lock);
}

/* Callable at any time: the Device tab changes the PIN while sessions are
 * open. A change applies to sessions that connect afterwards. One already in
 * stays in -- it got in under the rules of its moment, and that includes the
 * owner who just set the PIN, who would otherwise be cut off mid-change. So
 * every session is tracked from its connect, PIN or not, and the peer-gone
 * listener that forgets them is added once, whatever the first call says. */
void bitbang_swsp_set_pin(const char *pin)
{
    static bool listening;
    if (!listening) {
        bitbang_add_peer_gone_handler(auth_forget);
        listening = true;
    }

    bool set = pin != NULL && pin[0] != '\0';
    uint8_t hash[32];
    if (set) {
        pin_hash(pin, hash);
    }
    portENTER_CRITICAL(&s_auth_lock);
    bool was = s_pin_set;
    if (set) {
        memcpy(s_pin_hash, hash, sizeof(s_pin_hash));
    }
    s_pin_set = set;
    portEXIT_CRITICAL(&s_auth_lock);

    if (set) {
        ESP_LOGI(TAG, "a PIN is required to use this device");
    } else if (was) {
        ESP_LOGI(TAG, "no PIN required any more");
    }
}

/* A session admitted without a PIN, recorded as such, so a PIN set later
 * leaves it alone. With no room to record it, it simply isn't: the next PIN
 * would ask it too, which is the safe way round. */
static void auth_admit(const char *peer_id)
{
    portENTER_CRITICAL(&s_auth_lock);
    bb_auth_t *a = auth_find(peer_id, true);
    if (a != NULL) {
        a->authed = true;
    }
    portEXIT_CRITICAL(&s_auth_lock);
}

bool bitbang_swsp_peer_authed(const char *peer_id)
{
    if (!s_pin_set) {
        return true;
    }
    if (peer_id == NULL) {
        return false;
    }
    portENTER_CRITICAL(&s_auth_lock);
    bb_auth_t *a = auth_find(peer_id, false);
    bool ok = a != NULL && a->authed;
    portEXIT_CRITICAL(&s_auth_lock);
    return ok;
}

static int send_control(const char *peer_id, void *dc, const char *json)
{
    return bitbang_swsp_send_frame(peer_id, dc, 0, SWSP_FLAG_SYN | SWSP_FLAG_FIN,
                                   json, strlen(json));
}

static int send_ready(const char *peer_id, void *dc, int peer_version);

/* A wrong PIN's delayed reply, one per peer slot, its timer made once and
 * reused, so sessions coming and going for weeks leak nothing. */
typedef struct {
    char  peer[64];
    void *dc;
    bool  close;
} bb_auth_fail_t;

static bb_auth_fail_t     s_fail[BB_AUTH_PEERS];
static esp_timer_handle_t s_fail_timer[BB_AUTH_PEERS];

static void auth_fail_reply(void *arg)
{
    bb_auth_fail_t *f = arg;
    send_control(f->peer, f->dc, "{\"type\":\"auth_result\",\"success\":false}");
    portENTER_CRITICAL(&s_auth_lock);
    bb_auth_t *a = auth_find(f->peer, false);
    if (a != NULL) {
        a->pending = false;
    }
    portEXIT_CRITICAL(&s_auth_lock);
    if (f->close) {
        ESP_LOGW(TAG, "%s: %d wrong PINs; closing the session", f->peer, BB_AUTH_MAX_FAILS);
        bitbang_peer_gone_notify(f->peer);
        app_webrtc_close_peer(f->peer);
    }
}

static void handle_auth(const char *peer_id, void *dc, const cJSON *root)
{
    const cJSON *p = cJSON_GetObjectItem(root, "pin");
    uint8_t got[32];
    pin_hash(cJSON_IsString(p) ? cJSON_GetStringValue(p) : "", got);

    portENTER_CRITICAL(&s_auth_lock);
    /* Constant time: every byte compared, however early they differ. Under
     * the lock, since the Device tab can change the PIN at any moment. */
    uint8_t diff = 0;
    for (int i = 0; i < 32; i++) {
        diff |= got[i] ^ s_pin_hash[i];
    }
    bb_auth_t *a = auth_find(peer_id, true);
    bool busy = a == NULL || a->pending;
    bool ok = !busy && diff == 0;
    int version = a ? a->version : 1;
    bool close = false;
    int slot = a ? (int) (a - s_auth) : 0;
    if (ok) {
        a->authed = true;
        a->fails = 0;
    } else if (!busy) {
        a->fails++;
        a->pending = true;
        close = a->fails >= BB_AUTH_MAX_FAILS;
    }
    portEXIT_CRITICAL(&s_auth_lock);

    if (busy) {
        /* A guess sent while the last one waits out its pause, or no room to
         * track the peer: not tried at all. */
        return;
    }
    if (ok) {
        ESP_LOGI(TAG, "%s: PIN accepted", peer_id);
        send_control(peer_id, dc, "{\"type\":\"auth_result\",\"success\":true}");
        send_ready(peer_id, dc, version);
        return;
    }
    ESP_LOGW(TAG, "%s: wrong PIN", peer_id);
    bb_auth_fail_t *f = &s_fail[slot];
    strlcpy(f->peer, peer_id, sizeof(f->peer));
    f->dc = dc;
    f->close = close;
    if (s_fail_timer[slot] == NULL) {
        const esp_timer_create_args_t args = {
            .callback = auth_fail_reply, .arg = f, .name = "bb_pin",
        };
        if (esp_timer_create(&args, &s_fail_timer[slot]) != ESP_OK) {
            s_fail_timer[slot] = NULL;
        }
    }
    if (s_fail_timer[slot] == NULL ||
        esp_timer_start_once(s_fail_timer[slot], (uint64_t) BB_AUTH_FAIL_MS * 1000) != ESP_OK) {
        auth_fail_reply(f);     /* no pause rather than no answer */
    }
}

int bitbang_swsp_handle_control(const char *peer_id, void *dc,
                                const uint8_t *frame, size_t len)
{
    if (len < SWSP_HEADER) {
        return -1;
    }
    uint16_t flags = frame[4] | (frame[5] << 8);
    uint16_t plen  = frame[6] | (frame[7] << 8);
    if (len < (size_t) SWSP_HEADER + plen) {
        ESP_LOGW(TAG, "short control frame: %u < %u", (unsigned) len,
                 (unsigned) (SWSP_HEADER + plen));
        return -1;
    }
    (void) flags;

    cJSON *root = cJSON_ParseWithLength((const char *) frame + SWSP_HEADER, plen);
    if (root == NULL) {
        return -1;
    }
    const cJSON *type = cJSON_GetObjectItem(root, "type");
    if (!cJSON_IsString(type)) {
        cJSON_Delete(root);
        return -1;
    }
    const char *t = cJSON_GetStringValue(type);

    if (strcmp(t, "auth") == 0) {
        if (s_pin_set) {
            handle_auth(peer_id, dc, root);
        }
        cJSON_Delete(root);
        return 0;
    }

    if (strcmp(t, "connect") != 0) {
        if (!bitbang_swsp_peer_authed(peer_id)) {
            ESP_LOGI(TAG, "stream 0: %s before the PIN (ignored)", t);
            cJSON_Delete(root);
            return 0;
        }
        if (s_control_fn != NULL &&
            s_control_fn(peer_id, dc, t, root, s_control_user) == 0) {
            cJSON_Delete(root);
            return 0;
        }
        ESP_LOGI(TAG, "stream 0: %s (ignored)", t);
        cJSON_Delete(root);
        return 0;
    }

    const cJSON *ver = cJSON_GetObjectItem(root, "version");
    int peer_version = cJSON_IsNumber(ver) ? ver->valueint : 1;
    cJSON_Delete(root);

    if (s_pin_set && !bitbang_swsp_peer_authed(peer_id)) {
        portENTER_CRITICAL(&s_auth_lock);
        bb_auth_t *a = auth_find(peer_id, true);
        if (a != NULL) {
            a->version = peer_version;
        }
        portEXIT_CRITICAL(&s_auth_lock);
        ESP_LOGI(TAG, "%s: asking for the PIN", peer_id);
        return send_control(peer_id, dc, "{\"type\":\"auth_required\"}");
    }
    if (!s_pin_set) {
        auth_admit(peer_id);
    }
    return send_ready(peer_id, dc, peer_version);
}

static int send_ready(const char *peer_id, void *dc, int peer_version)
{
    /* Negotiate down to whichever side is older, the way the Go listener
     * does -- a browser newer than this device must not be answered with a
     * version it did not offer. */
    int negotiated = peer_version < BITBANG_SWSP_VERSION
                         ? peer_version : BITBANG_SWSP_VERSION;

    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "type", "ready");
    cJSON_AddNumberToObject(r, "server_version", BITBANG_SWSP_VERSION);
    cJSON_AddNumberToObject(r, "negotiated_version", negotiated);
    /* http always, plus whatever other components serve: the console's stream
     * type was reachable but unlisted, so a connector checking caps would
     * have concluded the device had none. */
    cJSON *caps = cJSON_CreateArray();
    cJSON_AddItemToArray(caps, cJSON_CreateString("http"));
    /* Only what this session may open: the list is the registry's, the
     * filter is per session. */
    uint64_t mask = bitbang_access_mask(peer_id);
    for (int i = 0; i < s_extra_cap_count; i++) {
        if (bb_access_has(mask, s_extra_cap_need[i])) {
            cJSON_AddItemToArray(caps, cJSON_CreateString(s_extra_caps[i]));
        }
    }
    cJSON_AddItemToObject(r, "caps", caps);
    /* "direct", not "target-prefix": the whole path belongs to this device.
     * target-prefix means the first path segment names a LAN host being
     * proxied, which is what bitbangproxy does and this is not -- we serve
     * our own files, like bitbang-python's WSGI adapter. Declaring it
     * anyway makes the browser take the first segment as a target and strip
     * it, so /index.html becomes target "index.html" with path "/", and
     * subresources resolve into a namespace their responses never arrive
     * in. Invisible at the device: the requests still look right and are
     * still answered 200. */
    cJSON_AddStringToObject(r, "routing", "direct");
    /* The browser files this device serves itself (bitbang_swsp_set_ui). */
    if (s_ui_build != NULL) {
        cJSON_AddStringToObject(r, "ui", s_ui_build);
    }
    char *out = cJSON_PrintUnformatted(r);
    cJSON_Delete(r);
    if (out == NULL) {
        return -1;
    }

    /* SYN|FIN: the reply is the whole of stream 0 from this side. */
    int rc = bitbang_swsp_send_frame(peer_id, dc, 0,
                                     SWSP_FLAG_SYN | SWSP_FLAG_FIN,
                                     out, strlen(out));
    ESP_LOGD(TAG, "ready sent (peer v%d, negotiated v%d): %s",
             peer_version, negotiated, out);
    cJSON_free(out);
    return rc;
}


/* -- the HTTP stream --
 *
 * A request arrives as a SYN on its own stream carrying JSON metadata
 * (method, path, headers). The reply is the mirror image: a SYN with
 * {status, headers}, the body in DAT frames, then FIN.
 *
 * One page, no routing. Enough to prove the whole path from a browser to
 * this chip, which is all this is for.
 */

#define SWSP_FLAG_DAT   0x0000

static const char BB_HELLO[] =
    "<!doctype html><meta charset=utf-8>"
    "<title>bitbang on esp32</title>"
    "<style>body{font:16px system-ui;margin:3rem;max-width:34rem}"
    "code{background:#eee;padding:.1em .3em}</style>"
    "<h1>hello world</h1>"
    "<p>Served from an ESP32-S3 over WebRTC, peer to peer.</p>"
    "<p>Signaling by bitBang, transport by the KVS WebRTC SDK.</p>";

static const char BB_MISSING[] = "not found\n";

static bitbang_swsp_stream_fn s_stream_fn;

void bitbang_swsp_set_stream_handler(bitbang_swsp_stream_fn fn)
{
    s_stream_fn = fn;
}

bitbang_swsp_stream_fn bitbang_swsp_get_stream_handler(void)
{
    return s_stream_fn;
}

static bitbang_channel_open_fn s_channel_open_fn;

void bitbang_set_channel_open_handler(bitbang_channel_open_fn fn)
{
    s_channel_open_fn = fn;
}

bitbang_channel_open_fn bitbang_get_channel_open_handler(void)
{
    return s_channel_open_fn;
}

static bitbang_peer_gone_fn s_peer_gone_fn;

void bitbang_set_peer_gone_handler(bitbang_peer_gone_fn fn)
{
    s_peer_gone_fn = fn;
}

bitbang_peer_gone_fn bitbang_get_peer_gone_handler(void)
{
    return s_peer_gone_fn;
}

/* Components' listeners, beside the application's one. Five register today
 * (access, PIN auth, streams, the console and the HTTP bridge), so eight
 * leaves room to spare. */
#define MAX_PEER_GONE_LISTENERS 8
static bitbang_peer_gone_fn s_peer_gone_listeners[MAX_PEER_GONE_LISTENERS];
static int s_peer_gone_listener_count;

esp_err_t bitbang_add_peer_gone_handler(bitbang_peer_gone_fn fn)
{
    if (fn == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    for (int i = 0; i < s_peer_gone_listener_count; i++) {
        if (s_peer_gone_listeners[i] == fn) {
            return ESP_OK;
        }
    }
    if (s_peer_gone_listener_count == MAX_PEER_GONE_LISTENERS) {
        return ESP_ERR_NO_MEM;
    }
    /* The pointer before the count, so a notify running at the same moment
     * sees either the old list or the new one, never a hole. */
    s_peer_gone_listeners[s_peer_gone_listener_count] = fn;
    s_peer_gone_listener_count++;
    return ESP_OK;
}

void bitbang_peer_gone_notify(const char *peer_id)
{
    if (s_peer_gone_fn != NULL) {
        s_peer_gone_fn(peer_id);
    }
    for (int i = 0; i < s_peer_gone_listener_count; i++) {
        s_peer_gone_listeners[i](peer_id);
    }
}

int bitbang_http_handle_request(const char *peer_id, void *dc,
                                uint32_t stream,
                                const uint8_t *frame, size_t len)
{
    if (len < SWSP_HEADER) {
        return -1;
    }
    uint16_t plen = frame[6] | (frame[7] << 8);

    /* The field is `pathname`, matching protocol.Request on the listener
     * side -- not `path`, which is the file-stream field. */
    bool found = false;
    char path[128] = "/";
    cJSON *req = cJSON_ParseWithLength((const char *) frame + SWSP_HEADER, plen);
    if (req != NULL) {
        const cJSON *m = cJSON_GetObjectItem(req, "method");
        const cJSON *pa = cJSON_GetObjectItem(req, "pathname");
        if (cJSON_IsString(pa)) {
            strncpy(path, cJSON_GetStringValue(pa), sizeof(path) - 1);
        }
        ESP_LOGI(TAG, "http stream %u: %s %s", (unsigned) stream,
                 cJSON_IsString(m) ? cJSON_GetStringValue(m) : "?", path);
        cJSON_Delete(req);
    }
    found = (strcmp(path, "/") == 0);

    /* A browser asks for more than the page -- favicon, and whatever else it
     * decides it wants. Serving the page to all of them makes every request
     * look like it worked. */
    size_t body_len = found ? sizeof(BB_HELLO) - 1 : sizeof(BB_MISSING) - 1;
    const char *body = found ? BB_HELLO : BB_MISSING;

    cJSON *hdrs = cJSON_CreateObject();
    cJSON_AddStringToObject(hdrs, "Content-Type",
                            found ? "text/html; charset=utf-8"
                                  : "text/plain; charset=utf-8");
    char clen[16];
    snprintf(clen, sizeof(clen), "%u", (unsigned) body_len);
    cJSON_AddStringToObject(hdrs, "Content-Length", clen);

    cJSON *meta = cJSON_CreateObject();
    cJSON_AddNumberToObject(meta, "status", found ? 200 : 404);
    cJSON_AddItemToObject(meta, "headers", hdrs);
    char *meta_s = cJSON_PrintUnformatted(meta);
    cJSON_Delete(meta);
    if (meta_s == NULL) {
        return -1;
    }

    int rc = bitbang_swsp_send_frame(peer_id, dc, stream, SWSP_FLAG_SYN,
                                     meta_s, strlen(meta_s));
    cJSON_free(meta_s);
    if (rc != 0) {
        return rc;
    }

    /* Body, then close the stream. Small enough for one frame. */
    rc = bitbang_swsp_send_frame(peer_id, dc, stream, SWSP_FLAG_DAT,
                                 body, body_len);
    if (rc != 0) {
        return rc;
    }
    rc = bitbang_swsp_send_frame(peer_id, dc, stream, SWSP_FLAG_FIN, "", 0);

    ESP_LOGI(TAG, "served %u bytes (%d) on stream %u", (unsigned) body_len,
             found ? 200 : 404, (unsigned) stream);
    return rc;
}
