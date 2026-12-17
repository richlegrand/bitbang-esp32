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
 * What is held per browser between those steps (its challenge, its nonce,
 * its mask) is its record in the peer table, bb_peer.c.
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
#include "esp_random.h"
#include "mbedtls/base64.h"
#include "mbedtls/sha256.h"
#include "cJSON.h"
#include "app_webrtc.h"
#include "bitbang_identity.h"
#include "bitbang_verify.h"
#include "bb_peer.h"
#include "verify_binding.h"

static const char *TAG = "bitbang_verify";

/*
 * The verify held for a browser whose answer has been accepted and whose data
 * channel has not opened yet, keyed by the client id the answer names: two
 * browsers at once is ordinary (two tabs, two people, or every open window
 * reloading together because the device has just reset), and each must be
 * sent the hash of its own nonce. Written only once an answer is accepted in
 * full, so a rejected answer cannot disturb another browser's verify.
 */
static void pending_put(bb_peer_t *p, const uint8_t *nonce, size_t n)
{
    memcpy(p->nonce, nonce, n);
    p->nonce_len = (uint8_t) n;
    p->has |= BB_PEER_VERIFIED;
}

/* Take the verify held for `peer`, if there is one. One use: a channel opening
 * twice for one answer should not be able to prove anything twice. */
static bool pending_take(const char *peer, uint8_t *nonce, size_t *n)
{
    bool found = false;
    portENTER_CRITICAL(&bb_peer_lock);
    bb_peer_t *p = bb_peer_get(peer, BB_PEER_FIND);
    if (p != NULL && (p->has & BB_PEER_VERIFIED)) {
        memcpy(nonce, p->nonce, p->nonce_len);
        *n = p->nonce_len;
        bb_peer_drop(p, BB_PEER_VERIFIED);
        found = true;
    }
    portEXIT_CRITICAL(&bb_peer_lock);
    return found;
}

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

    portENTER_CRITICAL(&bb_peer_lock);
    bb_peer_t *p = bb_peer_get(peer, BB_PEER_MAKE_OR_EVICT);
    if (p != NULL) {
        memcpy(p->challenge, c, sizeof(c));
        p->has |= BB_PEER_CHALLENGE;
    }
    portEXIT_CRITICAL(&bb_peer_lock);
    return 0;
}

/* Take the challenge held for `peer`, if there is one. Called as soon as that
 * peer's answer arrives, whatever then happens to the answer, so no second
 * answer can name the same challenge. */
static bool challenge_take(const char *peer, uint8_t out[VERIFY_CHALLENGE_LEN])
{
    bool found = false;
    portENTER_CRITICAL(&bb_peer_lock);
    bb_peer_t *p = bb_peer_get(peer, BB_PEER_FIND);
    if (p != NULL && (p->has & BB_PEER_CHALLENGE)) {
        memcpy(out, p->challenge, VERIFY_CHALLENGE_LEN);
        bb_peer_drop(p, BB_PEER_CHALLENGE);
        found = true;
    }
    portEXIT_CRITICAL(&bb_peer_lock);
    return found;
}

/*
 * Each verified peer's permission mask, from the code its answer carried
 * (device-access.md, *Authentication is separate from authorization*), and
 * that code's role. Written when an answer is accepted, which is before the
 * data channel opens and so before any door can be asked; forgotten when the
 * peer is gone.
 */
uint64_t bitbang_access_mask(const char *peer_id)
{
    uint64_t mask = 0;
    portENTER_CRITICAL(&bb_peer_lock);
    bb_peer_t *p = bb_peer_get(peer_id, BB_PEER_FIND);
    if (p != NULL && (p->has & BB_PEER_ACCESS)) {
        mask = p->mask;
    }
    portEXIT_CRITICAL(&bb_peer_lock);
    return mask;
}

/* Close a session: tell the peer-gone listeners first, then have the SDK end
 * it. The SDK raises no departure event for a session it is told to close, so
 * this notify is the only one those listeners get; without it the peer's
 * stream subscriber slots and console viewers stay taken and it goes on being
 * counted as connected. Should the SDK report the same peer later after all,
 * every listener and the peer table find nothing left to release. */
static void close_session(const char *peer, const char *why)
{
    ESP_LOGW(TAG, "%s: %s; closing the session", peer, why);
    bitbang_peer_gone_notify(peer);
    app_webrtc_close_peer(peer);
}

