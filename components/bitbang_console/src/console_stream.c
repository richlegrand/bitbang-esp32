/*
 * The live console stream: type `console` on its own SWSP stream.
 *
 * A viewer opens `new WebSocket('/__bitbang/console?tail=65536')`, which
 * bootstrap turns into a SYN of {"type":"console","tail":65536} -- the generic
 * typed-stream path, so nothing in the browser knows what a console is. This
 * file is the device end of that.
 *
 * Output, and with bitbang_console_input_enable a viewer's keystrokes onto
 * the device's stdin (bitbang_console_input_push).
 */
#include <string.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "cJSON.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "bitbang_console.h"
#include "bitbang_verify.h"

static const char *TAG = "bb_console";

/* Sized to the session cap, as bitbang_stream sizes its subscribers: a viewer
 * cannot have a stream without a session. */
#define MAX_VIEWERS CONFIG_KVS_MAX_CONCURRENT_STREAMS

/* Each DAT frame carries one tag byte, matching the convention the Go
 * listener's shell already uses. History and live are told apart because a log
 * viewer that shows old output as if it were current is the single most common
 * way this kind of page lies to you. */
#define TAG_HISTORY 0x00
#define TAG_LIVE    0x01
#define TAG_CONTROL 0x02   /* JSON, e.g. {"dropped":4096} */

#define CHUNK 1024

/* A send failure is not a departure.
 *
 * It used to be: one failed send marked the viewer dead and the next tick
 * dropped it -- without telling the browser, whose stream then looked open
 * forever and never reconnected. One frame dropped while the link was
 * congested (2026-10-01: srtt 151 -> 346 ms, the video's sends failing too)
 * stopped the console for good, while the device went on logging.
 *
 * So failures are a run. While a run is fresh the pump leaves that viewer
 * alone for BACKOFF_MS, so it is not adding to the congestion that caused it;
 * the output waits in the ring. A run that goes RECOVERED_MS without another
 * failure is over. One that lasts GIVE_UP_MS is a viewer that is gone, and it
 * is dropped -- with a FIN, so a browser that is in fact still there sees the
 * close and reconnects, resuming from where it read to. */
#define BACKOFF_MS   1000
#define RECOVERED_MS 2000
#define GIVE_UP_MS   5000

typedef struct {
    bool     in_use;
    char     peer[64];
    void    *dc;
    uint32_t stream;
    uint64_t cursor;
    uint64_t live_at;   /* cursor reaches here and the history is done */
    bool     announced_live;
    bool     syn_owed;  /* the SYN reply has not gone out yet; see the open */
    uint64_t first;     /* the oldest byte in the ring when it opened, for that reply */
    uint32_t fail_first_ms;   /* start of the current run of failures; 0 when none */
    uint32_t fail_last_ms;    /* the latest failure in it */
    uint32_t opened;    /* open order, for replacing a peer's oldest viewer */
    uint32_t opened_ms; /* when it opened, for telling a stuck one */
} viewer_t;

static uint32_t now_ms(void)
{
    uint32_t t = (uint32_t) (xTaskGetTickCount() * portTICK_PERIOD_MS);
    return t ? t : 1;          /* 0 means "no failures" in fail_first_ms */
}

/* Caller holds the lock. */
static void mark_failed_locked(viewer_t *v)
{
    uint32_t t = now_ms();
    if (v->fail_first_ms == 0 || t - v->fail_last_ms > RECOVERED_MS) {
        v->fail_first_ms = t;
    }
    v->fail_last_ms = t;
}

static viewer_t s_viewers[MAX_VIEWERS];
static uint32_t s_opens;   /* viewers opened so far; guarded by s_lock */
static SemaphoreHandle_t s_lock;
static TaskHandle_t s_pump;
#define PUMP_STACK 4096

/* Does not log: the caller holds the lock, and a log line here would both
 * lengthen that hold and land in the ring the pump is about to read. */
static void drop_locked(viewer_t *v)
{
    memset(v, 0, sizeof(*v));
}

/* FINs owed to viewers that were replaced, for the pump to send. One per slot
 * is room enough, since the pump empties this every tick. */
typedef struct {
    bool     owed;
    char     peer[sizeof(((viewer_t *) 0)->peer)];
    void    *dc;
    uint32_t stream;
} fin_owed_t;
static fin_owed_t s_fins[MAX_VIEWERS];

/* Caller holds the lock. False with every entry taken, and then the caller
 * keeps the viewer rather than leave its panel open with no FIN coming. */
