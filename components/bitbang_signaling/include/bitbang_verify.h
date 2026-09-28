#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Decrypt and check the answer's encrypted_request. 0 on success; the nonce
 * is held until the data channel opens. */
int  bitbang_verify_handle_answer(const char *answer_json, size_t len);

/* Send sha256(nonce) as a stream-0 SYN frame. Call when the data channel
 * opens; the browser shows nothing until it arrives. */
int  bitbang_verify_send_reply(const char *peer_id, void *data_channel);

void bitbang_verify_reset(void);

/* The data-channel wire protocol version this device speaks. Matches
 * protocol.SWSPVersion on the Go side. */
#define BITBANG_SWSP_VERSION 4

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

/* -- what this device tells a browser it can do -- */

/*
 * Add a capability to the `caps` list in the `ready` message.
 *
 * A cap names a reserved endpoint this device answers: "settings", "console",
 * "ota". "http" is always there and means the browser may open a stream per
 * request. Nothing here loads code and nothing renders differently because of
 * one -- a cap exists so a page can offer what is actually there, which the
 * device is the only thing that knows. A build with no console module should not
 * grow a Console button.
 *
 * Deliberately not what decides which library a page fetches. Every device has
 * settings and almost no page embeds the panel, so a cap is a bad predictor of
 * what to load; an element in the page is a good one. And streams are not caps
 * at all, because a channel label already carries the presentation, the
 * component and the codec, earlier and more exactly than a name could.
 *
 * Call before signaling connects. bitbang_start does it for the modules it
 * starts, which is why an application usually calls nothing -- this is for a
 * device that answers a reserved path some other way.
 *
 * Copied by reference: the string must outlive the device, which a literal does.
 *
 * On a breaking change to one of these wire formats the answer is a new name,
 * "settings2", and not a version field. It is a name in a lookup, not a
 * compatibility relation, so nothing grows fallback chains or ranges. A device
 * that speaks both advertises both and the server picks the newest it renders,
 * which is a mixed fleet handled without a negotiation protocol.
 */
esp_err_t bitbang_caps_add(const char *cap);
