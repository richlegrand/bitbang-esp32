#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include "freertos/FreeRTOS.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "bitbang_console.h"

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

/* Chained, not replaced: serial output has to survive, or capturing the log
 * would mean losing the log. */
static int console_vprintf(const char *fmt, va_list ap)
{
    char line[CONFIG_BITBANG_CONSOLE_LINE_MAX];
    va_list copy;
    va_copy(copy, ap);
    int n = vsnprintf(line, sizeof(line), fmt, copy);
    va_end(copy);

    if (n > 0) {
        /* vsnprintf returns what it would have written, so a long line is
         * captured truncated rather than overrunning. */
        bitbang_console_write(line, (n < (int) sizeof(line)) ? (size_t) n
                                                            : sizeof(line) - 1);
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

    s_prev_vprintf = esp_log_set_vprintf(console_vprintf);
    ESP_LOGI("bb_console", "capturing into a %u byte ring", (unsigned) s_cap);
    return ESP_OK;
}
