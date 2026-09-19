/*
 * Capture the microphone, u-law it, and send it as cam/audio.
 *
 * The statistics half began as step 0 of bringing audio up -- prove the
 * microphone works, alone, before anything depends on it -- and stays because
 * it is what distinguishes a dead microphone from a transport problem when the
 * symptom at the far end is silence either way.
 *
 * What the numbers are for:
 *
 *   peak/rms   Speak at the board and watch them move. A microphone that is
 *              wired but not clocked reads a flat zero; one that is clocked
 *              wrong reads full-scale noise.
 *   min/max    The two classic wrong answers. A stuck DC offset shows as a
 *              min and max that are both far from zero and barely apart. A
 *              sample landing in the wrong half of its word shows as values
 *              that are all multiples of 256, or all tiny.
 *   mean       DC offset directly, rather than inferred from min and max.
 *
 * One block of raw samples is dumped in hex once, because the
 * wrong-half-of-the-word case is obvious there and easy to miss in a summary:
 * 0x1200 0x3400 reads very differently from 0x0012 0x0034.
 */

#include "audio_stream.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "app_webrtc.h"
#include "bitbang_httpd.h"
#include "board_config.h"

#if defined(CONFIG_BITBANG_AUDIO_STREAM) && defined(MIC_I2S_DIN_GPIO)
#define AUDIO_STREAM_SUPPORTED 1
#include "driver/i2s_std.h"
#endif

static const char *TAG = "audio";

#if AUDIO_STREAM_SUPPORTED

/* 16 kHz out, because echo cancellation needs it and two-way audio is the
 * obvious next thing to want -- not because listening does. Picking 8 kHz now
 * means picking again later. See av-streaming-api.md. */
#define SAMPLE_RATE 16000

/* Captured at 48 kHz and decimated, because the microphone will not run at
 * 16 kHz.
 *
 * Clocked at 16 kHz it holds each sample for two frames: the stream arrives at
 * the right rate carrying half the content, which showed up as 60% of samples
 * equalling the one before. Espressif's own board package for this board runs
 * this part at 48 kHz (esp-bsp, bsp_audio.c), which is the clue that 16 kHz is
 * outside what it supports rather than merely unusual.
 *
 * 48 kHz divides by exactly 3, so no resampling arithmetic is needed. */
#define CAPTURE_RATE   48000
#define DECIMATE       (CAPTURE_RATE / SAMPLE_RATE)

/* 20 ms a read, which is what every codec under consideration wants, and what
 * keeps the I2S ring shallow. The network frame is a multiple of it. */
#define READ_MS      20
#define READ_SAMPLES (SAMPLE_RATE / (1000 / READ_MS))

/* How much audio goes in one message, which is a transport decision rather
 * than a codec one.
 *
 * The transport's cost is per packet, not per byte: every send takes the SCTP
 * association lock, and with video running the sender spends 0.7 to 0.9
 * seconds of every second waiting for it. 20 ms frames ask for 50 of those a
 * second to move 16 KB/s, and lose 30 to 60% of them. Sending the same bytes
 * in thirds asks for 17.
 *
 * 20 ms is in av-streaming-api.md because Opus and ADPCM want 10 or 20 ms
 * frames. u-law has no frame structure at all -- it is sample by sample -- so
 * until one of those arrives the size is free to choose, and choosing it for
 * the transport is the honest use of that freedom.
 *
 * 60 ms is 960 bytes of payload, 976 with the header: still inside one 1172
 * byte SCTP fragment, so one message is still one packet. Above about 72 ms
 * it becomes two and the benefit halves.
 *
 * The cost is latency and loss granularity. A dropped frame now takes 60 ms of
 * audio with it rather than 20, which a renderer conceals less well. Worth
 * measuring both ways rather than assuming. */
#define FRAME_MS      60
#define READS_PER_FRAME (FRAME_MS / READ_MS)
#define FRAME_SAMPLES (READ_SAMPLES * READS_PER_FRAME)