int bitbang_verify_close_share_sessions(void)
{
    /* Copied out under the lock and closed after it, since closing calls the
     * peer-gone listeners, which take locks of their own. */
    char peers[BB_PEER_SLOTS][BITBANG_PEER_ID_MAX];
    int n = 0;
    portENTER_CRITICAL(&bb_peer_lock);
    for (int i = 0; i < BB_PEER_SLOTS; i++) {
        if ((bb_peers[i].has & BB_PEER_ACCESS) && bb_peers[i].role == BB_CODE_SHARE) {
            strlcpy(peers[n++], bb_peers[i].id, sizeof(peers[0]));
        }
    }
    portEXIT_CRITICAL(&bb_peer_lock);
    for (int i = 0; i < n; i++) {
        close_session(peers[i], "the share link is off");
    }
    return n;
}

int bitbang_verify_handle_answer(const cJSON *root)
{
    const cJSON *enc = cJSON_GetObjectItem(root, "encrypted_request");
    const cJSON *cid = cJSON_GetObjectItem(root, "client_id");
    if (!cJSON_IsString(enc)) {
        /* Verify is required: a browser that sends no payload is either far
         * older than this device or not a browser. */
        ESP_LOGE(TAG, "answer carries no encrypted_request");
        return -1;
    }
    /* The key the pending verify is held under. The server stamps it on
     * every relayed message, so an answer without one is not from a server
     * this firmware knows how to talk to, and a verify that cannot be
     * matched to a data channel is one that could be handed to the wrong
     * browser. */
    if (!cJSON_IsString(cid) || cJSON_GetStringValue(cid)[0] == '\0') {
        ESP_LOGE(TAG, "answer carries no client_id");
        return -1;
    }
    const char *peer = cJSON_GetStringValue(cid);

    /* Spent by this answer whatever becomes of it, before anything can fail:
     * no second answer gets to name it. */
    uint8_t issued[VERIFY_CHALLENGE_LEN];
    bool have_issued = challenge_take(peer, issued);

    const cJSON *sdp = cJSON_GetObjectItem(root, "sdp");

    const char *b64 = cJSON_GetStringValue(enc);
    size_t b64_len = strlen(b64);

    uint8_t *ct = heap_caps_malloc(b64_len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint8_t *pt = heap_caps_malloc(512, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ct == NULL || pt == NULL) {
        ESP_LOGE(TAG, "no memory for verify payload");
        free(ct); free(pt);
        return -1;
    }

    size_t ct_len = 0;
    if (mbedtls_base64_decode(ct, b64_len, &ct_len,
                              (const unsigned char *) b64, b64_len) != 0) {
        ESP_LOGE(TAG, "encrypted_request is not base64");
        free(ct); free(pt);
        return -1;
    }

    int pt_len = bitbang_identity_decrypt_oaep(ct, ct_len, pt, 512);
    free(ct);
    if (pt_len < 0) {
        ESP_LOGE(TAG, "decrypt failed -- wrong key for this UID?");
        free(pt);
        return -1;
    }

    cJSON *req = cJSON_ParseWithLength((const char *) pt, pt_len);
    free(pt);
    if (req == NULL) {
        ESP_LOGE(TAG, "verify payload is not JSON");
        return -1;
    }

    int rc = -1;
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
        rc = BITBANG_VERIFY_BAD_CODE;
        goto done;
    }
    /* The right share code with the share link off: told apart from a wrong
     * code, since the link is fine and only switched off. A build without a
     * share link at all has none to switch, so there it's just wrong. */
    if (role == BB_CODE_SHARE && !bitbang_identity_share_on()) {
        ESP_LOGW(TAG, "share link is off; refusing %s", peer);
#if CONFIG_BITBANG_SHARE_LINK
        rc = BITBANG_VERIFY_SHARE_OFF;
#else
        rc = BITBANG_VERIFY_BAD_CODE;
#endif
        goto done;
    }
    ESP_LOGI(TAG, "%s came in on the %s link", peer,
             role == BB_CODE_OWNER ? "owner" : "share");

    /* Then that the payload is this connection's: its form, its challenge,
     * and its fingerprint against the answer SDP's. */
    const char *why = NULL;
    if (!verify_check_binding(req, cJSON_IsString(sdp) ? cJSON_GetStringValue(sdp) : NULL,
                              have_issued ? issued : NULL, &why)) {
        ESP_LOGE(TAG, "verify payload rejected for %s: %s", peer, why);
        goto done;
    }

    if (!cJSON_IsString(nonce)) {
        ESP_LOGE(TAG, "verify payload has no nonce");
        goto done;
    }

    /* The nonce is base64 in the payload; the reply is base64 of its
     * sha-256, over the raw bytes. */
    uint8_t nbuf[BB_PEER_NONCE_MAX];
    size_t n = 0;
    const char *nb64 = cJSON_GetStringValue(nonce);
    if (mbedtls_base64_decode(nbuf, sizeof(nbuf), &n,
                              (const unsigned char *) nb64, strlen(nb64)) != 0) {
        ESP_LOGE(TAG, "nonce is not base64");
        goto done;
    }

    /* Only now, with the answer accepted in full, does anything get held. */
    portENTER_CRITICAL(&bb_peer_lock);
    bb_peer_t *p = bb_peer_get(peer, BB_PEER_MAKE_OR_EVICT);
    if (p != NULL) {
        pending_put(p, nbuf, n);
        p->mask = bb_access_for_role(role);
        p->role = (uint8_t) role;
        p->has |= BB_PEER_ACCESS;
    }
    portEXIT_CRITICAL(&bb_peer_lock);

    ESP_LOGD(TAG, "verify payload accepted (%u-byte nonce) for %s: code, challenge "
                  "and fingerprint ok", (unsigned) n, peer);
    rc = 0;

done:
    cJSON_Delete(req);
    return rc;
}

