/*
 * One media stream out of this device, and the bookkeeping every one of them
 * needs.
 *
 * What a component used to have to write for itself: a table of subscriber
 * slots, the scan that matches a peer to one, subscribe and unsubscribe, the
 * reclaim of a slot held by a page that never asked for anything, the frame
 * header, the split into chunks, the fan-out, what to do when one subscriber
 * fails and the others have not, and the counters that say how it went.
 *
 * The camera and the microphone each wrote all of that, separately, and the
 * copies drifted. Audio had no stall detection, so a page that stopped
 * reading kept its audio slot forever while its video slot was reclaimed --
 * which is how a device with slots to spare started refusing listeners. The
 * fix at the time was a function for the camera to call when it noticed a
 * peer leaving, which is to say: a patch for two implementations disagreeing.
 *
 * So one implementation. A component registers what it carries, and then
 * hands over whole frames:
 *
 *     static bb_stream_t *s_video;
 *
 *     bb_stream_desc_t d = {
 *         .name = "cam/video", .protocol = "bitbang-stream/mjpeg",
 *         .chunk_payload = 3500, .stall_ms = 5000,
 *     };
 *     bb_stream_register(&d, &s_video);
 *     ...
 *     bb_stream_send(s_video, jpeg, len, pts_ms, BB_STREAM_FLAG_KEYFRAME);
 *
 * Nothing here knows about cameras or microphones, and no component knows
 * about any other. This mirrors what stream-shim.js does in the browser,
 * where a renderer is only ever a codec and the shim owns subscription and
 * dispatch. The device had no equivalent, and that asymmetry is what this
 * closes.
 *
 * See av-streaming-api.md, which is the authority for the frame header.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Every chunk of a frame that can be decoded without the ones before it. All
   of MJPEG; only an IDR of H.264. */
#define BB_STREAM_FLAG_KEYFRAME 0x0001

/* Decoder configuration rather than a picture: H.264 parameter sets, or
 * whatever a future codec needs before its first frame means anything.
 *
 * A receiver must hand this to its decoder and draw nothing for it. Nothing
 * in MJPEG ever sets it -- every JPEG carries its own tables -- which is
 * exactly why it has to be designed rather than discovered, since testing on
 * the S3 will never produce one.
 *
 * Uses a bit the header already reserved. See av-streaming-api.md. */
#define BB_STREAM_FLAG_CONFIG   0x0002

typedef struct bb_stream bb_stream_t;

typedef struct {
    /* The data channel label, which is also what a browser subscribes to --
       "cam/video". Must outlive the stream; a string literal is expected. */
    const char *name;
    /* Sub-protocol, reaching the peer in the DCEP OPEN so the far side can
       pick a renderer before the first frame -- "bitbang-stream/mjpeg". */
    const char *protocol;

    /* Largest payload in one chunk, before the header is added. Sized so that
       header plus payload still fits one SCTP fragment where that matters. A
       frame smaller than this goes as a single chunk. */
    uint16_t chunk_payload;

    /* How long a subscriber may take nothing before its slot is reclaimed and
       its session closed. Zero disables it.
     *
     * This is the field audio did not have. It is not optional for anything
     * that fans out to a fixed number of slots: without it one page that
     * stops reading holds a slot until something else happens to notice. */
    uint32_t stall_ms;

    /* Delivery policy for the channel. The defaults -- unordered, no lifetime,
       no retransmit limit -- are what live media wants: a late frame is worth
       less than the one behind it, and holding the transport for a
       retransmission costs every frame after it. */
    bool     ordered;
    uint16_t max_packet_lifetime_ms;
    uint16_t max_retransmits;

    /* A subscriber just arrived and needs a frame it can start decoding at.
     *
     * With MJPEG this is free, because every frame is independently
     * decodable and the next one along will do. With H.264 a viewer can
     * decode nothing until the next IDR, so at a two second GOP a new tab
     * shows blank for up to two seconds -- and with several viewers joining
     * at different moments there is no arrival this is not true for.
     *
     * MUST BE CHEAP. This runs on the SDK's event thread with its callback
     * list locked, so it may set a flag the capture task reads and nothing
     * more. Encoding here would stall every other event behind it.
     *
     * Optional. A codec whose frames are all keyframes leaves it NULL. */
    void (*want_keyframe)(void *user);
    void  *user;
} bb_stream_desc_t;