/* Captured as stereo and halved here, rather than asked for as mono.
 *
 * I2S_SLOT_MODE_MONO makes the driver set rx_mono and rx_mono_fst_vld
 * (i2s_hal.c:185) on top of the channel mask, and the two together produced a
 * stream at the right rate carrying every sample twice -- 60% of samples
 * equal to the one before, so 16 kHz of stream holding 8 kHz of content.
 *
 * Stereo is the configuration there is direct evidence for: with both slots
 * captured the microphone lands on the even samples and the odd ones read a
 * true zero, which is what the first bring-up run showed before any of this
 * was tuned. Keeping the even ones is a subscript rather than a register
 * whose behavior has to be inferred.
 *
 * It costs twice the DMA bandwidth for samples that are discarded, which at
 * these rates is not worth a cleverer answer.
 *
 * Both slots and three input frames per output sample, so one 20 ms frame is
 * 960 stereo pairs in and 320 mono samples out. */
#define CAPTURE_SAMPLES (READ_SAMPLES * DECIMATE * 2)

/* Same 16 byte header as video, same field order. One format and one parser
 * across both components is the point; see VIDEO_CHUNK_HEADER in
 * camera_server.c for the layout and why it is on every chunk. */
#define AUDIO_CHUNK_HEADER  16
#define AUDIO_FLAG_KEYFRAME 0x0001

/* The capture task never touches the transport, so it needs only enough
 * for logging. The send task descends through SCTP, DTLS and mbedtls and
 * takes what the video sender takes. */
#define CAPTURE_TASK_STACK (6 * 1024)
#define SEND_TASK_STACK    (24 * 1024)

#define MAX_LISTENERS CONFIG_KVS_MAX_CONCURRENT_STREAMS

typedef struct {
    void *dc;
    char peer[64];
    bool subscribed;
} listener_t;

/* One encoded frame, ready to send. Passed by value through the queue: at
 * FRAME_MS of u-law it is under a kilobyte, and copying it twice costs less
 * than the bookkeeping that owning a pointer across two tasks would. */
typedef struct {
    uint16_t len;
    uint8_t  buf[AUDIO_CHUNK_HEADER + FRAME_SAMPLES];
} audio_frame_t;

/* Queue depth as a duration, so changing FRAME_MS does not silently change
 * how much audio is buffered or how much memory the queue costs.
 *
 * 240 ms is deep enough to ride out a send that blocks for the 250 ms
 * timeout without losing the capture, and shallow enough that what comes out
 * the far side is still live rather than a recording. No depth saves a sender
 * that is slower than real time on average; this absorbs bursts, which is
 * what the contention actually produces. */
#define AUDIO_QUEUE_MS    240
#define AUDIO_QUEUE_DEPTH (AUDIO_QUEUE_MS / FRAME_MS)

static i2s_chan_handle_t s_rx;
static listener_t s_listeners[MAX_LISTENERS];
static SemaphoreHandle_t s_lock;
static QueueHandle_t s_frames;

/* Written by the send task, read by the capture task for its once-a-second
 * line. Plain counters: they are only ever reported, so a torn read costs a
 * wrong number in a log and nothing else. */
static volatile uint32_t s_sent, s_failed, s_queue_dropped;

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

/* -- u-law ------------------------------------------------------------ */

/* G.711 mu-law. Eight bits spent logarithmically, so the signal-to-noise
 * ratio stays roughly constant across the range instead of collapsing quietly
 * the way 8-bit linear does. No library on either side: this, and ten lines in
 * the page to undo it.
 *
 * The exponent is computed rather than looked up. Every reference version of
 * this carries a 256 byte table, and the table is only an expression of where
 * the top set bit of the biased magnitude sits -- which is one instruction on
 * this part. Transcribing it is also how this went wrong the first time: a
 * table off by one row still encodes, still sounds like speech, and is wrong
 * by a factor of two in places.
 *
 * The biased magnitude is in [0x84, 0x7FFF], so the exponent lands in 0..7 on
 * its own and needs no clamping. Checked against a reference implementation
 * over all 65536 inputs. */
static uint8_t linear_to_ulaw(int16_t pcm)
{
    const int32_t BIAS = 0x84;
    const int32_t CLIP = 32635;

    /* int32 throughout: negating INT16_MIN does not fit in an int16. */
    int32_t v = pcm;
    int32_t sign = (v < 0) ? 0x80 : 0x00;
    if (v < 0) {
        v = -v;
    }
    if (v > CLIP) {
        v = CLIP;
    }
    v += BIAS;

    int exponent = 31 - __builtin_clz((uint32_t) v) - 7;
    int mantissa = (v >> (exponent + 3)) & 0x0F;
    return (uint8_t) ~(sign | (exponent << 4) | mantissa);
}

/* -- listeners -------------------------------------------------------- */