int bitbang_verify_send_reply(const char *peer_id, void *data_channel)
{
    uint8_t nonce[BB_PEER_NONCE_MAX];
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

    uint8_t *frame = malloc(BB_SWSP_HEADER + plen);
    if (frame == NULL) {
        cJSON_free(payload);
        return -1;
    }
    bb_swsp_put_header(frame, BB_SWSP_STREAM_CONTROL, BB_SWSP_SYN, (uint16_t) plen);
    memcpy(frame + BB_SWSP_HEADER, payload, plen);
    cJSON_free(payload);

    /* Straight to the transport rather than through the sender task below:
     * it is the first frame on this peer's channel, so nothing of the peer's
     * can be queued ahead of it. */
    WEBRTC_STATUS st = app_webrtc_send_data_channel_message(
        peer_id, data_channel, true, frame, BB_SWSP_HEADER + plen);
    free(frame);

    if (st != WEBRTC_STATUS_SUCCESS) {
        ESP_LOGE(TAG, "sending verify reply failed: %d", (int) st);
        return -1;
    }
    ESP_LOGD(TAG, "verify_nonce_hash sent to %s (%u bytes)",
             peer_id, (unsigned) (BB_SWSP_HEADER + plen));
    return 0;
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

/* Every frame bitbang_swsp_send_frame sends goes through one sender task.
 *
 * Not every frame on the connection. The verify reply goes straight out, being
 * first on its channel. A media channel is declared separately -- cam/video is
 * unordered with no retransmits -- and its sender writes to it directly:
 * queueing droppable frames behind whole responses would put back the
 * standing latency the transport work removed.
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
 * Sends on one session from two tasks are safe at all because our fork builds
 * sctpSessionWriteMessage's parameters on the stack rather than in the
 * session's shared pSctpSession->spa, which is what lets the direct video
 * path run beside this one. */
/* Four slots.
 *
 * This queue is pure latency when it is full: each slot is a whole frame,
 * waiting. Four is enough to absorb jitter between the producers and the
 * sender task without storing a backlog that goes stale in RAM.
 *
 * It only fills when the producers outrun the transport, so this is what
 * bounds the damage when the link degrades. */
#define BB_SEND_Q_DEPTH   4

/* app_webrtc_send_data_channel_message descends through SCTP and DTLS, and
 * 4K overflowed on the second frame -- the same lesson the offer task
 * taught. PSRAM, as there, so headroom costs nothing; the high-water mark
 * is logged so this stays a measurement. */
#define BB_SEND_STACK     (24 * 1024)

typedef struct {
    char     peer[BITBANG_PEER_ID_MAX];
    void    *dc;
    uint8_t *frame;    /* owned by the sender once queued */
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
    char why[80];
    snprintf(why, sizeof(why), "nothing acknowledged for %u ms (last heard from %u ms ago)",
             (unsigned) l.ack_wait_ms, (unsigned) l.quiet_ms);
    close_session(peer, why);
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
                uint32_t sid = 0;
                bb_swsp_get_header(it.frame, it.len, &sid, NULL, NULL);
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
    uint8_t *frame = malloc(BB_SWSP_HEADER + plen);
    if (frame == NULL) {
        return -1;
    }
    bb_swsp_put_header(frame, stream, flags, (uint16_t) plen);
    memcpy(frame + BB_SWSP_HEADER, payload, plen);

    bb_send_item_t it = { .dc = dc, .frame = frame, .len = BB_SWSP_HEADER + plen };
    if (peer_id != NULL) {
        strlcpy(it.peer, peer_id, sizeof(it.peer));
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
 * there would stall every session's inbound traffic for the pause.
 *
 * Each peer's PIN state is in its record (bb_peer.h), made at its connect
 * and cleared when it's gone. A connect that finds no record and no free one
 * is not tracked: with a PIN set it is never let in, which is the safe way
 * round. */

#define BB_AUTH_MAX_FAILS 3
#define BB_AUTH_FAIL_MS   2000

static bool    s_pin_set;
static uint8_t s_pin_hash[32];

static void pin_hash(const char *pin, uint8_t out[32])
{
    mbedtls_sha256((const unsigned char *) pin, strlen(pin), out, 0);
}

/* Callable at any time: the Device tab changes the PIN while sessions are
 * open. A change applies to sessions that connect afterwards. One already in
 * stays in -- it got in under the rules of its moment, and that includes the
 * owner who just set the PIN, who would otherwise be cut off mid-change. So
 * every session is tracked from its connect, PIN or not. */
void bitbang_swsp_set_pin(const char *pin)
{
    bool set = pin != NULL && pin[0] != '\0';
    uint8_t hash[32];
    if (set) {
        pin_hash(pin, hash);
    }
    portENTER_CRITICAL(&bb_peer_lock);
    bool was = s_pin_set;
    if (set) {
        memcpy(s_pin_hash, hash, sizeof(s_pin_hash));
    }
    s_pin_set = set;
    portEXIT_CRITICAL(&bb_peer_lock);

    if (set) {
        ESP_LOGI(TAG, "a PIN is required to use this device");
    } else if (was) {
        ESP_LOGI(TAG, "no PIN required any more");
    }
}

/* The peer's record with its PIN state, made if there is room. Under
 * bb_peer_lock. */
static bb_peer_t *auth_get(const char *peer_id)
{
    bb_peer_t *p = bb_peer_get(peer_id, BB_PEER_MAKE);
    if (p != NULL) {
        /* Its PIN fields are zero until the bit is set: fresh state. */
        p->has |= BB_PEER_AUTH;
    }
    return p;
}

bool bitbang_swsp_peer_authed(const char *peer_id)
{
    if (!s_pin_set) {
        return true;
    }
    portENTER_CRITICAL(&bb_peer_lock);
    bb_peer_t *p = bb_peer_get(peer_id, BB_PEER_FIND);
    bool ok = p != NULL && (p->has & BB_PEER_AUTH) && p->authed;
    portEXIT_CRITICAL(&bb_peer_lock);
    return ok;
}

static int send_control(const char *peer_id, void *dc, const char *json)
{
    return bitbang_swsp_send_frame(peer_id, dc, BB_SWSP_STREAM_CONTROL,
                                   BB_SWSP_SYN | BB_SWSP_FIN, json, strlen(json));
}

static int send_ready(const char *peer_id, void *dc, int peer_version);

/* A wrong PIN's delayed reply, a timer per record, made once and reused, so
 * sessions coming and going for weeks leak nothing. */
static esp_timer_handle_t s_fail_timer[BB_PEER_SLOTS];

static void auth_fail_reply(void *arg)
{
    bb_peer_t *slot = &bb_peers[(intptr_t) arg];
    char peer[BITBANG_PEER_ID_MAX];
    void *dc;
    bool close;

    /* Nothing to say if the peer has gone in the pause. */
    portENTER_CRITICAL(&bb_peer_lock);
    bool live = (slot->has & BB_PEER_AUTH) && slot->auth_pending;
    strlcpy(peer, slot->id, sizeof(peer));
    dc = slot->fail_dc;
    close = slot->fail_close;
    portEXIT_CRITICAL(&bb_peer_lock);
    if (!live) {
        return;
    }

    send_control(peer, dc, "{\"type\":\"auth_result\",\"success\":false}");
    portENTER_CRITICAL(&bb_peer_lock);
    bb_peer_t *p = bb_peer_get(peer, BB_PEER_FIND);
    if (p != NULL && (p->has & BB_PEER_AUTH)) {
        p->auth_pending = false;
    }
    portEXIT_CRITICAL(&bb_peer_lock);
    if (close) {
        close_session(peer, "three wrong PINs");
    }
}

static void handle_auth(const char *peer_id, void *dc, const cJSON *root)
{
    const cJSON *pin = cJSON_GetObjectItem(root, "pin");
    uint8_t got[32];
    pin_hash(cJSON_IsString(pin) ? cJSON_GetStringValue(pin) : "", got);

    portENTER_CRITICAL(&bb_peer_lock);
    /* Constant time: every byte compared, however early they differ. Under
     * the lock, since the Device tab can change the PIN at any moment. */
    uint8_t diff = 0;
    for (int i = 0; i < 32; i++) {
        diff |= got[i] ^ s_pin_hash[i];
    }
    bb_peer_t *p = auth_get(peer_id);
    bool busy = p == NULL || p->auth_pending;
    bool ok = !busy && diff == 0;
    int version = p ? p->version : 1;
    int slot = p ? (int) (p - bb_peers) : 0;
    if (ok) {
        p->authed = true;
        p->fails = 0;
    } else if (!busy) {
        p->fails++;
        p->auth_pending = true;
        p->fail_dc = dc;
        p->fail_close = p->fails >= BB_AUTH_MAX_FAILS;
    }
    portEXIT_CRITICAL(&bb_peer_lock);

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
    if (s_fail_timer[slot] == NULL) {
        const esp_timer_create_args_t args = {
            .callback = auth_fail_reply, .arg = (void *) (intptr_t) slot, .name = "bb_pin",
        };
        if (esp_timer_create(&args, &s_fail_timer[slot]) != ESP_OK) {
            s_fail_timer[slot] = NULL;
        }
    }
    /* A pause still running is a departed peer's, whose reply nobody wants. */
    if (s_fail_timer[slot] != NULL) {
        esp_timer_stop(s_fail_timer[slot]);
    }
    if (s_fail_timer[slot] == NULL ||
        esp_timer_start_once(s_fail_timer[slot], (uint64_t) BB_AUTH_FAIL_MS * 1000) != ESP_OK) {
        auth_fail_reply((void *) (intptr_t) slot);     /* no pause rather than no answer */
    }
}

int bitbang_swsp_handle_control(const char *peer_id, void *dc,
                                const uint8_t *frame, size_t len)
{
    uint16_t plen;
    if (!bb_swsp_get_header(frame, len, NULL, NULL, &plen)) {
        return -1;
    }
    if (len < (size_t) BB_SWSP_HEADER + plen) {
        ESP_LOGW(TAG, "short control frame: %u < %u", (unsigned) len,
                 (unsigned) (BB_SWSP_HEADER + plen));
        return -1;
    }

    cJSON *root = cJSON_ParseWithLength((const char *) frame + BB_SWSP_HEADER, plen);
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

    /* Every connecting session is tracked: one admitted without a PIN is
     * recorded as in, so a PIN set later leaves it alone. */
    portENTER_CRITICAL(&bb_peer_lock);
    bool asking = s_pin_set;
    bb_peer_t *p = auth_get(peer_id);
    if (p != NULL) {
        if (!asking) {
            p->authed = true;
        } else if (!p->authed) {
            p->version = peer_version;
        }
        asking = asking && !p->authed;
    }
    portEXIT_CRITICAL(&bb_peer_lock);

    if (asking) {
        ESP_LOGI(TAG, "%s: asking for the PIN", peer_id);
        return send_control(peer_id, dc, "{\"type\":\"auth_required\"}");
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
    /* http always, plus whatever other components serve, so a connector
     * checking caps finds every stream type it can open. */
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
    int rc = send_control(peer_id, dc, out);
    ESP_LOGD(TAG, "ready sent (peer v%d, negotiated v%d): %s",
             peer_version, negotiated, out);
    cJSON_free(out);
    return rc;
}


/* -- handlers other components register -- */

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

/* Components' listeners. Four register today (streams, the console, the HTTP
 * bridge, and an app may add its own), so eight leaves room to spare. */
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
    for (int i = 0; i < s_peer_gone_listener_count; i++) {
        s_peer_gone_listeners[i](peer_id);
    }
    /* After the listeners, which may still ask about the peer's access as
     * they let go of it. */
    bb_peer_forget(peer_id);
}
