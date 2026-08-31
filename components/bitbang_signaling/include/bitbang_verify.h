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