/* Deliberately its own list rather than a share of the video one.
 *
 * This component exists first to answer whether audio costs video anything,
 * and reworking the path being measured is how a measurement acquires a
 * confound. When audio is more than a measurement the two should be one
 * mechanism; today keeping the video sender byte-identical is worth more. */
void audio_stream_channel_open(void *dc, const char *label, const char *peer_id)
{
    if (label == NULL || strcmp(label, CAMERA_AUDIO_CHANNEL) != 0) {
        return;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    int slot = -1, idle = -1;
    for (int i = 0; i < MAX_LISTENERS; i++) {
        if (s_listeners[i].dc == dc) {
            slot = i;                       /* re-opened on the same handle */
            break;
        }
        if (s_listeners[i].dc == NULL && slot < 0) {
            slot = i;
        }
        if (!s_listeners[i].subscribed && idle < 0) {
            idle = i;
        }
    }
    /* A slot is the sender's resource, so one held by a page that never asked
     * for audio has no claim on it when somebody else needs it. The same
     * reasoning as the video path, and the same failure without it: slots
     * filled with handles nobody reclaimed and every later page refused. */
    if (slot < 0 && idle >= 0) {
        ESP_LOGW(TAG, "reclaiming listener %d, which never subscribed", idle);
        slot = idle;
    }
    if (slot >= 0) {
        s_listeners[slot].dc = dc;
        strlcpy(s_listeners[slot].peer, peer_id ? peer_id : "",
                sizeof(s_listeners[slot].peer));
        /* Not subscribed by the channel existing. The device declares its
         * components on every session, so a page that merely connected has
         * this channel too and should not be sent to. */
        s_listeners[slot].subscribed = false;
    }
    xSemaphoreGive(s_lock);

    if (slot >= 0) {
        ESP_LOGI(TAG, "listener %d has an audio channel", slot);
    } else {
        ESP_LOGW(TAG, "no free audio listener slot");
    }
}

/* Give a slot back. Matched by handle rather than by peer, because the handle
 * is what the sender has when a send fails. */
static void drop_listener(void *dc)
{
    int slot = -1;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < MAX_LISTENERS; i++) {
        if (s_listeners[i].dc == dc) {
            s_listeners[i].dc = NULL;
            s_listeners[i].peer[0] = '\0';
            s_listeners[i].subscribed = false;
            slot = i;
            break;
        }
    }
    xSemaphoreGive(s_lock);
    if (slot >= 0) {
        ESP_LOGI(TAG, "listener %d went away", slot);
    }
}

/* Matched by peer rather than by handle: the caller learned the peer was gone
 * from a failed video send and has no audio handle to offer. */
void audio_stream_peer_gone(const char *peer_id)
{
    if (peer_id == NULL || peer_id[0] == '\0') {
        return;
    }

    int slot = -1;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < MAX_LISTENERS; i++) {
        if (s_listeners[i].dc != NULL &&
            strcmp(s_listeners[i].peer, peer_id) == 0) {
            s_listeners[i].dc = NULL;
            s_listeners[i].peer[0] = '\0';
            s_listeners[i].subscribed = false;
            slot = i;
            break;
        }
    }
    xSemaphoreGive(s_lock);

    if (slot >= 0) {
        ESP_LOGI(TAG, "listener %d released, peer gone", slot);
    }
}