typedef struct {
    uint32_t frames_sent;      /* frames that reached at least one subscriber */
    uint32_t chunks_sent;
    uint32_t chunks_dropped;   /* abandoned mid-frame after a send failed */
    uint32_t bytes_sent;       /* payload of delivered frames, not per peer */

    /* Where a slow bb_stream_send spent its time, split three ways so the
     * answer stops being a guess.
     *
     * A producer timing the whole call learns only that it was slow. These
     * say whether it waited on this stream's own lock -- another producer,
     * or a subscriber arriving -- or inside the transport, or neither, which
     * would leave the chunking and staging done here.
     *
     * Microseconds, summed over the window, cleared with the rest. */
    uint32_t lock_us;          /* acquiring s->lock for the snapshot */
    uint32_t transport_us;     /* inside app_webrtc_send_data_channel_message */
    uint32_t transport_worst_us;
    uint32_t sends;            /* transport calls, so the averages divide */
} bb_stream_stats_t;

/*
 * Register a stream. Call before the first offer goes out, since the channel
 * has to reach the SDP.
 */
esp_err_t bb_stream_register(const bb_stream_desc_t *desc, bb_stream_t **out);

/*
 * Declare every registered stream as a data channel.
 *
 * bitbang_start calls this, and a sketch should not: registration goes
 * between bitbang_init and bitbang_start, and this is what closes that
 * window. Calling it again logs a warning and does nothing, because a second
 * declaration would fill the SDK's channel table and cost the last stream
 * its slot.
 */
esp_err_t bb_stream_declare_all(void);

/*
 * The three events, fanned in once rather than chained between components.
 *
 * Whoever owns the WebRTC callbacks calls these; they find the stream the
 * event belongs to by label, or apply to all of them where that is the right
 * scope. bb_stream_on_control returns true if it handled the message, so a
 * caller can fall through to its own control messages.
 */
void bb_stream_on_channel_open(void *dc, const char *label, const char *peer_id);
void bb_stream_on_peer_gone(const char *peer_id);
bool bb_stream_on_control(const char *peer_id, const char *name, bool on);

/*
 * Whether anything is listening. A producer should check before doing the
 * work of making a frame -- a microphone nobody is listening to still costs a
 * capture and a u-law pass.
 */
bool bb_stream_has_subscribers(bb_stream_t *s);

/*
 * Bytes every subscriber needs before any frame will decode, replayed to each
 * one as it arrives.
 *
 * For H.264 these are the parameter sets. A viewer that joins mid-stream has
 * not seen them and cannot decode a thing without them -- and if the encoder
 * emits them only once at startup, that viewer never will. Holding a copy is
 * the only way a device that fans one stream out to several viewers can
 * answer a late arrival at all.
 *
 * Copied, so the caller may reuse its buffer. Sent with
 * BB_STREAM_FLAG_CONFIG, as its own message, ahead of frames. Set it again
 * to replace it; pass NULL to clear.
 *
 * Nothing calls this for MJPEG, where every frame carries its own tables.
 */
int bb_stream_set_preamble(bb_stream_t *s, const void *bytes, size_t len);

/*
 * Send one frame to every subscriber.
 *
 * Splits into chunks, writes the header on each, and fans out. A failure
 * belongs to one subscriber rather than to the frame: the rest of that
 * subscriber's frame is abandoned and the others still get theirs.
 *
 * Returns the number of subscribers that took the whole frame, or a negative
 * esp_err_t. Zero is not an error -- it means nobody was listening.
 */
int bb_stream_send(bb_stream_t *s, const void *bytes, size_t len,
                   uint32_t pts_ms, uint16_t flags);

/*
 * Read and clear the counters, for the caller's own periodic log line. The
 * producer owns its reporting cadence; this only supplies the numbers that
 * belong to the transport half.
 */
void bb_stream_take_stats(bb_stream_t *s, bb_stream_stats_t *out);

#ifdef __cplusplus
}
#endif
