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
 *     static bitbang_stream_t *s_video;
 *
 *     bitbang_stream_desc_t d = BITBANG_STREAM_DESC_DEFAULT();
 *     d.presentation = "cam";
 *     d.component    = "video";
 *     d.codec        = "mjpeg";
 *     bitbang_stream_register(&d, &s_video);
 *     ...
 *     bitbang_stream_send(s_video, jpeg, len, pts_ms, BITBANG_STREAM_FLAG_KEYFRAME);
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
#define BITBANG_STREAM_FLAG_KEYFRAME 0x0001

/* Decoder configuration rather than a picture: H.264 parameter sets, or
 * whatever a future codec needs before its first frame means anything.
 *
 * A receiver must hand this to its decoder and draw nothing for it. Nothing
 * in MJPEG ever sets it -- every JPEG carries its own tables -- which is
 * exactly why it has to be designed rather than discovered, since testing on
 * the S3 will never produce one.
 *
 * Uses a bit the header already reserved. See av-streaming-api.md. */
#define BITBANG_STREAM_FLAG_CONFIG   0x0002

typedef struct bitbang_stream bitbang_stream_t;

/* Largest payload in one chunk, before the 16-byte header.
 *
 * Three SCTP fragments. usrsctp fragments at 1172 bytes, and three is
 * measured: one is more messages for the same bytes, and more inflates srtt
 * to 114-120 ms with the worst single wait going 64 -> 143 ms, because
 * inflated srtt grows cwnd, each SACK then acknowledges more and costs more
 * to process. See the contention section of esp32-video-transport.md.
 *
 * A number no application author should have to know, which is why it is the
 * default rather than a required field. */
#define BITBANG_STREAM_CHUNK_DEFAULT (3 * 1172 - 16)

typedef struct {
    /* What a page element binds to, and which stream within it:
       "cam" + "video" become the channel label "cam/video".
     *
     * Split rather than one string because the presentation is the half that
     * has a counterpart outside the C code -- it is what an element spells in
     * data-bitbang-stream. It is also the sync domain: streams sharing a
     * presentation share one playback clock in the browser, and streams in
     * different presentations can never be in step. So a second camera is
     * "rear", not "cam2" -- an index is the one thing this should not be.
     *
     * Composed and stored here, so these need not outlive the call. */
    const char *presentation;
    const char *component;

    /* Which renderer the far side loads -- "mjpeg", "ulaw". Sent in the DCEP
       OPEN as "bitbang-stream/<codec>", so a browser can pick a decoder
       before the first frame arrives. Just the codec: the prefix is this
       module's business and restating it is a typo waiting to happen. */
    const char *codec;

    /* Sample rate, for a codec that has one. Appended as ";rate=16000".
     *
     * Not cosmetic. The browser parses "bitbang-stream/<codec>[;rate=N]" and
     * falls back to 16000 when it is absent, so device and browser agreed by
     * coincidence for as long as nothing sent it -- an 8 kHz device would
     * have played at double speed with every layer reporting success. Zero
     * for a codec with no rate, such as MJPEG. */
    uint32_t rate;

    /* Largest payload in one chunk, before the header is added. Zero takes
       BITBANG_STREAM_CHUNK_DEFAULT, which is what you want unless you have
       measured otherwise. A frame smaller than this goes as a single chunk. */
    uint16_t chunk_payload;

    /* How long a subscriber may take nothing before its slot is reclaimed and
       its session closed. Zero takes BITBANG_STREAM_STALL_DEFAULT; pass
       BITBANG_STREAM_STALL_NEVER to turn it off.
     *
     * This is the field audio did not have. It is not optional for anything
     * that fans out to a fixed number of slots: without it one page that
     * stops reading holds a slot until something else happens to notice.
     *
     * Taking nothing is not enough on its own: a subscriber whose peer is
     * still acknowledging, with its receive window open, is slow rather than
     * gone -- a session in slow start on a long path, with frames bigger than
     * the send buffer, took no whole frame for 5 s and was closed, and the
     * page reconnected into the same thing (2026-10-11). It is kept until it
     * is also quiet for this long, or its window closes. */
    uint32_t stall_ms;

    /* Delivery policy for the channel, and the library's opinion rather than
       the caller's: unordered, no lifetime, no retransmit limit is what live
       media wants, because a late frame is worth less than the one behind it
       and holding the transport for a retransmission costs every frame after
       it. Both registrations in the tree set exactly these, which is why they
       are defaults now.
     *
     * Ordered is the one worth setting deliberately, for a channel carrying
     * something that is not media. The two reliability limits are inert on
     * every path measured -- see the partial reliability section of
     * esp32-video-transport.md -- and are populated because the request
     * reaching the transport intact is worth more than the field being
     * ignored below. */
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
} bitbang_stream_desc_t;

/* How long a subscriber may deliver nothing before its slot is freed.
 *
 * This was once a count of consecutive failed frames, which is the wrong
 * unit: at a 250 ms send timeout three of them is 750 ms, and a relayed
 * connection whose congestion window is still opening needs longer than that
 * to place its first frame. A phone was dropped 1.39 seconds after its
 * channel opened, having never received anything, with its browser waiting
 * for frames that would never come.
 *
 * The clock starts when the channel opens, so a subscriber is judged on
 * whether it has ever delivered rather than on how it started. Long enough
 * for a slow start on a relay, short enough that one which has genuinely
 * stopped reading cannot pace the others for long -- and the slot count is
 * small, so a wedged subscriber is expensive. */
