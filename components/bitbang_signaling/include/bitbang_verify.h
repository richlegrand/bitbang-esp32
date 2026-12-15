#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "bitbang_access.h"

/* What a session may do: its permission mask (bitbang_access.h), set at
 * verify from the code it presented and held until the peer is gone. 0 for a
 * peer this device hasn't verified, so a door that asks about a stranger
 * finds it shut. Every door asks this, never which code it was. */
uint64_t bitbang_access_mask(const char *peer_id);

/* bb_access_has on this peer's mask. */
static inline bool bitbang_access_peer_has(const char *peer_id, uint64_t need)
{
    return bb_access_has(bitbang_access_mask(peer_id), need);
}

/* A fresh challenge for an offer to `peer`, as standard base64 with padding
 * (24 characters and a NUL). It replaces any challenge held for that peer, so
 * only the latest offer's can be answered. 0, or -1 with no peer. */
#define BITBANG_CHALLENGE_B64_LEN 25
int  bitbang_verify_issue_challenge(const char *peer, char out[BITBANG_CHALLENGE_B64_LEN]);

/* Decrypt and check the answer's encrypted_request: the code, then that the
 * payload belongs to this connection (its challenge and its DTLS
 * fingerprint). 0 on success; the nonce is held until the data channel
 * opens. The two failures the browser is told about, being the person's to
 * act on: BITBANG_VERIFY_BAD_CODE when the code is none of the device's (a
 * link mistyped or cut short), BITBANG_VERIFY_SHARE_OFF when it's the share
 * code and the owner has turned the share link off. */
#define BITBANG_VERIFY_BAD_CODE (-2)
#define BITBANG_VERIFY_SHARE_OFF (-3)

/* Close every session that came in on the share link, for turning the share
 * link off. Returns how many. */
int bitbang_verify_close_share_sessions(void);
int  bitbang_verify_handle_answer(const char *answer_json, size_t len);

/* Send sha256(nonce) as a stream-0 SYN frame. Call when the data channel
 * opens; the browser shows nothing until it arrives. */
int  bitbang_verify_send_reply(const char *peer_id, void *data_channel);

void bitbang_verify_reset(void);

/* The data-channel wire protocol version this device speaks.
 *
 * 3, not the Go side's 4. v4 is per-stream flow control -- window_update and
 * stream_reset -- and nothing here implements either. It used to say 4 anyway,
 * which a v3 browser never noticed. A v4 connector did: the Go CLI negotiated
 * v4, enforced send credit, and would have stopped every stream it sent on
 * after the 1 MiB initial window, waiting for a window_update this device
 * never sends (swsp.md, 2026-10-02). Raise it when flow control exists. */
#define BITBANG_SWSP_VERSION 3

/* Add a stream type to what the device advertises in ready.caps, beside
 * "http", which is always there.
 *
 * For a component that serves a stream type of its own -- the console -- and
 * may or may not be in the build or enabled, which this component cannot know.
 * Call it from that component's init, before any session; the string must
 * outlive the program, and a repeat is ignored.
 *
 * `need` is the access a session must hold to be told about it
 * (bitbang_access.h): a session without the console's bit never sees
 * "console" in its caps, so its page doesn't offer one. 0 for everyone. */
void bitbang_swsp_advertise(const char *cap, uint64_t need);

/* The build of the browser files this device serves at /__bitbang__/, sent in
 * ready as "ui" (at most 64 of [A-Za-z0-9_-]). Its presence is what tells the
 * label worker to ask this device for those files and for the meta-pages
 * rather than use the server's copies, so it is set only by bitbang_httpd,
 * once it has files to serve. The string must outlive the program; NULL
 * clears it. */
void bitbang_swsp_set_ui(const char *build);

/* Called when a queued frame could not be sent.
 *
 * bitbang_swsp_send_frame returns as soon as the frame is queued, so its
 * success says nothing about delivery -- a sender with no other signal keeps
 * pushing to a peer that has gone away. This is that signal.
 *
 * Called from the sender task, so do not block in it and do not take a lock
 * that a sender might hold while queueing: that call waits for queue space,
 * and the two together would deadlock. Record and return. */
typedef void (*bitbang_send_failed_fn)(const char *peer_id, void *dc,
                                       uint32_t stream, int status);
void bitbang_swsp_set_send_failed_handler(bitbang_send_failed_fn fn);

/* Control messages on stream 0 that the core does not itself handle.
 *
 * Stream 0 is reliable and ordered, which is why control lives here and not on
 * a media channel: a stream channel is maxRetransmits 0, so a subscribe sent
 * there can vanish with nothing to notice. Same split as RTP and RTCP.
 *
 * `msg` is the parsed frame; return 0 if handled, -1 to let it fall through to
 * the ignored log. Set once at init. */
typedef int (*bitbang_swsp_control_fn)(const char *peer_id, void *dc,
                                       const char *type, const void *msg,
                                       void *user);
void bitbang_swsp_set_control_handler(bitbang_swsp_control_fn fn, void *user);