static bool owe_fin_locked(const viewer_t *v)
{
    for (int i = 0; i < MAX_VIEWERS; i++) {
        if (!s_fins[i].owed) {
            s_fins[i].owed = true;
            strlcpy(s_fins[i].peer, v->peer, sizeof(s_fins[i].peer));
            s_fins[i].dc = v->dc;
            s_fins[i].stream = v->stream;
            return true;
        }
    }
    return false;
}

/* How long a viewer's SYN reply may stay unsent before the viewer counts as
 * stuck. The pump tries it every tick, so this is many tries. */
#define STUCK_MS 3000

/* Caller holds the lock. A viewer that is failing sends, or whose SYN reply
 * has not gone out in STUCK_MS: one the same peer may take the slot of. A
 * healthy one is not, or two live panels on one page would take turns
 * replacing each other, each reconnecting a second after its FIN. */
static bool looks_dead_locked(const viewer_t *v)
{
    return v->fail_first_ms != 0 ||
           (v->syn_owed && now_ms() - v->opened_ms > STUCK_MS);
}

/* A peer's session has ended: its viewers go now, without a FIN, since there
 * is no one left to receive one.
 *
 * Before this the pump found out by sending -- once a second through its
 * backoff, then a FIN, five seconds of it -- and app_webrtc logged every one,
 * "Failed to send data channel message: 0x00000002", seven error lines per
 * page reload. In a REPL that logs errors only, those were most of what it
 * printed (2026-10-02). The failure run stays, for a session that is still
 * there and not taking data. */
static void on_peer_gone(const char *peer_id)
{
    if (s_lock == NULL || peer_id == NULL) {
        return;
    }
    int closed = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < MAX_VIEWERS; i++) {
        if (s_viewers[i].in_use && strcmp(s_viewers[i].peer, peer_id) == 0) {
            drop_locked(&s_viewers[i]);
            closed++;
        }
        if (s_fins[i].owed && strcmp(s_fins[i].peer, peer_id) == 0) {
            s_fins[i].owed = false;
        }
    }
    xSemaphoreGive(s_lock);
    if (closed > 0) {
        ESP_LOGI(TAG, "%d viewer%s closed: %s's session ended", closed,
                 closed == 1 ? "" : "s", peer_id);
    }
}

/* The pump's working buffer, and the only thing that touches it.
 *
 * Static rather than automatic because there is exactly one pump task, and
 * because the alternative put 2049 bytes of buffers on a 4096 byte stack --
 * console_pump's own chunk plus send_tagged's frame nested inside it, before
 * the logging path's formatting buffers. That is how a task smashes whatever
 * is next to it and hangs somewhere unrelated.
 *
 * Laid out as [tag][payload] so the ring reads straight into place: the tag
 * and its bytes have to arrive as one message, or a reader cannot tell which
 * tag owns which bytes. */
static char s_frame[1 + CHUNK];

static int send_tagged(const viewer_t *v, uint8_t tag, size_t len)
{
    if (len > CHUNK) {
        len = CHUNK;
    }
    s_frame[0] = (char) tag;
    return bitbang_swsp_send_frame(v->peer, v->dc, v->stream, BB_SWSP_DAT,
                                   s_frame, len + 1);
}

/* The sender task tells us a frame could not be delivered.
 *
 * This is the only way to learn: bitbang_swsp_send_frame returns once the
 * frame is queued, which is long before it is tried, so the pump's own return
 * value says nothing about whether a viewer is still there. Without this the
 * pump feeds a departed viewer forever -- and because every failure is logged,
 * and the log is what the console sends, each round produces more to send than
 * it drained. It does not converge; it floods.
 *
 * Marks and returns. Called from the sender task, which must not be blocked
 * behind a lock the pump could be holding while waiting for queue space. */
static void on_send_failed(const char *peer_id, void *dc, uint32_t stream,
                           int status)
{
    (void) dc; (void) status;
    if (s_lock == NULL) {
        return;
    }
    if (xSemaphoreTake(s_lock, 0) != pdTRUE) {
        /* Contended. The pump re-reads this every tick, and a viewer that is
         * really gone will fail again, so one missed mark costs a tick. */
        return;
    }
    for (int i = 0; i < MAX_VIEWERS; i++) {
        if (s_viewers[i].in_use && s_viewers[i].stream == stream &&
            strcmp(s_viewers[i].peer, peer_id ? peer_id : "") == 0) {
            mark_failed_locked(&s_viewers[i]);
            break;
        }
    }
    xSemaphoreGive(s_lock);
}

