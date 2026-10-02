#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include "freertos/FreeRTOS.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "bitbang_console.h"
#include "bitbang_verify.h"

/* Byte-oriented rather than line-oriented, so a partial write never has to be
 * held back waiting for a newline that may never come. */
static uint8_t *s_buf;
static size_t   s_cap;
static uint64_t s_head;            /* absolute, never wraps in practice */
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static vprintf_like_t s_prev_vprintf;

void bitbang_console_write(const void *data, size_t len)
{
    if (s_buf == NULL || len == 0) {
        return;
    }
    const uint8_t *p = data;

    /* A write larger than the ring can only leave its tail, and copying the
     * part that is about to be overwritten is wasted work under the lock. */
    if (len > s_cap) {
        p   += len - s_cap;
        len  = s_cap;
    }

    /* Critical section around the copy and nothing else: no allocation, no
     * logging, no calls that might. The writer here is application code and
     * stalling it to serve a viewer is the wrong trade. */
    portENTER_CRITICAL(&s_lock);
    size_t off = (size_t) (s_head % s_cap);
    size_t first = s_cap - off;
    if (first > len) {
        first = len;
    }
    memcpy(s_buf + off, p, first);
    if (len > first) {
        memcpy(s_buf, p + first, len - first);
    }
    s_head += len;
    portEXIT_CRITICAL(&s_lock);
}

uint64_t bitbang_console_head(void)
{
    portENTER_CRITICAL(&s_lock);
    uint64_t h = s_head;
    portEXIT_CRITICAL(&s_lock);
    return h;
}

uint64_t bitbang_console_first(void)
{
    portENTER_CRITICAL(&s_lock);
    uint64_t h = s_head;
    portEXIT_CRITICAL(&s_lock);
    return (h > s_cap) ? h - s_cap : 0;
}

size_t bitbang_console_read(uint64_t *cursor, void *out, size_t max,
                            uint64_t *dropped)
{
    if (dropped) {
        *dropped = 0;
    }
    if (s_buf == NULL || out == NULL || max == 0 || cursor == NULL) {
        return 0;
    }

    portENTER_CRITICAL(&s_lock);
    uint64_t head = s_head;
    uint64_t first = (head > s_cap) ? head - s_cap : 0;

    /* Behind the oldest surviving byte: the gap is real and is reported
     * rather than papered over, because a viewer showing a stream with a
     * silent hole in it is worse than one that admits the hole. */
    if (*cursor < first) {
        if (dropped) {
            *dropped = first - *cursor;
        }
        *cursor = first;
    } else if (*cursor > head) {
        /* Only reachable if the ring was reinitialized under a live reader. */
        *cursor = head;
    }

    size_t avail = (size_t) (head - *cursor);
    size_t n = (avail < max) ? avail : max;
    if (n > 0) {
        size_t off = (size_t) (*cursor % s_cap);
        size_t firstrun = s_cap - off;
        if (firstrun > n) {
            firstrun = n;
        }
        memcpy(out, s_buf + off, firstrun);
        if (n > firstrun) {
            memcpy((uint8_t *) out + firstrun, s_buf, n - firstrun);
        }
        *cursor += n;
    }
    portEXIT_CRITICAL(&s_lock);
    return n;
}

/* Log output is formatted straight into the ring, through a stdio stream whose
 * write function is bitbang_console_write.
 *
 * It used to be formatted into a line buffer first -- CONFIG_BITBANG_CONSOLE_
 * LINE_MAX, 256 bytes, on the stack of whichever task logged -- and copied in.
 * That cut every longer line, newline and color reset with it, so the next line
 * ran on from the middle of it: the camera's audio stats are longer than that,
 * and each one swallowed the line after it (2026-10-01). Raising it was the
 * obvious fix and the wrong one: the buffer is on every logging task's stack,
 * system ones included -- the event loop's is 2304 bytes -- and the camera task
 * had just overflowed its own on log lines.
 *
 * A stream has no length limit and needs no line buffer at all, so this both
 * stops the truncation and takes 256 bytes off every log call's stack. The
 * stream's lock keeps lines from different tasks whole, and its small static
 * buffer, flushed after every call, lands a normal line in the ring in one
 * write. */
static FILE *s_stream;
static char  s_stream_buf[256];

static ssize_t stream_write(void *cookie, const char *data, size_t len)
{
    (void) cookie;
    bitbang_console_write(data, len);
    return (ssize_t) len;
}

/* Chained, not replaced: serial output has to survive, or capturing the log
 * would mean losing the log. */
static int console_vprintf(const char *fmt, va_list ap)
{
    if (s_stream != NULL) {
        va_list copy;
        va_copy(copy, ap);
        flockfile(s_stream);
        vfprintf(s_stream, fmt, copy);
        fflush(s_stream);
        funlockfile(s_stream);
        va_end(copy);
    }
    /* The original va_list, untouched, so what reaches the terminal is
     * byte-identical to what it would have been. */
    return s_prev_vprintf ? s_prev_vprintf(fmt, ap) : vprintf(fmt, ap);
}

esp_err_t bitbang_console_init(void)
{
    if (s_buf != NULL || CONFIG_BITBANG_CONSOLE_RING_BYTES == 0) {
        return ESP_OK;
    }

    /* PSRAM explicitly. Internal RAM is the scarce pool on this part -- the
     * camera example runs with about 37 KB of internal headroom at its
     * tightest, and a 64 KB ring there would not fit at all. */
    s_buf = heap_caps_malloc(CONFIG_BITBANG_CONSOLE_RING_BYTES, MALLOC_CAP_SPIRAM);
    if (s_buf == NULL) {
        ESP_LOGE("bb_console", "no PSRAM for a %d byte ring",
                 CONFIG_BITBANG_CONSOLE_RING_BYTES);
        return ESP_ERR_NO_MEM;
    }
    s_cap = CONFIG_BITBANG_CONSOLE_RING_BYTES;
    s_head = 0;

    s_stream = fopencookie(NULL, "w", (cookie_io_functions_t) { .write = stream_write });
    if (s_stream == NULL) {
        ESP_LOGE("bb_console", "no stream to capture into; the console will be empty");
        return ESP_ERR_NO_MEM;
    }
    setvbuf(s_stream, s_stream_buf, _IOFBF, sizeof(s_stream_buf));

    s_prev_vprintf = esp_log_set_vprintf(console_vprintf);
    /* Only now, with a ring to serve from: a build with the console off, or
     * one that found no PSRAM for it, does not claim a stream type it would
     * answer with nothing. */
    bitbang_swsp_advertise("console");
    ESP_LOGI("bb_console", "capturing into a %u byte ring", (unsigned) s_cap);
    return ESP_OK;
}
