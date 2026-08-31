/*
 * Bidirectional verify: proving to the browser that this device holds the
 * private key its UID was derived from.
 *
 * The browser puts {fingerprint, nonce, code} in the answer, RSA-OAEP
 * encrypted to our public key. We decrypt it, check the access code, and
 * the moment the data channel opens we send sha256(nonce) back as a
 * stream-0 SYN frame. Until that frame arrives the browser shows nothing --
 * which is what makes a relay that swapped the fingerprints visible.
 *
 * SWSP frame: 4-byte stream id, 2-byte flags, 2-byte length, all little
 * endian, then the payload.
 */

#include <string.h>
#include <stdlib.h>
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "mbedtls/base64.h"
#include "mbedtls/sha256.h"
#include "cJSON.h"
#include "app_webrtc.h"
#include "bitbang_identity.h"
#include "bitbang_verify.h"

static const char *TAG = "bitbang_verify";

#define SWSP_FLAG_SYN   0x0001
#define SWSP_FLAG_FIN   0x0004
#define SWSP_HEADER     8
#define SWSP_STREAM_CTL 0        /* stream 0 carries control */

static struct {
    uint8_t nonce[64];
    size_t  nonce_len;
    bool    ok;
    char    peer[128];
} v;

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
    if (cJSON_IsString(cid)) {
        strncpy(v.peer, cJSON_GetStringValue(cid), sizeof(v.peer) - 1);
    }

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
     * about the fingerprint -- a wrong code must not reveal how far it got. */
    const char *want = bitbang_identity_access_code();
    if (!cJSON_IsString(code) ||
        strlen(cJSON_GetStringValue(code)) != strlen(want) ||
        strcmp(cJSON_GetStringValue(code), want) != 0) {
        ESP_LOGE(TAG, "bad access code");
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
    size_t n = 0;
    const char *nb64 = cJSON_GetStringValue(nonce);
    if (mbedtls_base64_decode(v.nonce, sizeof(v.nonce), &n,
                              (const unsigned char *) nb64, strlen(nb64)) != 0) {
        ESP_LOGE(TAG, "nonce is not base64");
        cJSON_Delete(req);
        goto done;
    }
    v.nonce_len = n;
    v.ok = true;
    cJSON_Delete(req);

    ESP_LOGI(TAG, "verify payload accepted (%u-byte nonce), code ok",
             (unsigned) n);
    rc = 0;

done:
    cJSON_Delete(root);
    return rc;
}

int bitbang_verify_send_reply(const char *peer_id, void *data_channel)
{
    if (!v.ok) {
        ESP_LOGE(TAG, "data channel open but verify never succeeded; "
                      "not replying, the browser will close");
        return -1;
    }

    uint8_t digest[32];
    mbedtls_sha256(v.nonce, v.nonce_len, digest, 0);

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
        peer_id ? peer_id : v.peer, data_channel, true,
        frame, SWSP_HEADER + plen);
    free(frame);

    if (st != WEBRTC_STATUS_SUCCESS) {
        ESP_LOGE(TAG, "sending verify reply failed: %d", (int) st);
        return -1;
    }
    ESP_LOGI(TAG, "verify_nonce_hash sent (%u bytes)",
             (unsigned) (SWSP_HEADER + plen));
    return 0;
}

void bitbang_verify_reset(void)
{
    memset(&v, 0, sizeof(v));
}


/* -- the stream-0 handshake --
 *
 * After verify the browser sends `connect` on stream 0 and waits for
 * `ready`. The reply names the SWSP version and the capabilities this
 * device serves; an empty list is legal and gets the browser's "nothing to
 * render" page, which is exactly what a device with no handlers should
 * produce.
 */

int bitbang_swsp_send_frame(const char *peer_id, void *dc,
                            uint32_t stream, uint16_t flags,
                            const char *payload, size_t plen)
{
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

    WEBRTC_STATUS st = app_webrtc_send_data_channel_message(
        peer_id ? peer_id : v.peer, dc, true, frame, SWSP_HEADER + plen);
    free(frame);
    return st == WEBRTC_STATUS_SUCCESS ? 0 : -1;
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

    if (strcmp(t, "connect") != 0) {
        ESP_LOGI(TAG, "stream 0: %s (ignored)", t);
        cJSON_Delete(root);
        return 0;
    }

    const cJSON *ver = cJSON_GetObjectItem(root, "version");
    int peer_version = cJSON_IsNumber(ver) ? ver->valueint : 1;
    cJSON_Delete(root);

    /* Negotiate down to whichever side is older, the way the Go listener
     * does -- a browser newer than this device must not be answered with a
     * version it did not offer. */
    int negotiated = peer_version < BITBANG_SWSP_VERSION
                         ? peer_version : BITBANG_SWSP_VERSION;

    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "type", "ready");
    cJSON_AddNumberToObject(r, "server_version", BITBANG_SWSP_VERSION);
    cJSON_AddNumberToObject(r, "negotiated_version", negotiated);
    /* One capability: http. The browser opens a stream per request and we
     * answer every one of them with the same page. */
    cJSON *caps = cJSON_CreateArray();
    cJSON_AddItemToArray(caps, cJSON_CreateString("http"));
    cJSON_AddItemToObject(r, "caps", caps);
    cJSON_AddStringToObject(r, "routing", "target-prefix");
    char *out = cJSON_PrintUnformatted(r);
    cJSON_Delete(r);
    if (out == NULL) {
        return -1;
    }

    /* SYN|FIN: the reply is the whole of stream 0 from this side. */
    int rc = bitbang_swsp_send_frame(peer_id, dc, 0,
                                     SWSP_FLAG_SYN | SWSP_FLAG_FIN,
                                     out, strlen(out));
    ESP_LOGI(TAG, "ready sent (peer v%d, negotiated v%d): %s",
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
    "<p>Signaling by BitBang, transport by the KVS WebRTC SDK.</p>";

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