/* Poll rather than signal from the writer.
 *
 * The writer is application code inside a critical section; waking a task from
 * there would put scheduling work on whatever thread happened to log. A log
 * viewer does not need sub-100 ms latency, and the cost of being wrong here is
 * paid by every ESP_LOGx in the system.
 */
static void console_pump(void *arg)
{
    (void) arg;

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(100));

        /* FINs for replaced viewers, each copied out and sent after the
         * lock, like everything else this task sends. */
        for (int i = 0; i < MAX_VIEWERS; i++) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            fin_owed_t f = s_fins[i];
            s_fins[i].owed = false;
            xSemaphoreGive(s_lock);
            if (f.owed) {
                bitbang_swsp_send_frame(f.peer, f.dc, f.stream, BB_SWSP_FIN, "", 0);
            }
        }

        for (int i = 0; i < MAX_VIEWERS; i++) {
            /* Snapshot, send, write back. Never send while holding the lock:
             * the send blocks for queue space, and the failure handler needs
             * this lock, so the two would wait on each other. */
            viewer_t v;
            xSemaphoreTake(s_lock, portMAX_DELAY);
            if (!s_viewers[i].in_use) {
                xSemaphoreGive(s_lock);
                continue;
            }
            viewer_t *s = &s_viewers[i];
            if (s->fail_first_ms != 0) {
                uint32_t t = now_ms();
                if (s->fail_last_ms - s->fail_first_ms >= GIVE_UP_MS) {
                    /* Gone, or as good as. Closed rather than forgotten, so a
                       browser that is still there reconnects. Best effort:
                       the FIN can be lost to the same congestion, but a
                       forgotten stream is certain to hang. */
                    char peer[sizeof(s->peer)];
                    strlcpy(peer, s->peer, sizeof(peer));
                    void *dc = s->dc;
                    uint32_t gone = s->stream;
                    drop_locked(s);
                    xSemaphoreGive(s_lock);
                    bitbang_swsp_send_frame(peer, dc, gone, BB_SWSP_FIN, "", 0);
                    ESP_LOGI(TAG, "viewer on stream %u closed: sends failing for %d ms",
                             (unsigned) gone, GIVE_UP_MS);
                    continue;
                }
                if (t - s->fail_last_ms < BACKOFF_MS) {
                    /* Backing off. Output waits in the ring. */
                    xSemaphoreGive(s_lock);
                    continue;
                }
                if (t - s->fail_last_ms > RECOVERED_MS) {
                    s->fail_first_ms = 0;          /* the run is over */
                }
            }
            v = *s;
            xSemaphoreGive(s_lock);
            bool failed = false;

            /* The reply to the viewer's SYN, owed since the open and sent from
             * here because this task can afford to wait for queue space. Ahead
             * of any data, and none goes until it has: the browser takes its
             * resume point from it. */
            if (v.syn_owed) {
                /* "input" tells the viewer whether to offer a cursor at all;
                 * "boot" and "crash" whether there is a saved crash to offer,
                 * without the viewer having to ask (device-console.md, "Where
                 * a saved crash is shown"). */
                cJSON *cj = bitbang_console_crash_json(false);
                char *crash = cj ? cJSON_PrintUnformatted(cj) : NULL;
                cJSON_Delete(cj);
                int m = snprintf(s_frame, sizeof(s_frame),
                                 "{\"first_seq\":%llu,\"head\":%llu,\"from\":%llu,"
                                 "\"input\":%s,\"boot\":%u%s%s}",
                                 (unsigned long long) v.first,
                                 (unsigned long long) v.live_at,
                                 (unsigned long long) v.cursor,
                                 bitbang_console_input_enabled() &&
                                 bitbang_access_peer_has(v.peer, BB_ACCESS_CONSOLE_INPUT)
                                     ? "true" : "false",
                                 (unsigned) bitbang_console_boot(),
                                 crash ? ",\"crash\":" : "", crash ? crash : "");
                cJSON_free(crash);
                if (bitbang_swsp_send_frame(v.peer, v.dc, v.stream, BB_SWSP_SYN,
                                            s_frame, (size_t) m) == 0) {
                    v.syn_owed = false;
                } else {
                    failed = true;
                }
            }

            /* Bounded, so one viewer catching up on a full ring cannot starve
             * the others or outrun the sender queue. */
            for (int sent = 0; sent < 8 && !failed; sent++) {
                uint64_t dropped = 0;
                /* Straight into the frame, after the tag byte. */
                size_t n = bitbang_console_read(&v.cursor, s_frame + 1, CHUNK,
                                                &dropped);
                if (dropped > 0) {
                    /* Overwrites the payload just read, so this goes out
                     * first and the bytes are re-read next pass. Reporting the
                     * gap matters more than one round trip of latency. */
                    int m = snprintf(s_frame + 1, CHUNK, "{\"dropped\":%llu}",
                                     (unsigned long long) dropped);
                    send_tagged(&v, TAG_CONTROL, (size_t) m);
                    v.cursor -= n;
                    continue;
                }
                if (n == 0) {
                    break;
                }
                uint8_t tag = TAG_HISTORY;
                if (v.cursor > v.live_at) {
                    /* This chunk crosses into live output. Tagging the whole
                       chunk live is the honest rounding: it overstates
                       freshness by at most one chunk, where the other way
                       would present live output as history. */
                    tag = TAG_LIVE;
                    v.announced_live = true;
                } else if (v.announced_live) {
                    tag = TAG_LIVE;
                }
                if (send_tagged(&v, tag, n) != 0) {
                    /* Refused outright, so never queued: back up and send it
                       again after the backoff. A frame that is queued and
                       dropped later reports through on_send_failed instead,
                       and that one is lost -- nothing says which it was. */
                    v.cursor -= n;
                    failed = true;
                    break;
                }
            }

            /* Write back only if this is still the same viewer: the slot may
             * have been freed and reused while the lock was down. Stream ids
             * are per peer, so the id alone can match another browser's. */
            xSemaphoreTake(s_lock, portMAX_DELAY);
            if (s_viewers[i].in_use && s_viewers[i].stream == v.stream &&
                strcmp(s_viewers[i].peer, v.peer) == 0) {
                s_viewers[i].cursor = v.cursor;
                s_viewers[i].announced_live = v.announced_live;
                s_viewers[i].syn_owed = v.syn_owed;
                if (failed) {
                    mark_failed_locked(&s_viewers[i]);
                }
            }
            xSemaphoreGive(s_lock);
        }
    }
}

