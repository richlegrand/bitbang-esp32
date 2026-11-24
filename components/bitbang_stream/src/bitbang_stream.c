/*
 * Subscriber slots, framing and fan-out, once instead of once per component.
 *
 * See bitbang_stream.h for why this exists. The short version: the camera and
 * the microphone each had their own copy, the copies disagreed about when a
 * peer was gone, and the disagreement leaked slots.
 *
 * Locking. One mutex per stream, covering its slot table. It is taken for the
 * length of a scan and never across a send -- a send can block for the SCTP
 * buffer timeout, and holding the table for that would stall every event the
 * SDK wants to deliver. The send loop works from a snapshot taken under the
 * lock, which is the same shape the camera used and for the same reason.
 *
 * No path takes this lock before raising an event, and the events arrive on
 * the SDK's thread with its own callback list locked, so there is no cycle.
 * Worth keeping true.
 */

#include "bitbang_stream.h"

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "app_webrtc.h"

static const char *TAG = "bitbang_stream";

/* Sized to the session cap: a subscriber cannot have a channel without a
   session, so more slots than sessions could never fill. */
#define BITBANG_STREAM_MAX_SUBS   CONFIG_KVS_MAX_CONCURRENT_STREAMS

/* How many streams one device may register. Two today, video and audio. */
#define BITBANG_STREAM_MAX        4

/* The wire header, in one place.
 *
 * frame_id u32 | chunk_index u16 | chunk_count u16 | flags u16 |
 * reserved u16 | pts_ms u32
 *
 * It was written by hand in two files with two sets of constants, so the
 * format the browser parses had two independent definitions on this side and
 * nothing that would notice them drifting. av-streaming-api.md is the
 * authority; this is its only implementation here. */
#define BITBANG_STREAM_HEADER 16

typedef struct {
    void   *dc;
    char    peer[64];
    bool    subscribed;
    int64_t last_ok;     /* when this subscriber last took a whole frame */
    /* Owes the preamble. Set when it subscribes, cleared by the producer on
       its next send -- not by the subscribe itself, which runs on the SDK's
       event thread and must not touch the staging buffer or block. */
    bool    needs_preamble;
} bb_sub_t;

struct bitbang_stream {
    bitbang_stream_desc_t  desc;
    /* Composed from the desc and stored here, because the SDK keeps the
       pointers rather than the strings, and because a caller building a desc
       on its stack should not have to know that. "cam" + "video" ->
       "cam/video"; "ulaw" + 16000 -> "bitbang-stream/ulaw;rate=16000". */
    char                   name[64];
    char                   protocol[64];
    bb_sub_t               subs[BITBANG_STREAM_MAX_SUBS];
    SemaphoreHandle_t      lock;
    uint32_t               frame_id;
    bitbang_stream_stats_t stats;
    int64_t                listening_said;   /* still_listening's last line */
    /* Staging for header plus payload, so a chunk reaches the send as one
       buffer. Allocated per stream at its own chunk size rather than sized
       for the largest, and in PSRAM because internal RAM is the scarce pool
       and this is kilobytes. */
    uint8_t               *stage;
    /* Logged once per run of failures rather than per frame: a send that
       fails on one frame fails on all of them, and the repeat drowns out
       whatever else the log was about to say. */
    uint32_t               failures;
    /* What a late joiner needs before any frame decodes. See
       bitbang_stream_set_preamble. NULL for a codec that needs nothing. */
    uint8_t               *preamble;
    size_t                 preamble_len;
};

static struct bitbang_stream s_streams[BITBANG_STREAM_MAX];
static int               s_count;

static void put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t) v;
    p[1] = (uint8_t) (v >> 8);
}

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t) v;
    p[1] = (uint8_t) (v >> 8);
    p[2] = (uint8_t) (v >> 16);
    p[3] = (uint8_t) (v >> 24);
}

static bitbang_stream_t *by_label(const char *label)
{
    if (label == NULL) {
        return NULL;
    }
    for (int i = 0; i < s_count; i++) {
        if (strcmp(s_streams[i].name, label) == 0) {
            return &s_streams[i];
        }
    }
    return NULL;
}

/* -- registration ------------------------------------------------------ */