#define BITBANG_STREAM_STALL_DEFAULT 5000
#define BITBANG_STREAM_STALL_NEVER   UINT32_MAX

/* A desc with the delivery policy filled in, so a registration says only
 * what is true of that stream:
 *
 *     bitbang_stream_desc_t v = BITBANG_STREAM_DESC_DEFAULT();
 *     v.presentation = "cam";
 *     v.component    = "video";
 *     v.codec        = "mjpeg";
 *     bitbang_stream_register(&v, &s_video);
 *
 * Four fields of information where there were seven, five of which were
 * identical in both registrations in this tree. */
#define BITBANG_STREAM_DESC_DEFAULT() (bitbang_stream_desc_t){     \
    .chunk_payload          = BITBANG_STREAM_CHUNK_DEFAULT,         \
    .stall_ms               = BITBANG_STREAM_STALL_DEFAULT,         \
    .ordered                = false,                                \
    .max_packet_lifetime_ms = 0,                                    \
    .max_retransmits        = 0,                                    \
}

typedef struct {
    uint32_t frames_sent;      /* frames that reached at least one subscriber */
    uint32_t chunks_sent;
    uint32_t chunks_dropped;   /* abandoned mid-frame after a send failed */
    uint32_t bytes_sent;       /* payload of delivered frames, not per peer */
    uint32_t frames_skipped;   /* not started for a subscriber, its send
                                  buffer having no room to finish them; per
                                  subscriber */

    /* Where a slow bitbang_stream_send spent its time, split three ways so the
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
} bitbang_stream_stats_t;

/*
 * Register a stream. Call before the first offer goes out, since the channel
 * has to reach the SDP.
 */
esp_err_t bitbang_stream_register(const bitbang_stream_desc_t *desc, bitbang_stream_t **out);

/*
 * The timebase pts_ms is on.
 *
 * Every stream in a presentation must stamp from one monotonic clock, because
 * the browser puts them in step by comparing their timestamps: audio
 * publishes its playback position and video paints against it. Two streams
 * stamped from different clocks drift, with every layer reporting healthy.
 *
 * That held by coincidence before this existed -- audio called
 * esp_timer_get_time and video took the camera driver's fb->timestamp, which
 * agree because the driver stamps from the same timer. Nothing said they had
 * to. A capture path stamping from gettimeofday, or from a hardware encoder's
 * own counter, would have been wrong in a way nothing would have caught.
 *
 * A frame buffer that already carries a timestamp on this timebase can be
 * used directly; fb->timestamp is one.
 */
uint32_t bitbang_stream_now_ms(void);

/*
 * Internal: called by bitbang_start.
 *
 * Declare every registered stream as a data channel.
 *
 * bitbang_start calls this, and a sketch should not: registration goes
 * between bitbang_init and bitbang_start, and this is what closes that
 * window. Calling it again logs a warning and does nothing, because a second
 * declaration would fill the SDK's channel table and cost the last stream
 * its slot.
 */
esp_err_t bitbang_stream_declare_all(void);

/*
 * Internal: called by bitbang_start's WebRTC callbacks. A sketch does not call
 * these.
 *
 * The three events, fanned in once rather than chained between components.
 *
 * Whoever owns the WebRTC callbacks calls these; they find the stream the
 * event belongs to by label, or apply to all of them where that is the right
 * scope. bitbang_stream_on_control returns true if it handled the message, so a
 * caller can fall through to its own control messages.
 */
void bitbang_stream_on_channel_open(void *dc, const char *label, const char *peer_id);
void bitbang_stream_on_peer_gone(const char *peer_id);
bool bitbang_stream_on_control(const char *peer_id, const char *name, bool on);

/*
 * Whether anything is listening. A producer should check before doing the
 * work of making a frame -- a microphone nobody is listening to still costs a
 * capture and a u-law pass.
 */
bool bitbang_stream_has_subscribers(bitbang_stream_t *s);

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
 * BITBANG_STREAM_FLAG_CONFIG, as its own message, ahead of frames. Set it again
 * to replace it; pass NULL to clear.
 *
 * Producer task only: call it from the task that calls bitbang_stream_send
 * for this stream. The send reads the preamble after letting go of the lock,
 * so replacing it from another task can free it partway through a send.
 *
 * Nothing calls this for MJPEG, where every frame carries its own tables.
 */
int bitbang_stream_set_preamble(bitbang_stream_t *s, const void *bytes, size_t len);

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
int bitbang_stream_send(bitbang_stream_t *s, const void *bytes, size_t len,
                        uint32_t pts_ms, uint16_t flags);

/*
 * Read and clear the counters, for the caller's own periodic log line. The
 * producer owns its reporting cadence; this only supplies the numbers that
 * belong to the transport half.
 */
void bitbang_stream_take_stats(bitbang_stream_t *s, bitbang_stream_stats_t *out);

#ifdef __cplusplus
}
#endif