bool audio_stream_on_control(const char *peer_id, const char *name, bool on)
{
    if (name == NULL || strcmp(name, CAMERA_AUDIO_CHANNEL) != 0) {
        return false;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    int slot = -1;
    for (int i = 0; i < MAX_LISTENERS; i++) {
        if (s_listeners[i].dc != NULL &&
            strcmp(s_listeners[i].peer, peer_id ? peer_id : "") == 0) {
            s_listeners[i].subscribed = on;
            slot = i;
            break;
        }
    }
    xSemaphoreGive(s_lock);

    if (slot >= 0) {
        ESP_LOGI(TAG, "listener %d %s", slot, on ? "subscribed" : "left");
    } else {
        ESP_LOGW(TAG, "audio request from a peer with no audio channel yet");
    }
    return true;
}

/* -- capture and send -------------------------------------------------- */

static bool dump_samples(const int16_t *s, size_t n)
{
    char line[8 * 7 + 1];
    size_t used = 0;
    bool any = false;

    if (n > 8) {
        n = 8;
    }
    for (size_t i = 0; i < n; i++) {
        if (s[i] != 0) {
            any = true;
            break;
        }
    }
    if (!any) {
        /* The opening frame arrives before the DMA has filled and reads as a
         * row of zeros, which says nothing about how samples sit in a word --
         * the question this dump exists for. */
        return false;
    }

    for (size_t i = 0; i < n && used + 7 < sizeof(line); i++) {
        used += snprintf(line + used, sizeof(line) - used, "0x%04x ",
                         (unsigned) (uint16_t) s[i]);
    }
    /* Arbitrary values are the healthy answer. All multiples of 256 means the
     * samples are in the wrong half of their word. */
    ESP_LOGW(TAG, "first samples: %s", line);
    return true;
}

static void audio_capture_task(void *arg)
{
    (void) arg;

    int16_t *raw = malloc(CAPTURE_SAMPLES * sizeof(int16_t));
    int16_t *pcm = malloc(READ_SAMPLES * sizeof(int16_t));
    if (raw == NULL || pcm == NULL) {
        ESP_LOGE(TAG, "no memory for a capture frame");
        free(raw);
        free(pcm);
        vTaskDelete(NULL);
        return;
    }

    bool dumped = false;
    uint32_t frame_id = 0, frame_pts = 0;
    /* The frame being filled, across as many reads as it takes. */
    audio_frame_t frame;
    size_t fill = 0;
    int64_t sumsq = 0, sum = 0;
    int32_t peak = 0, lo = INT16_MAX, hi = INT16_MIN;
    uint32_t n = 0, zeros = 0, dups = 0;
    int64_t win_t0 = esp_timer_get_time();
    int64_t slot_sum[2] = { 0, 0 }, slot_sq[2] = { 0, 0 };
    uint32_t slot_n = 0;

    for (;;) {
        size_t got = 0;
        esp_err_t err = i2s_channel_read(s_rx, raw,
                                         CAPTURE_SAMPLES * sizeof(int16_t),
                                         &got, pdMS_TO_TICKS(1000));
        if (err != ESP_OK) {
            /* Timing out means the peripheral is enabled but no clock is
             * reaching the microphone: a wiring answer, not a signal one. */
            ESP_LOGE(TAG, "read failed: %s", esp_err_to_name(err));
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }

        /* Dumped before the slots are separated, because how the two
         * interleave is exactly what the dump is for. */
        size_t frames = (got / sizeof(int16_t)) / 2;
        if (!dumped && frames > 0) {
            dumped = dump_samples(raw, frames * 2);
        }

        /* Keep the microphone's slot, and average each run of DECIMATE input
         * frames into one output sample.
         *
         * Which slot the microphone drives is a property of the board's L/R
         * strap rather than something to assume, so the quiet one is measured
         * and a mismatch is said out loud instead of producing silence nobody
         * can explain.
         *
         * Averaging rather than picking every third sample: a boxcar of three
         * is a crude low-pass, but taking one and discarding two folds
         * everything above 8 kHz back into the band. Cheap, and much better
         * than nothing. */
        size_t count = frames / DECIMATE;
        for (size_t i = 0; i < count; i++) {
            int32_t acc = 0;
            for (size_t k = 0; k < DECIMATE; k++) {
                int32_t a = raw[2 * (i * DECIMATE + k)];
                int32_t b = raw[2 * (i * DECIMATE + k) + 1];
                /* Both slots are tracked so the window can tell which one is
                 * carrying signal. Variance, not energy: the unused slot on
                 * this board sits at 0x8000, and a stuck rail has enormous
                 * energy and no variance at all. Comparing energy said the
                 * dead slot was the loud one. */
                slot_sum[0] += a;  slot_sq[0] += (int64_t) a * a;
                slot_sum[1] += b;  slot_sq[1] += (int64_t) b * b;
                acc += a;
            }
            pcm[i] = (int16_t) (acc / DECIMATE);
        }
        slot_n += count * DECIMATE;

        for (size_t i = 0; i < count; i++) {
            int32_t v = pcm[i];
            sum += v;
            sumsq += (int64_t) v * v;
            if (v == 0) zeros++;
            /* Every sample equalling the one before it is what a stream
             * carrying each sample twice looks like: the rate measures
             * correct and half the bandwidth is gone. Quiet audio repeats
             * sometimes, so this is a proportion rather than a flag. */
            if (i > 0 && v == pcm[i - 1]) dups++;
            if (v < lo) lo = v;
            if (v > hi) hi = v;
            if (v < 0) v = -v;
            if (v > peak) peak = v;
        }
        n += count;

        /* Encode and hand off. Nothing below this line may block on the
         * transport: a send that waits 250 ms is 12 frames of audio the I2S
         * ring has already overwritten, and they are gone before anything can
         * notice. Doing both jobs in one task cost more than half the audio
         * -- capture fell from 16000 Hz to between 7200 and 9500 the moment
         * sending began. */
        for (size_t i = 0; i < count && fill < FRAME_SAMPLES; i++) {
            /* Encoded as it is captured, so the send task is handed bytes
             * that are ready to go and holds the association lock for no
             * longer than the write itself. */
            frame.buf[AUDIO_CHUNK_HEADER + fill] = linear_to_ulaw(pcm[i]);
            if (fill == 0) {
                /* Capture time of the frame's first sample, in the same
                 * monotonic-since-boot milliseconds the camera stamps with.
                 * Taken here rather than at the send, so a frame that waits
                 * in the queue still says when it was heard. Sharing a
                 * timebase is what makes synchronizing the two possible
                 * later; nothing uses it yet. */
                frame_pts = (uint32_t) (esp_timer_get_time() / 1000);
            }
            fill++;
        }

        /* Hand off only when the frame is full. Nothing below this line may
         * block on the transport: a send that waits 250 ms is audio the I2S
         * ring has already overwritten, gone before anything can notice.
         * Doing both jobs in one task cost more than half the audio --
         * capture fell from 16000 Hz to between 7200 and 9500 the moment
         * sending began. */
        if (fill >= FRAME_SAMPLES) {
            put_le32(frame.buf + 0, frame_id);
            put_le16(frame.buf + 4, 0);      /* chunk index */
            put_le16(frame.buf + 6, 1);      /* chunk count: one fragment */
            /* Every u-law frame decodes on its own. */
            put_le16(frame.buf + 8, AUDIO_FLAG_KEYFRAME);
            put_le16(frame.buf + 10, 0);
            put_le32(frame.buf + 12, frame_pts);
            frame.len = (uint16_t) (AUDIO_CHUNK_HEADER + fill);
            fill = 0;
            frame_id++;

            /* Never waits. When the sender is behind, the oldest frame goes
             * rather than the newest: dropping what is already stale keeps
             * the delay bounded, where dropping the newest would let it grow
             * until the queue is a buffer of old audio nobody wants. */
            if (xQueueSend(s_frames, &frame, 0) != pdTRUE) {
                audio_frame_t stale;
                if (xQueueReceive(s_frames, &stale, 0) == pdTRUE) {
                    s_queue_dropped++;
                }
                if (xQueueSend(s_frames, &frame, 0) != pdTRUE) {
                    s_queue_dropped++;
                }
            }
        }

        if (n < SAMPLE_RATE) {
            continue;
        }

        double rms = sqrt((double) sumsq / (double) n);
        /* Referenced to full-scale amplitude, so a full-scale sine reads about
         * -3 rather than 0. The absolute number does not matter here; what is
         * being watched is whether it moves when you speak. Floored so silence
         * prints a bound instead of -inf. */
        double dbfs = rms > 0.0 ? 20.0 * log10(rms / 32768.0) : -120.0;

        int64_t now = esp_timer_get_time();
        /* Measured, not assumed. A wrong slot mask or clock divider delivers
         * samples at the wrong rate, and every other statistic here still
         * looks plausible while it happens -- the only tell is that a second
         * of audio did not take a second to capture. Audio that arrives at
         * twice its rate plays at double speed, which is a thing to find here
         * rather than in a renderer. */
        double hz = (double) n / ((double) (now - win_t0) / 1000000.0);

        /* The headroom is reported rather than assumed. A 4 KB stack here
         * overflowed into the I2S descriptors without faulting, and the only
         * symptom was reads timing out -- so the number that would have named
         * it immediately is worth printing. */
        ESP_LOGW(TAG, "%u samples at %.0f Hz: peak %d, rms %.0f (%.1f dBFS), "
                      "min %d, max %d, mean %.1f, %u%% repeats | %u sent, %u failed, "
                      "%u queue-dropped, stack %u of %u free",
                 (unsigned) n, hz, (int) peak, rms, dbfs,
                 (int) lo, (int) hi, (double) sum / (double) n,
                 (unsigned) (100 * dups / n),
                 (unsigned) s_sent, (unsigned) s_failed,
                 (unsigned) s_queue_dropped,
                 (unsigned) uxTaskGetStackHighWaterMark(NULL), CAPTURE_TASK_STACK);

        /* Half the samples being exactly zero is the signature of reading two
         * slots when the microphone drives one. Named rather than left to be
         * spotted in a hex dump, because everything else still looks fine. */
        if (zeros > n / 3) {
            ESP_LOGE(TAG, "%u%% of samples are exactly zero -- reading a slot "
                          "nothing drives?", (unsigned) (100 * zeros / n));
        }

        /* Both slots, reported rather than judged.
         *
         * Which one the microphone drives is the board's L/R strap, and two
         * attempts at deciding automatically were both wrong on this board:
         * the unused slot alternates between 0x8000 and 0x0000, so it beats
         * quiet speech on energy and on variance alike. A rule that has to
         * recognize garbage is a rule that will meet garbage it does not
         * recognize.
         *
         * So print both, once, and let the reader see it. On this board the
         * kept slot reads tens and the other reads tens of thousands, and
         * which is the microphone is obvious to a person and evidently not to
         * a threshold. */
        if (slot_n > 0) {
            static bool said;
            if (!said) {
                said = true;
                ESP_LOGW(TAG, "slot rms: kept %.0f, other %.0f",
                         sqrt((double) slot_sq[0] / slot_n),
                         sqrt((double) slot_sq[1] / slot_n));
            }
            slot_sum[0] = slot_sum[1] = slot_sq[0] = slot_sq[1] = 0;
            slot_n = 0;
        }

        sumsq = sum = 0;
        peak = 0;
        lo = INT16_MAX;
        hi = INT16_MIN;
        n = zeros = dups = 0;
        s_sent = s_failed = s_queue_dropped = 0;
        win_t0 = now;
    }
}

/* The other half of the pair: take a finished frame and send it.
 *
 * Blocks for as long as the transport makes it, which is the point -- what it
 * waits on is now behind the microphone rather than in front of it. */
static void audio_send_task(void *arg)
{
    (void) arg;
    audio_frame_t f;

    for (;;) {
        if (xQueueReceive(s_frames, &f, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        /* Stand down while a firmware image is being written, for the reason
         * the camera does: the upload and this share one association, and
         * programming flash stops every task running from flash. Frames are
         * dropped rather than held, since by the time the write finishes they
         * are long stale. */
        if (bitbang_httpd_ota_active()) {
            continue;
        }

        listener_t sending[MAX_LISTENERS];
        int nsending = 0;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        for (int i = 0; i < MAX_LISTENERS; i++) {
            if (s_listeners[i].dc != NULL && s_listeners[i].subscribed) {
                sending[nsending++] = s_listeners[i];
            }
        }
        xSemaphoreGive(s_lock);

        for (int v = 0; v < nsending; v++) {
            WEBRTC_STATUS st = app_webrtc_send_data_channel_message(
                sending[v].peer, sending[v].dc, true, f.buf, f.len);
            if (st == WEBRTC_STATUS_SUCCESS) {
                s_sent++;
                continue;
            }
            s_failed++;

            /* The peer no longer resolves to a session: the browser
             * refreshed, navigated away, or closed the tab. Every later frame
             * fails the same way, so the slot is gone unless it is taken
             * back here.
             *
             * Without this a refresh leaks a slot. Three of them filled the
             * list with dead handles, the sender spent its life failing
             * against them at seventeen frames a second, and every new page
             * was refused with "no free audio listener slot" until the device
             * was power cycled. The video path has reclaimed slots from the
             * start -- see viewer_drop -- and this list was given its own
             * copy of the bookkeeping without its own copy of that. */
            if (st == WEBRTC_STATUS_INVALID_ARG || st == WEBRTC_STATUS_NULL_ARG) {
                drop_listener(sending[v].dc);
            }
        }
    }
}

esp_err_t audio_stream_declare_channel(void)
{
    static app_webrtc_data_channel_init_t init;
    /* The same delivery policy as video, for the same reason: a late frame is
     * worth less than the one behind it, and holding the transport for a
     * retransmission costs every frame after it. A gap in audio is more
     * audible than a dropped video frame is visible, which argues for
     * dropping reluctantly -- not for making the channel reliable. */
    init.ordered = false;
    init.max_packet_lifetime_ms = 0;
    init.max_retransmits = 0;
    init.protocol = CAMERA_AUDIO_PROTOCOL;
    return (app_webrtc_declare_data_channel(CAMERA_AUDIO_CHANNEL, &init)
            == WEBRTC_STATUS_SUCCESS) ? ESP_OK : ESP_FAIL;
}

esp_err_t audio_stream_start(void)
{
    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }

    i2s_chan_config_t chan = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);

    esp_err_t err = i2s_new_channel(&chan, NULL, &s_rx);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_new_channel: %s", esp_err_to_name(err));
        return err;
    }

    i2s_std_config_t cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(CAPTURE_RATE),
        /* Stereo on purpose; see CAPTURE_SAMPLES. Both slots are captured and
         * the dead one is dropped in software, because asking the driver for
         * mono turns on a duplicating register as well as the slot mask. */
        .slot_cfg = I2S_STD_PHILIP_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                       I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = MIC_I2S_BCLK_GPIO,
            .ws   = MIC_I2S_WS_GPIO,
            .dout = I2S_GPIO_UNUSED,
            .din  = MIC_I2S_DIN_GPIO,
            .invert_flags = { .mclk_inv = false, .bclk_inv = false, .ws_inv = false },
        },
    };

    err = i2s_channel_init_std_mode(s_rx, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_channel_init_std_mode: %s", esp_err_to_name(err));
        return err;
    }
    err = i2s_channel_enable(s_rx);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_channel_enable: %s", esp_err_to_name(err));
        return err;
    }

    ESP_LOGW(TAG, "microphone on bclk %d, ws %d, din %d: %d Hz stereo in, "
                  "%d Hz mono out, u-law",
             MIC_I2S_BCLK_GPIO, MIC_I2S_WS_GPIO, MIC_I2S_DIN_GPIO,
             CAPTURE_RATE, SAMPLE_RATE);

    s_frames = xQueueCreate(AUDIO_QUEUE_DEPTH, sizeof(audio_frame_t));
    if (s_frames == NULL) {
        ESP_LOGE(TAG, "no memory for the frame queue");
        return ESP_ERR_NO_MEM;
    }

    /* Both stacks in PSRAM: internal RAM is the scarce pool on this part. A
     * task whose stack is external must not run while the flash cache is
     * disabled, and neither of these writes flash after startup.
     *
     * The send task takes what the video sender takes, because it descends
     * the same way through SCTP, DTLS and mbedtls. 4 KB here did not fault --
     * it overflowed into the heap next door, where i2s_new_channel had just
     * put the DMA descriptors, and the symptom was i2s_channel_read timing
     * out forever from the first send onward.
     *
     * Priorities are the whole point of the split. Capture sits above the
     * video sender because it has a hard deadline and almost no work to do:
     * a read, a decimation and 320 table lookups, then it is asleep again.
     * Sending sits below everything, because it has no deadline at all --
     * what it waits for costs a frame of audio, not a second of it. */
    static StaticTask_t capture_tcb, send_tcb;
    StackType_t *capture_stack = heap_caps_malloc(CAPTURE_TASK_STACK,
                                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    StackType_t *send_stack = heap_caps_malloc(SEND_TASK_STACK,
                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (capture_stack == NULL || send_stack == NULL) {
        ESP_LOGE(TAG, "no PSRAM for the audio task stacks");
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreateStatic(audio_send_task, "audio_tx", SEND_TASK_STACK, NULL, 3,
                          send_stack, &send_tcb) == NULL ||
        xTaskCreateStatic(audio_capture_task, "audio_rx", CAPTURE_TASK_STACK, NULL, 6,
                          capture_stack, &capture_tcb) == NULL) {
        ESP_LOGE(TAG, "could not start the audio tasks");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

#else /* !AUDIO_STREAM_SUPPORTED */

esp_err_t audio_stream_start(void)
{
#ifndef CONFIG_BITBANG_AUDIO_STREAM
    return ESP_OK;              /* not asked for */
#else
    ESP_LOGW(TAG, "no microphone pins declared for this board; audio skipped");
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t audio_stream_declare_channel(void)
{
    return ESP_OK;
}

void audio_stream_channel_open(void *dc, const char *label, const char *peer_id)
{
    (void) dc; (void) label; (void) peer_id;
}

bool audio_stream_on_control(const char *peer_id, const char *name, bool on)
{
    (void) peer_id; (void) name; (void) on;
    return false;
}

#endif /* AUDIO_STREAM_SUPPORTED */
