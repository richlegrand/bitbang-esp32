/*
 * BitBang signaling for the KVS WebRTC ESP port.
 *
 * BitBang's device end is the one that is reached: a connector opens a URL,
 * the server routes a request to us, and we answer with an offer. In KVS
 * terms that is MASTER, even though the device does not initiate.
 *
 * Wire protocol, all JSON over one WebSocket to
 * wss://<server>/ws/device/<uid>:
 *
 *   out  {"type":"register","uid":..,"public_key":..,"protocol":N}
 *   in   {"type":"registered", ...}          | {"type":"error","message":..}
 *   in   {"type":"request","client_id":..}   a connector wants in
 *   out  {"type":"offer","client_id":..,"sdp":..,"streams":{}}
 *   in   {"type":"answer","client_id":..,"sdp":..}
 *   both {"type":"candidate","client_id":..,"candidate":{candidate,sdpMid,sdpMLineIndex}}
 *
 * The identity is supplied rather than generated here. A UID is
 * base64url(sha256(public key DER)[:16]) and the key is RSA-2048, which is
 * a one-time cost better paid by a component that owns NVS storage.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "app_webrtc_if.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *server;          /* host only, e.g. "bitba.ng"             */
    const char *uid;             /* 22-char base64url, from the public key */
    const char *public_key_b64;  /* base64 of the DER public key           */
    int         protocol_version;
    bool        want_code;       /* ask the server for a 6-digit pair code */
    uint32_t    connect_timeout_ms;
} bitbang_signaling_config_t;

/* The vtable, for app_webrtc_config_t.signaling_client_if. */
webrtc_signaling_client_if_t *bitbang_signaling_client_if_get(void);

/* Browsers connected now: peers whose bitBang channel opened and that the
 * SDK hasn't reported gone. bitbang_connections() in bitbang.h. */
int bitbang_signaling_sessions(void);

#ifdef __cplusplus
}
#endif