int bitbang_console_stream_open(const char *peer_id, void *dc, uint32_t stream,
                                const void *syn)
{
    const cJSON *root = (const cJSON *) syn;

    /* The log is the owner's: it holds whatever the firmware printed, and a
     * share link uses the device without reading over its shoulder. */
    if (!bitbang_access_peer_has(peer_id, BB_ACCESS_CONSOLE)) {
        ESP_LOGW(TAG, "console stream refused: %s may not read the console",
                 peer_id ? peer_id : "an unnamed peer");
        return -1;
    }

    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
        if (s_lock == NULL) {
            return -1;
        }
    }

    /* `since` resumes where a previous stream left off; `tail` is how much
     * history a fresh viewer wants. A `since` older than the ring is clamped
     * by the reader, which reports the gap rather than hiding it. */
    const cJSON *since = cJSON_GetObjectItem(root, "since");
    const cJSON *t = cJSON_GetObjectItem(root, "tail");
    uint64_t head, first;
    uint64_t cursor = bitbang_console_tail_cursor(
        cJSON_IsNumber(t) ? (uint64_t) t->valuedouble : UINT64_MAX, &head, &first);
    if (cJSON_IsNumber(since)) {
        cursor = (uint64_t) since->valuedouble;
    }

    /* A free slot, or with none free the oldest of this peer's viewers that
     * looks dead. With as many slots as sessions, a peer's stale viewers
     * would otherwise lock a second person out; replacing the peer's own
     * spends nobody else's. A peer whose viewers are all healthy is refused
     * as before, and its page backs off. The replaced stream is owed a FIN,
     * so its panel sees the close; the pump sends it, for the reason the SYN
     * reply below is the pump's. */
    xSemaphoreTake(s_lock, portMAX_DELAY);
    viewer_t *v = NULL;
    viewer_t *oldest = NULL;
    for (int i = 0; i < MAX_VIEWERS; i++) {
        viewer_t *c = &s_viewers[i];
        if (!c->in_use) {
            v = c;
            break;
        }
        if (strcmp(c->peer, peer_id ? peer_id : "") == 0 && looks_dead_locked(c) &&
            (oldest == NULL || c->opened < oldest->opened)) {
            oldest = c;
        }
    }
    bool replaced = false;
    uint32_t replaced_stream = 0;
    if (v == NULL && oldest != NULL && owe_fin_locked(oldest)) {
        v = oldest;
        replaced = true;
        replaced_stream = v->stream;
    }
    if (v == NULL) {
        xSemaphoreGive(s_lock);
        ESP_LOGW(TAG, "console stream refused: all %d viewer slots are taken",
                 MAX_VIEWERS);
        return -1;
    }
    memset(v, 0, sizeof(*v));
    v->in_use = true;
    v->opened = ++s_opens;
    v->opened_ms = now_ms();
    v->dc = dc;
    v->stream = stream;
    v->cursor = cursor;
    v->live_at = head;
    v->first = first;
    strlcpy(v->peer, peer_id ? peer_id : "", sizeof(v->peer));

    /* The reply -- the state a viewer needs to be honest about gaps: what it
     * is about to receive, and what it could not have -- is the pump's to
     * send, not this function's.
     *
     * This runs on the thread that receives every inbound packet, and a send
     * waits up to 10 s for room in a four-slot queue that the video shares.
     * It used to send the reply right here. With the video filling the queue,
     * the receiver sat in that wait; the browser's acknowledgements went
     * unread, so nothing drained and the queue stayed full; and five seconds
     * in, the session was dropped for delivering nothing. Reopening the
     * console killed the connection -- twice on 2026-10-01, the reply each
     * time stuck the full 10 s and then dropped as "send queue full". */
    v->syn_owed = true;
    xSemaphoreGive(s_lock);

    if (replaced) {
        ESP_LOGI(TAG, "viewer on stream %u replaced by stream %u, same peer",
                 (unsigned) replaced_stream, (unsigned) stream);
    }

    if (s_pump == NULL) {
        bitbang_swsp_set_send_failed_handler(on_send_failed);
        bitbang_add_peer_gone_handler(on_peer_gone);
        /* PSRAM-backed stack: internal RAM is the scarce pool, and this task
         * never writes flash, the one thing a PSRAM stack cannot do (flash
         * writes turn the cache it sits behind off). This said so for a long
         * time while calling plain xTaskCreate, which took 4 KB of internal
         * RAM; the memory report is what showed it. Created once, never
         * deleted, so the stack is allocated once and kept. Internal if
         * PSRAM is refused, as before. */
        static StaticTask_t pump_tcb;
        StackType_t *stack = heap_caps_malloc(PUMP_STACK, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (stack != NULL) {
            s_pump = xTaskCreateStatic(console_pump, "bb_console", PUMP_STACK, NULL, 3,
                                       stack, &pump_tcb);
        } else {
            xTaskCreate(console_pump, "bb_console", PUMP_STACK, NULL, 3, &s_pump);
        }
    }
    ESP_LOGI(TAG, "viewer on stream %u from seq %llu (head %llu)",
             (unsigned) stream, (unsigned long long) cursor,
             (unsigned long long) head);
    return 0;
}