esp_err_t bitbang_stream_register(const bitbang_stream_desc_t *desc, bitbang_stream_t **out)
{
    if (desc == NULL || desc->presentation == NULL || desc->component == NULL ||
        desc->codec == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_count >= BITBANG_STREAM_MAX) {
        ESP_LOGE(TAG, "too many streams; raise BITBANG_STREAM_MAX");
        return ESP_ERR_NO_MEM;
    }

    bitbang_stream_t *s = &s_streams[s_count];
    memset(s, 0, sizeof(*s));
    s->desc = *desc;

    /* Zero means "the library's answer", which is the whole point of the
       default macro -- a caller who filled the struct by hand still gets a
       working chunk size and stall timeout rather than a stream that refuses
       to register. */
    if (s->desc.chunk_payload == 0) {
        s->desc.chunk_payload = BITBANG_STREAM_CHUNK_DEFAULT;
    }
    if (s->desc.stall_ms == 0) {
        s->desc.stall_ms = BITBANG_STREAM_STALL_DEFAULT;
    }
    if (s->desc.stall_ms == BITBANG_STREAM_STALL_NEVER) {
        s->desc.stall_ms = 0;           /* 0 is what the stall check reads */
    }

    if (snprintf(s->name, sizeof(s->name), "%s/%s",
                 desc->presentation, desc->component) >= (int) sizeof(s->name)) {
        ESP_LOGE(TAG, "'%s/%s' does not fit a channel label",
                 desc->presentation, desc->component);
        return ESP_ERR_INVALID_ARG;
    }
    if (by_label(s->name) != NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (desc->rate != 0) {
        snprintf(s->protocol, sizeof(s->protocol), "bitbang-stream/%s;rate=%u",
                 desc->codec, (unsigned) desc->rate);
    } else {
        snprintf(s->protocol, sizeof(s->protocol), "bitbang-stream/%s",
                 desc->codec);
    }

    s->lock = xSemaphoreCreateMutex();
    s->stage = heap_caps_malloc(BITBANG_STREAM_HEADER + s->desc.chunk_payload,
                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s->lock == NULL || s->stage == NULL) {
        if (s->lock) vSemaphoreDelete(s->lock);
        free(s->stage);
        return ESP_ERR_NO_MEM;
    }

    s_count++;
    if (out) {
        *out = s;
    }
    ESP_LOGI(TAG, "registered '%s' (%s), %u byte chunks, stall %u ms",
             s->name, s->protocol,
             (unsigned) s->desc.chunk_payload, (unsigned) s->desc.stall_ms);
    return ESP_OK;
}

uint32_t bitbang_stream_now_ms(void)
{
    return (uint32_t) (esp_timer_get_time() / 1000);
}

esp_err_t bitbang_stream_declare_all(void)
{
    /* Once. bitbang_start owns this call, and a sketch that also makes it --
     * as every sketch did before bitbang_start existed -- would otherwise
     * declare each channel twice, fill the SDK's channel table, and lose the
     * last stream to "too many declared data channels" with nothing pointing
     * at the cause. A warning rather than an error, so a sketch written
     * against the old arrangement still comes up. */
    static bool declared;
    if (declared) {
        ESP_LOGW(TAG, "already declared; bitbang_start does this now");
        return ESP_OK;
    }
    declared = true;

    for (int i = 0; i < s_count; i++) {
        bitbang_stream_t *s = &s_streams[i];
        bitbang_stream_desc_t *d = &s->desc;
        /* Static, because the SDK keeps the pointer rather than the value. */
        static app_webrtc_data_channel_init_t init[BITBANG_STREAM_MAX];
        init[i].ordered = d->ordered;
        init[i].max_packet_lifetime_ms = d->max_packet_lifetime_ms;
        init[i].max_retransmits = d->max_retransmits;
        init[i].protocol = s->protocol;
        if (app_webrtc_declare_data_channel(s->name, &init[i]) != WEBRTC_STATUS_SUCCESS) {
            ESP_LOGE(TAG, "could not declare '%s'", s->name);
            return ESP_FAIL;
        }
    }
    return ESP_OK;
}

/* -- slots ------------------------------------------------------------- */

/* Give a slot back, matched by handle. The handle is what a sender has when
   a send fails; the peer is what an event carries. Both are needed. */
static void release_by_dc(bitbang_stream_t *s, void *dc)
{
    int slot = -1;
    xSemaphoreTake(s->lock, portMAX_DELAY);
    for (int i = 0; i < BITBANG_STREAM_MAX_SUBS; i++) {
        if (s->subs[i].dc == dc) {
            memset(&s->subs[i], 0, sizeof(s->subs[i]));
            slot = i;
            break;
        }
    }
    xSemaphoreGive(s->lock);
    if (slot >= 0) {
        ESP_LOGI(TAG, "%s: subscriber %d went away", s->name, slot);
    }
}

void bitbang_stream_on_channel_open(void *dc, const char *label, const char *peer_id)
{
    bitbang_stream_t *s = by_label(label);
    if (s == NULL) {
        return;
    }

    xSemaphoreTake(s->lock, portMAX_DELAY);
    int slot = -1, idle = -1;
    for (int i = 0; i < BITBANG_STREAM_MAX_SUBS; i++) {
        if (s->subs[i].dc == dc) {
            slot = i;                  /* re-opened on the same handle */
            break;
        }
        if (s->subs[i].dc == NULL && slot < 0) {
            slot = i;
        }
        if (!s->subs[i].subscribed && idle < 0) {
            idle = i;
        }
    }
    /* A slot is the sender's resource, so one held by a page that never asked
       for this stream has no claim on it when somebody else needs it. Without
       this, slots fill with handles nobody reclaimed and every later page is
       refused. */
    if (slot < 0 && idle >= 0) {
        ESP_LOGW(TAG, "%s: reclaiming subscriber %d, which never subscribed",
                 s->name, idle);
        slot = idle;
    }
    if (slot >= 0) {
        s->subs[slot].dc = dc;
        strlcpy(s->subs[slot].peer, peer_id ? peer_id : "",
                sizeof(s->subs[slot].peer));
        /* Not subscribed by the channel existing. Every stream is declared on
           every session, so a page that merely connected has this channel too
           and should not be sent to. */
        s->subs[slot].subscribed = false;
        s->subs[slot].last_ok = esp_timer_get_time();
    }
    xSemaphoreGive(s->lock);

    if (slot >= 0) {
        ESP_LOGI(TAG, "%s: subscriber %d has a channel", s->name, slot);
    } else {
        ESP_LOGW(TAG, "%s: no free subscriber slot", s->name);
    }
}

void bitbang_stream_on_peer_gone(const char *peer_id)
{
    if (peer_id == NULL || peer_id[0] == '\0') {
        return;
    }
    /* Every stream, not just the one that noticed. This is the whole reason
       the camera used to call into the audio component by hand. */
    for (int i = 0; i < s_count; i++) {
        bitbang_stream_t *s = &s_streams[i];
        int slot = -1;
        xSemaphoreTake(s->lock, portMAX_DELAY);
        for (int j = 0; j < BITBANG_STREAM_MAX_SUBS; j++) {
            if (s->subs[j].dc != NULL && strcmp(s->subs[j].peer, peer_id) == 0) {
                memset(&s->subs[j], 0, sizeof(s->subs[j]));
                slot = j;
                break;
            }
        }
        xSemaphoreGive(s->lock);
        if (slot >= 0) {
            ESP_LOGI(TAG, "%s: subscriber %d released, peer gone",
                     s->name, slot);
        }
    }
}

bool bitbang_stream_on_control(const char *peer_id, const char *name, bool on)
{
    bitbang_stream_t *s = by_label(name);
    if (s == NULL) {
        return false;      /* not ours; the caller may still want it */
    }

    xSemaphoreTake(s->lock, portMAX_DELAY);
    int slot = -1;
    for (int i = 0; i < BITBANG_STREAM_MAX_SUBS; i++) {
        if (s->subs[i].dc != NULL &&
            strcmp(s->subs[i].peer, peer_id ? peer_id : "") == 0) {
            s->subs[i].subscribed = on;
            /* Restarts the stall clock, so a subscriber is judged on what it
               has taken since it asked rather than on an older silence. */
            s->subs[i].last_ok = esp_timer_get_time();
            /* It has seen nothing, so it is owed the preamble. The producer
               sends it; this runs on the SDK's event thread. */
            s->subs[i].needs_preamble = on;
            slot = i;
            break;
        }
    }
    xSemaphoreGive(s->lock);

    if (slot >= 0) {
        ESP_LOGI(TAG, "%s: subscriber %d %s", s->name, slot,
                 on ? "subscribed" : "left");
        /* Outside the lock, and only ever a flag set: this thread has the
           SDK's callback list locked, so anything slower here stalls every
           other event behind it. See want_keyframe.
         *
         * Asked for on every arrival rather than only the first, because the
         * stream does not know what any one subscriber has already seen --
         * and a redundant IDR costs one frame where a missing one costs a
         * viewer the whole GOP. */
        if (on && s->desc.want_keyframe != NULL) {
            s->desc.want_keyframe(s->desc.user);
        }
    } else {
        ESP_LOGW(TAG, "%s: request from a peer with no channel yet", s->name);
    }
    return true;
}

bool bitbang_stream_has_subscribers(bitbang_stream_t *s)
{
    if (s == NULL) {
        return false;
    }
    bool any = false;
    xSemaphoreTake(s->lock, portMAX_DELAY);
    for (int i = 0; i < BITBANG_STREAM_MAX_SUBS; i++) {
        if (s->subs[i].dc != NULL && s->subs[i].subscribed) {
            any = true;
            break;
        }
    }
    xSemaphoreGive(s->lock);
    return any;
}

/* A subscriber took a whole frame. */
static void took_frame(bitbang_stream_t *s, void *dc)
{
    xSemaphoreTake(s->lock, portMAX_DELAY);
    for (int i = 0; i < BITBANG_STREAM_MAX_SUBS; i++) {
        if (s->subs[i].dc == dc) {
            s->subs[i].last_ok = esp_timer_get_time();
            break;
        }
    }
    xSemaphoreGive(s->lock);
}

/* Slow, or gone? A peer still sending -- acknowledgements count -- with its
   receive window open is reading, and only the link is short of what is being
   offered. One that has stopped reading closes its window; one that has gone
   says nothing. Anything this can't read (no link to ask) counts as gone,
   which is what every stall was before it.

   A peer still sending is not enough on its own: it must also be
   acknowledging what we send. On 2026-11-15 a browser kept polling for hours
   while none of the device's data reached it, and "is answering" kept the
   session the whole time (app_webrtc.h, ack_wait_ms). */
static bool still_listening(bitbang_stream_t *s, const char *peer, void *dc)
{
    app_webrtc_link_t l;
    if (app_webrtc_get_link(peer, dc, &l) != WEBRTC_STATUS_SUCCESS) {
        return false;
    }
    if (l.quiet_ms >= s->desc.stall_ms || l.peer_rwnd < l.sndbuf) {
        return false;
    }
    if (l.ack_wait_ms >= APP_WEBRTC_ACK_DEAD_MS) {
        ESP_LOGW(TAG, "%s: %s is sending (%u ms ago) but has acknowledged nothing for %u ms; "
                      "treating it as gone", s->name, peer, (unsigned) l.quiet_ms,
                 (unsigned) l.ack_wait_ms);
        return false;
    }
    /* Once per stall_ms, not once per frame. */
    int64_t now = esp_timer_get_time();
    if (now - s->listening_said > (int64_t) s->desc.stall_ms * 1000) {
        s->listening_said = now;
        ESP_LOGW(TAG, "%s: %s took no whole frame in %u ms, but is answering (%u ms ago, "
                      "window %u); keeping it", s->name, peer, (unsigned) s->desc.stall_ms,
                 (unsigned) l.quiet_ms, (unsigned) l.peer_rwnd);
    }
    return true;
}

/* A frame did not reach a subscriber for reasons that are not "the peer is
   gone" -- skipped for want of room, or a send that timed out. Hold the slot
   until it has delivered nothing for stall_ms and is no longer listening,
   then free it and close the session with it.
 *
 * Freeing the session matters as much as the slot: left alone it holds one of
 * very few concurrent sessions until ICE consent fails, which measured 30 to
 * 60 seconds -- long enough that reconnecting was refused. */
static void missed_frame(bitbang_stream_t *s, void *dc)
{
    char    gone[64] = "";
    int64_t stalled = 0;

    if (s->desc.stall_ms == 0) {
        return;
    }

    xSemaphoreTake(s->lock, portMAX_DELAY);
    for (int i = 0; i < BITBANG_STREAM_MAX_SUBS; i++) {
        if (s->subs[i].dc == dc) {
            stalled = esp_timer_get_time() - s->subs[i].last_ok;
            if (stalled > (int64_t) s->desc.stall_ms * 1000) {
                strlcpy(gone, s->subs[i].peer, sizeof(gone));
            }
            break;
        }
    }
    xSemaphoreGive(s->lock);

    /* Asked outside the lock: it takes the session list's. */
    if (gone[0] != '\0' && still_listening(s, gone, dc)) {
        return;
    }
    if (gone[0] != '\0') {
        xSemaphoreTake(s->lock, portMAX_DELAY);
        for (int i = 0; i < BITBANG_STREAM_MAX_SUBS; i++) {
            if (s->subs[i].dc == dc) {
                memset(&s->subs[i], 0, sizeof(s->subs[i]));
                break;
            }
        }
        xSemaphoreGive(s->lock);
    }

    if (gone[0] != '\0') {
        ESP_LOGW(TAG, "%s: subscriber %s delivered nothing for %d ms; dropping it",
                 s->name, gone, (int) (stalled / 1000));
        /* Releases this peer's slot on every other stream too, and then the
           session. One call, where the camera used to make three. */
        bitbang_stream_on_peer_gone(gone);
        app_webrtc_close_peer(gone);
    }
}

/* -- pacing ------------------------------------------------------------ */

/* A frame is worth something only whole, and the transport gives up on a
 * chunk it has no room for after 250 ms (SCTP_SEND_BUFFER_MAX_WAIT_UNORDERED_MS).
 * Started into a buffer that can't take it, a frame lost a chunk partway, the
 * chunks already queued went out for nothing, and the next frame met a buffer
 * full of them. With frames bigger than the buffer, in slow start on a 150 ms
 * path, no frame got through at all (2026-10-11).
 *
 * So a frame starts only when there is room to finish it, and once started it
 * waits for room rather than giving up: skipping a frame before its first
 * chunk costs nothing, and the camera replaces frames all the time anyway.
 * The way bufferedAmount gates a browser's sends. */

/* Once a frame has started, how long a chunk waits for room before the
 * transport's own, shorter, wait has the last word. Long enough for a chunk
 * to drain after a timeout has collapsed cwnd to one MTU at ~200 ms srtt. */
#define BITBANG_STREAM_ROOM_WAIT_MS 1000
#define BITBANG_STREAM_ROOM_POLL_MS 5

typedef enum { ROOM_YES, ROOM_NO, ROOM_GONE } room_t;

/* Whether a frame of `need` bytes, headers included, can start. One bigger
 * than the whole buffer never fits; it starts once the buffer is mostly
 * drained, and the waits inside it carry the rest. A link that can't be read
 * is not a reason to hold frames back. */
static room_t room_for_frame(const bb_sub_t *sub, size_t need)
{
    app_webrtc_link_t l;
    WEBRTC_STATUS st = app_webrtc_get_link(sub->peer, sub->dc, &l);
    if (st == WEBRTC_STATUS_INVALID_ARG) {
        return ROOM_GONE;
    }
    if (st != WEBRTC_STATUS_SUCCESS || l.sndbuf == 0) {
        return ROOM_YES;
    }
    if (l.buffered + need <= l.sndbuf) {
        return ROOM_YES;
    }
    if (need > l.sndbuf && l.buffered <= l.sndbuf / 4) {
        return ROOM_YES;
    }
    return ROOM_NO;
}

/* Partway through a frame: wait until the buffer has room for the next chunk,
 * or BITBANG_STREAM_ROOM_WAIT_MS. */
static void wait_for_room(const bb_sub_t *sub, size_t need)
{
    const int64_t until = esp_timer_get_time() + (int64_t) BITBANG_STREAM_ROOM_WAIT_MS * 1000;
    for (;;) {
        app_webrtc_link_t l;
        if (app_webrtc_get_link(sub->peer, sub->dc, &l) != WEBRTC_STATUS_SUCCESS ||
            l.buffered + need <= l.sndbuf || esp_timer_get_time() >= until) {
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(BITBANG_STREAM_ROOM_POLL_MS));
    }
}

/* -- sending ----------------------------------------------------------- */

/* Chunk one message and fan it out to the subscribers handed in.
 *
 * Split from bitbang_stream_send so the preamble can go to a single subscriber by
 * the same path -- same header, same chunking, same failure handling. The
 * caller owns the snapshot; this may blank entries in it as they fail.
 *
 * Must run on the producer's task and nowhere else: it writes s->stage and
 * consumes a frame id, and the sends inside it can block for the transport's
 * timeout.
 *
 * `pace` holds a frame back from a subscriber with no room to finish it and
 * waits for room partway through one (see *pacing*). Off for the preamble,
 * which is tens of bytes and owed exactly once. */
static int fan_out(bitbang_stream_t *s, bb_sub_t *sending, int n,
                   const void *bytes, size_t len, uint32_t pts_ms, uint16_t flags,
                   bool pace)
{
    const uint8_t *src = (const uint8_t *) bytes;
    size_t count = (len + s->desc.chunk_payload - 1) / s->desc.chunk_payload;
    if (count == 0) {
        count = 1;          /* an empty frame still gets one chunk */
    }
    int delivered = 0;

    if (pace) {
        for (int v = 0; v < n; v++) {
            room_t r = room_for_frame(&sending[v], len + count * BITBANG_STREAM_HEADER);
            if (r == ROOM_YES) {
                continue;
            }
            if (r == ROOM_GONE) {
                release_by_dc(s, sending[v].dc);
            } else {
                s->stats.frames_skipped++;
                missed_frame(s, sending[v].dc);
            }
            sending[v].dc = NULL;
        }
    }

    for (size_t i = 0; i < count; i++) {
        size_t off = i * s->desc.chunk_payload;
        size_t part = len - off;
        if (part > s->desc.chunk_payload) {
            part = s->desc.chunk_payload;
        }

        put_le32(s->stage + 0, s->frame_id);
        put_le16(s->stage + 4, (uint16_t) i);
        put_le16(s->stage + 6, (uint16_t) count);
        put_le16(s->stage + 8, flags);
        put_le16(s->stage + 10, 0);
        put_le32(s->stage + 12, pts_ms);
        memcpy(s->stage + BITBANG_STREAM_HEADER, src + off, part);

        /* One staged chunk, sent to each subscriber. Building it once and
           sending it repeatedly is the only reason the copy is worth doing. */
        for (int v = 0; v < n; v++) {
            if (sending[v].dc == NULL) {
                continue;               /* dropped earlier in this frame */
            }
            /* The first chunk had room, checked above; the rest wait for it
               rather than let the transport give up on the frame halfway. */
            if (pace && i > 0) {
                wait_for_room(&sending[v], BITBANG_STREAM_HEADER + part);
            }
            /* The transport call by itself, apart from the staging above it
               and the lock in the caller. When a send is slow, this is what
               says whether the time is actually down there. */
            int64_t send_t0 = esp_timer_get_time();
            WEBRTC_STATUS st = app_webrtc_send_data_channel_message(
                sending[v].peer, sending[v].dc, true, s->stage,
                BITBANG_STREAM_HEADER + part);
            {
                uint32_t us = (uint32_t) (esp_timer_get_time() - send_t0);
                s->stats.transport_us += us;
                s->stats.sends++;
                if (us > s->stats.transport_worst_us) {
                    s->stats.transport_worst_us = us;
                }
            }
            if (st == WEBRTC_STATUS_SUCCESS) {
                s->stats.chunks_sent++;
                if (i + 1 == count) {
                    delivered++;
                    took_frame(s, sending[v].dc);
                }
                continue;
            }

            /* A failure belongs to one subscriber, not to the frame. The
               others still get the rest of it. */
            s->stats.chunks_dropped += count - i;
            if (st == WEBRTC_STATUS_INVALID_ARG || st == WEBRTC_STATUS_NULL_ARG) {
                /* The peer no longer resolves to a session -- the browser
                   navigated away, refreshed, or closed the tab. Every later
                   frame would fail the same way. */
                release_by_dc(s, sending[v].dc);
            } else {
                if (s->failures++ == 0) {
                    ESP_LOGE(TAG, "%s: send failed: 0x%08x (silencing until it recovers)",
                             s->name, (unsigned) st);
                }
                missed_frame(s, sending[v].dc);
            }
            sending[v].dc = NULL;       /* skip for the rest of this frame */
        }
    }

    if (delivered > 0) {
        s->stats.frames_sent++;
        s->stats.bytes_sent += len;
        s->failures = 0;
    }
    /* Here rather than in the caller, because a preamble is its own message
       and must not share a frame id with the frame behind it -- the receiver
       reassembles by frame id and would splice the two together. */
    s->frame_id++;
    return delivered;
}

int bitbang_stream_send(bitbang_stream_t *s, const void *bytes, size_t len,
                        uint32_t pts_ms, uint16_t flags)
{
    if (s == NULL || (bytes == NULL && len > 0)) {
        return -ESP_ERR_INVALID_ARG;
    }

    /* Snapshot, so the send loop is not holding the lock across calls that
       can block for seconds on a slow link.
     *
     * Subscribers owed the preamble are collected in the same pass and the
     * debt is cleared here, under the lock, rather than after sending: a
     * send that fails has still consumed the attempt, and replaying the
     * preamble forever to a subscriber that cannot take it would be worse
     * than a viewer that has to reconnect. */
    bb_sub_t sending[BITBANG_STREAM_MAX_SUBS];
    bb_sub_t owed[BITBANG_STREAM_MAX_SUBS];
    int n = 0, nowed = 0;
    uint8_t *preamble = NULL;
    size_t preamble_len = 0;

    /* Timed because a producer that only sees the whole call cannot tell
       waiting here from waiting in the transport, and the two want opposite
       fixes. Every other holder of this lock is short, so a large number
       means contention rather than work. */
    int64_t lock_t0 = esp_timer_get_time();
    xSemaphoreTake(s->lock, portMAX_DELAY);
    s->stats.lock_us += (uint32_t) (esp_timer_get_time() - lock_t0);
    for (int i = 0; i < BITBANG_STREAM_MAX_SUBS; i++) {
        if (s->subs[i].dc == NULL || !s->subs[i].subscribed) {
            continue;
        }
        sending[n++] = s->subs[i];
        if (s->subs[i].needs_preamble && s->preamble != NULL) {
            owed[nowed++] = s->subs[i];
        }
        s->subs[i].needs_preamble = false;
    }
    preamble = s->preamble;
    preamble_len = s->preamble_len;
    xSemaphoreGive(s->lock);
    if (n == 0) {
        return 0;
    }

    /* Ahead of the frame, and to that subscriber alone -- everyone else
       already has it. Its own message, marked as configuration, so a receiver
       feeds it to the decoder rather than trying to draw it. */
    for (int i = 0; i < nowed; i++) {
        fan_out(s, &owed[i], 1, preamble, preamble_len, pts_ms,
                BITBANG_STREAM_FLAG_CONFIG, false);
    }

    return fan_out(s, sending, n, bytes, len, pts_ms, flags, true);
}

int bitbang_stream_set_preamble(bitbang_stream_t *s, const void *bytes, size_t len)
{
    if (s == NULL) {
        return -1;
    }
    uint8_t *copy = NULL;
    if (bytes != NULL && len > 0) {
        if (len > s->desc.chunk_payload * 4) {
            /* Parameter sets are tens of bytes. Anything this large is a
               caller error, and it would be replayed to every arrival. */
            ESP_LOGE(TAG, "%s: %u byte preamble refused", s->name,
                     (unsigned) len);
            return -1;
        }
        copy = heap_caps_malloc(len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (copy == NULL) {
            return -1;
        }
        memcpy(copy, bytes, len);
    }

    xSemaphoreTake(s->lock, portMAX_DELAY);
    uint8_t *old = s->preamble;
    s->preamble = copy;
    s->preamble_len = copy ? len : 0;
    /* Everyone currently subscribed has the old one, or none. Owe them the
       new one, so a parameter-set change reaches viewers already watching. */
    for (int i = 0; i < BITBANG_STREAM_MAX_SUBS; i++) {
        if (s->subs[i].dc != NULL) {
            s->subs[i].needs_preamble = (copy != NULL);
        }
    }
    xSemaphoreGive(s->lock);

    free(old);
    ESP_LOGI(TAG, "%s: preamble %u bytes", s->name, (unsigned) len);
    return 0;
}

void bitbang_stream_take_stats(bitbang_stream_t *s, bitbang_stream_stats_t *out)
{
    if (s == NULL || out == NULL) {
        return;
    }
    *out = s->stats;
    memset(&s->stats, 0, sizeof(s->stats));
}