/* A PIN every session must give before anything but the control channel is
 * served: the browser shows its PIN box when the device answers connect with
 * auth_required, as bitbang-python's and bitbangproxy's --pin do. NULL or ""
 * for none. Only its SHA-256 is kept. Callable at any time: a change applies
 * to sessions that connect afterwards, and one already in stays in. */
void bitbang_swsp_set_pin(const char *pin);

/* Whether this peer may be served: true with no PIN set, or once it has given
 * the right one. */
bool bitbang_swsp_peer_authed(const char *peer_id);

/* Handle a stream-0 frame from the browser. Answers `connect` with `ready`. */
int bitbang_swsp_handle_control(const char *peer_id, void *dc,
                                const uint8_t *frame, size_t len);

/* Take over non-zero streams. The bridge in bitbang_httpd registers itself
 * here; the built-in hello-world answer below is what runs when nothing
 * does. Registration rather than a direct call because bitbang_httpd
 * depends on this component, and the dependency cannot run both ways.
 *
 * Called on the data-channel task: park work, do not do it here. */
typedef int (*bitbang_swsp_stream_fn)(const char *peer_id, void *dc,
                                      uint32_t stream, uint16_t flags,
                                      const uint8_t *payload, size_t len);
void bitbang_swsp_set_stream_handler(bitbang_swsp_stream_fn fn);
bitbang_swsp_stream_fn bitbang_swsp_get_stream_handler(void);

/* Answer a request that arrived as a SYN on its own stream. */
int bitbang_http_handle_request(const char *peer_id, void *dc,
                                uint32_t stream,
                                const uint8_t *frame, size_t len);

int bitbang_swsp_send_frame(const char *peer_id, void *dc,
                            uint32_t stream, uint16_t flags,
                            const char *payload, size_t plen);

/* The most body an HTTP response puts in one DAT frame.
 *
 * Under the video's message size on purpose. usrsctp takes a message only when
 * the whole of it fits in the send buffer, which video keeps full, and space
 * comes back a packet at a time as the browser acknowledges. Video's 3500-byte
 * messages (BITBANG_STREAM_CHUNK_DEFAULT) are waiting for it -- so a larger frame
 * only ever finds room when the camera pauses. Measured: 5.9 KB settings
 * replies sat in the send call for 12-18 s while 1 KB frames on the same
 * channel went out in a millisecond, and every frame queued behind them
 * waited too.
 *
 * A body is a byte stream, so splitting it costs nothing but frames (swsp.md,
 * *Chunking modes*). Not for a WebSocket message, whose frame boundary is the
 * message's. */
#define BITBANG_SWSP_BODY_MAX 2048

/* The data channel SWSP runs on. A device that declares no channels gets a
 * single one with this name, so it is both the default and the label. */
#define BITBANG_SWSP_CHANNEL "bitbang"

/* Told when a channel other than the SWSP one opens, which is the only place
 * a handle for it appears. Register before the first session. */
typedef void (*bitbang_channel_open_fn)(void *dc, const char *label,
                                        const char *peer_id);
void bitbang_set_channel_open_handler(bitbang_channel_open_fn fn);
bitbang_channel_open_fn bitbang_get_channel_open_handler(void);

/* Told when a peer's connection is gone, so whatever was held for it can be
 * released. The other half of the open handler above.
 *
 * By peer rather than by channel, for two reasons. The SDK has no working
 * channel-close callback -- the type exists and is documented as not
 * supported -- while peer disconnect it does report. And a peer is what a
 * component actually holds things against: a slot belongs to whoever
 * connected, not to one of the channels they opened.
 *
 * Without this, a component can only discover a departure by sending to it
 * and failing, which means anything it is not currently sending to is
 * invisible. That cost an afternoon: audio stopped sending to paused
 * listeners, so a page waiting at its play button could never be reaped, its
 * slot leaked, and the heuristic covering for it started taking slots from
 * pages that were still there.
 *
 * Fires on DISCONNECTED and on FAILED, so it can arrive for a peer that was
 * never fully up, and it may arrive more than once. Handlers should be happy
 * to be told about a peer they are holding nothing for. */
typedef void (*bitbang_peer_gone_fn)(const char *peer_id);
void bitbang_set_peer_gone_handler(bitbang_peer_gone_fn fn);
bitbang_peer_gone_fn bitbang_get_peer_gone_handler(void);

/* The same notice for a component, beside the application's handler rather
 * than in place of it -- set_ above takes one handler, and a component taking
 * it would silently take it from the application. The console uses this to
 * close a viewer the moment its session ends, instead of finding out by
 * sending to it for five seconds and logging every failure. Registering twice
 * is harmless; ESP_ERR_NO_MEM when the few slots are full. */
esp_err_t bitbang_add_peer_gone_handler(bitbang_peer_gone_fn fn);

/* Tell the application's handler and every component's. For the signaling
 * layer, which hears about the disconnect. */
void bitbang_peer_gone_notify(const char *peer_id);