/* Input tags, connector to listener: the same as a shell stream's
 * (swsp.md 5.4), so one encoder serves both. The other direction has its own
 * tags above; the two never meet. */
#define IN_TAG_STDIN  0x00
#define IN_TAG_SIGNAL 0x03      /* reserved: a device has no process to signal */
#define IN_TAG_RESIZE 0x04      /* reserved until something wants the width */

bool bitbang_console_stream_frame(const char *peer_id, uint32_t stream,
                                  uint16_t flags, const uint8_t *payload,
                                  size_t len)
{
    if (s_lock == NULL) {
        return false;
    }
    bool ours = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < MAX_VIEWERS; i++) {
        viewer_t *v = &s_viewers[i];
        if (v->in_use && v->stream == stream &&
            strcmp(v->peer, peer_id ? peer_id : "") == 0) {
            ours = true;
            if (flags & BB_SWSP_FIN) {
                drop_locked(v);
            }
            break;
        }
    }
    xSemaphoreGive(s_lock);

    /* Anything else is input. Handed over after the lock, since the hand-off
     * is a queue and this is the thread that receives every packet. With input
     * off it is still claimed, so it is not mistaken for a request and
     * answered with a 404 -- and dropped, which is what the firmware chose. */
    if (ours && !(flags & BB_SWSP_FIN) && len > 1 &&
        payload[0] == IN_TAG_STDIN && bitbang_console_input_enabled() &&
        bitbang_access_peer_has(peer_id, BB_ACCESS_CONSOLE_INPUT)) {
        bitbang_console_input_push(payload + 1, len - 1);
    }
    return ours;
}
