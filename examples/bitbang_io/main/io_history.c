/*
 * See io_history.h.
 */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/gptimer.h"
#include "esp_attr.h"
#include "esp_cpu.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "soc/gpio_struct.h"
#include "sdkconfig.h"

#include "io_history.h"

static const char *TAG = "io_history";

#define NPINS 64

/* Pins whose latch can't be believed (see io_history.h). */
#if CONFIG_IDF_TARGET_ESP32
#define NO_LATCH (BIT64(36) | BIT64(39))
#else
#define NO_LATCH 0
#endif

/* Marks a slot filled in for a tick the interrupt missed, in `moved`: no
 * chip here has a GPIO 63. */
#define SLOT_FILLED BIT64(63)

/* One tick: the levels, and which pins moved since the tick before. */
typedef struct {
    uint64_t in;
    uint64_t moved;
} snap_t;

/* The ring, in internal RAM: 32 KB, the price of a cheap and steady tick.
 * In PSRAM (measured at a 20 us tick on the ESP32) the tick's work went
 * from 0.59 us to 1.66 us on average, and from 3 us to as much as 546 us at
 * worst -- half a millisecond with interrupts off on its core, the very
 * hold-off the slot filling works around. PSRAM wasn't what made the scope
 * jump; that was ticks the interrupt missed, and an edge counted twice. */
static snap_t *s_ring;
static uint64_t s_pins;             /* the followed pins */
static uint32_t s_count;            /* ticks stored since boot */
static uint32_t s_first;            /* the first tick at this period */
static uint32_t s_tick;             /* the period, us */
static gptimer_handle_t s_timer;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

/* The tick's own cost, in CPU cycles, since the last io_history_stats: its
 * work, and its wait for the lock. And how evenly the ticks came: a tick
 * held off past the next one's time is lost, and every column after it is
 * then a tick later than the page draws it. */
static uint32_t s_cyc_max, s_wait_max, s_cyc_n;
static uint64_t s_cyc_sum, s_wait_sum;
static uint32_t s_last_c;           /* the cycle count at the last tick, 0 none */
#define RECKON_MAX_US 1000000       /* late ticks filled in up to this tick */
static uint32_t s_late, s_gap_max;  /* ticks filled in, longest gap */
static uint64_t s_prev_in;          /* the levels at the last tick */

/* Written up to: s_count on the timer; sampled by hardware, a little past
 * it, since the DMA is always writing the buffer after the newest counted
 * -- so a reader knows those slots were being written over. */
static uint32_t s_wcount;

/* The hardware sampling (io_capture.h), which writes the same memory as
 * the ring of snapshots, as a ring of samples of its own: s_hw_cap of them
 * (a power of two), sample n at position n - s_hw_base. s_cfg is held while
 * the source or the period changes; s_mux for the counters. */
static SemaphoreHandle_t s_cfg;
static int s_clock = -1;            /* its clock pin, -1 none */
static bool s_hw;                   /* it is the source now */
static bool s_timer_on;
static uint32_t s_want;             /* the period asked for */
static int s_ch[IO_CAPTURE_PINS + 1], s_nch;    /* the scope's channels */
static uint64_t s_lut[256];         /* a sample's 8 bits, as GPIO bits */
static uint64_t s_hw_mask;          /* the pins it samples */
static uint32_t s_hw_cap, s_hw_base;
static int64_t s_hw_at;             /* when its newest sample was */
static int64_t s_stats_at;          /* when io_history_stats was last called */

static inline uint64_t IRAM_ATTR read_in(void)
{
    return GPIO.in | ((uint64_t) GPIO.in1.val << 32);
}

static inline uint64_t IRAM_ATTR read_latch(void)
{
    return GPIO.status | ((uint64_t) GPIO.status1.val << 32);
}

static inline void IRAM_ATTR clear_latch(uint64_t m)
{
    GPIO.status_w1tc = (uint32_t) m;
    GPIO.status1_w1tc.val = (uint32_t) (m >> 32);
}

/* Every tick: the latches, read and cleared together -- so an edge after
 * this is the next tick's -- then the levels, into the ring as they are.
 *
 * One slot in the ring per tick of time, not per interrupt: the interrupt
 * is sometimes held off for most of a millisecond (measured: 2.6% of the
 * ticks at 20 us, gaps up to 0.9 ms, on either core and at priority 3), and
 * the page draws slots evenly. So the slots a late tick missed are filled
 * first, from the cycle counter, which runs off the same crystal as the
 * timer: the level held from the tick before, and the moves the latch
 * gathered over the gap put on this tick's slot, where they are seen. */
static bool IRAM_ATTR on_tick(gptimer_handle_t t, const gptimer_alarm_event_data_t *e,
                              void *ctx)
{
    uint32_t c0 = esp_cpu_get_cycle_count();
    portENTER_CRITICAL_ISR(&s_mux);
    uint32_t c1 = esp_cpu_get_cycle_count();
    uint32_t slots = 1;
    /* Only for ticks up to RECKON_MAX_US: a hold-off of a millisecond is no
     * matter beside a longer one, and the reckoning is in 32-bit cycle
     * counts, which a tick of more than about 8 s would overflow. */
    if (s_tick > RECKON_MAX_US) {
        s_last_c = 0;
    } else if (s_last_c) {
        /* Signed: the reckoning can be a little ahead of this tick (one
         * that came late by over half a tick was rounded up), and then the
         * difference is below zero, not huge. */
        int32_t gap = (int32_t) (c0 - s_last_c);
        int32_t per = (int32_t) (s_tick * (uint32_t) CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ);
        if (gap > (int32_t) s_gap_max) {
            s_gap_max = (uint32_t) gap;
        }
        slots = gap <= per / 2 ? 1 : (uint32_t) ((gap + per / 2) / per);
        if (slots > IO_HISTORY_COLS) {
            slots = IO_HISTORY_COLS;
        }
        s_late += slots - 1;
        /* The next gap is measured from this tick's own slot, so the
         * rounding doesn't pile up. */
        s_last_c += slots * (uint32_t) per;
    } else {
        s_last_c = c0;
    }
    for (uint32_t k = 1; k < slots; k++) {
        snap_t *f = &s_ring[s_count % IO_HISTORY_COLS];
        f->in = s_prev_in;
        f->moved = SLOT_FILLED;
        s_count++;
    }
    /* Only the bits read are cleared: an edge on another pin between the
     * read and the clear stays latched, for the next tick. */
    uint64_t moved = read_latch() & s_pins;
    clear_latch(moved);
    snap_t *s = &s_ring[s_count % IO_HISTORY_COLS];
    s->in = read_in();
    s->moved = moved & ~NO_LATCH;
    s_prev_in = s->in;
    s_count++;
    s_wcount = s_count;
    uint32_t c2 = esp_cpu_get_cycle_count();
    if (c2 - c1 > s_cyc_max) {
        s_cyc_max = c2 - c1;
    }
    if (c1 - c0 > s_wait_max) {
        s_wait_max = c1 - c0;
    }
    s_cyc_sum += c2 - c1;
    s_wait_sum += c1 - c0;
    s_cyc_n++;
    portEXIT_CRITICAL_ISR(&s_mux);
    return false;
}

void io_history_stats(io_history_stats_t *st)
{
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_mux);
    int64_t elapsed = s_stats_at ? now - s_stats_at : 0;
    st->hardware = s_hw;
    st->expected = elapsed && s_tick ? (uint32_t) (elapsed / s_tick) : 0;
    s_stats_at = now;
    st->ticks = s_cyc_n;
    st->tick_us = s_tick;
    st->work_avg = s_cyc_n ? (uint32_t) (s_cyc_sum / s_cyc_n) : 0;
    st->work_max = s_cyc_max;
    st->wait_avg = s_cyc_n ? (uint32_t) (s_wait_sum / s_cyc_n) : 0;
    st->wait_max = s_wait_max;
    st->late = s_late;
    st->gap_max = s_gap_max;
    s_cyc_n = 0;
    s_cyc_sum = s_wait_sum = 0;
    s_cyc_max = s_wait_max = 0;
    s_late = s_gap_max = 0;
    portEXIT_CRITICAL(&s_mux);
    io_capture_load_t ld;
    io_capture_load(&ld);
    st->laps = ld.laps;
    st->buffers = ld.buffers;
}

/* The columns start again here: the ticks so far were a different length,
 * or from the other source. With s_mux held. */
static void restart_cols(uint32_t tick)
{
    s_first = s_count;
    s_tick = tick;
    s_last_c = 0;                   /* the next gap isn't one tick */
}

/* The timer's alarm every tick. With s_mux held. */
static void timer_alarm(uint32_t tick)
{
    gptimer_alarm_config_t a = {
        .alarm_count = tick, .reload_count = 0,
        .flags.auto_reload_on_alarm = true,
    };
    /* From zero, so a shorter tick doesn't wait for the count to come
     * round past the old alarm. */
    gptimer_set_raw_count(s_timer, 0);
    gptimer_set_alarm_action(s_timer, &a);
}

/* The hardware sampling's interrupt: the DMA has written `samples` more,
 * and goes on at ring position `next`. Only the counters move; the samples
 * are where the DMA put them. Lapped: what is there doesn't continue what
 * was counted, so the columns start again. */
static void IRAM_ATTR on_filled(uint32_t samples, uint32_t next, int64_t at, bool lapped)
{
    portENTER_CRITICAL_ISR(&s_mux);
    s_count += samples;
    if (lapped) {
        s_first = s_count;
    }
    s_hw_base = s_count - next;
    /* The DMA is in the next buffer, at most an eighth of the ring. */
    s_wcount = s_count + s_hw_cap / 8;
    s_hw_at = at;
    s_cyc_n += samples;
    portEXIT_CRITICAL_ISR(&s_mux);
}

/* The timer or the hardware sampling, at the period asked for: the
 * hardware when there is a clock pin, the period is fast enough and the
 * scope has no more channels than it takes. With s_cfg held. */
static void reconfigure(void)
{
    uint32_t tick = s_want;
    bool hw = s_clock >= 0 && tick <= IO_CAPTURE_PERIOD_MAX &&
              s_nch >= 1 && s_nch <= IO_CAPTURE_PINS;
    if (!hw && tick < IO_HISTORY_PERIOD_MIN) {
        tick = IO_HISTORY_PERIOD_MIN;
    }
    uint64_t mask = 0;
    for (int k = 0; hw && k < s_nch; k++) {
        mask |= BIT64(s_ch[k]);
    }
    static int s_hw_ch[IO_CAPTURE_PINS];
    bool same_ch = !hw || (s_hw && memcmp(s_hw_ch, s_ch, sizeof(int) * (size_t) s_nch) == 0 &&
                           mask == s_hw_mask);
    if (hw == s_hw && tick == s_tick && same_ch && (hw || s_timer_on)) {
        return;                     /* a page loading: keep what there is */
    }
    bool was_hw = s_hw;
    if (s_hw) {
        io_capture_stop();
        s_hw = false;
    }
    if (hw) {
        if (s_timer_on) {
            gptimer_stop(s_timer);
            s_timer_on = false;
        }
        for (int b = 0; b < 256; b++) {
            uint64_t v = 0;
            for (int k = 0; k < s_nch; k++) {
                if ((b >> k) & 1) {
                    v |= BIT64(s_ch[k]);
                }
            }
            s_lut[b] = v;
        }
        memcpy(s_hw_ch, s_ch, sizeof(int) * (size_t) s_nch);
        /* The ring holds samples from here: position 0 is sample s_count. A
         * reader sees none until the first buffer is counted. */
        uint32_t cap = 0;
        portENTER_CRITICAL(&s_mux);
        restart_cols(tick);
        s_hw_mask = mask;
        s_hw_base = s_count;
        s_hw_cap = 1;                   /* until it says */
        s_wcount = s_count;
        s_hw_at = esp_timer_get_time();
        s_hw = true;
        portEXIT_CRITICAL(&s_mux);
        esp_err_t err = io_capture_start(tick, s_ch, s_nch, &cap);
        portENTER_CRITICAL(&s_mux);
        s_hw = err == ESP_OK;
        s_hw_cap = cap;
        portEXIT_CRITICAL(&s_mux);
        if (s_hw) {
            ESP_LOGI(TAG, "%u us a tick, %d channels sampled by hardware",
                     (unsigned) tick, s_nch);
            return;
        }
        ESP_LOGW(TAG, "hardware sampling didn't start; the timer instead");
    }
    /* Faster than the timer can go only by hardware. */
    if (tick < IO_HISTORY_PERIOD_MIN) {
        tick = IO_HISTORY_PERIOD_MIN;
    }
    portENTER_CRITICAL(&s_mux);
    if (tick != s_tick || was_hw || hw) {
        restart_cols(tick);
    }
    timer_alarm(tick);
    portEXIT_CRITICAL(&s_mux);
    if (!s_timer_on) {
        gptimer_start(s_timer);
        s_timer_on = true;
    }
    ESP_LOGI(TAG, "%u us a tick, on the timer", (unsigned) tick);
}

void io_history_arm(int gpio)
{
    if (gpio < 0 || gpio >= NPINS || !((s_pins >> gpio) & 1)) {
        return;
    }
    gpio_input_enable(gpio);
    portENTER_CRITICAL(&s_mux);
    /* An edge on any edge sets the pin's status bit; with int_ena 0 it goes
     * no further than that bit. */
    GPIO.pin[gpio].int_type = GPIO_INTR_ANYEDGE;
    GPIO.pin[gpio].int_ena = 0;
    clear_latch(BIT64(gpio));
    portEXIT_CRITICAL(&s_mux);
}

/* The timer, made on core 1 at the highest priority a C handler may have.
 * On core 0, beside Wi-Fi, at the default low priority, about 0.5% of the
 * ticks at 28 us were held off past the next one's time and lost, which
 * makes the picture wander more the further it is from the trigger. The
 * interrupt goes to the core that registers its callback, so this runs in
 * a task pinned there. */
static void timer_setup(void *arg)
{
    gptimer_config_t tc = {
        .clk_src = GPTIMER_CLK_SRC_DEFAULT,
        .direction = GPTIMER_COUNT_UP,
        .resolution_hz = 1000000,           /* 1 us */
        .intr_priority = 3,
    };
    ESP_ERROR_CHECK(gptimer_new_timer(&tc, &s_timer));
    gptimer_event_callbacks_t cb = { .on_alarm = on_tick };
    ESP_ERROR_CHECK(gptimer_register_event_callbacks(s_timer, &cb, NULL));
    ESP_ERROR_CHECK(gptimer_enable(s_timer));
    xTaskNotifyGive((TaskHandle_t) arg);
    vTaskDelete(NULL);
}

esp_err_t io_history_init(uint64_t pins, int clock_gpio)
{
    /* DMA-capable: the hardware sampling writes into it. */
    s_ring = heap_caps_calloc(IO_HISTORY_COLS, sizeof(snap_t),
                              MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
    s_cfg = xSemaphoreCreateMutex();
    if (s_ring == NULL || s_cfg == NULL) {
        return ESP_ERR_NO_MEM;
    }
    s_pins = pins;
    if (clock_gpio >= 0) {
        esp_err_t err = io_capture_init(clock_gpio, (uint8_t *) s_ring,
                                        IO_HISTORY_COLS * sizeof(snap_t), on_filled);
        if (err == ESP_OK) {
            s_clock = clock_gpio;
        } else {
            ESP_LOGW(TAG, "no hardware sampling (%s); the timer at every period",
                     esp_err_to_name(err));
        }
    }
    if (xTaskCreatePinnedToCore(timer_setup, "io_timer", 3072, xTaskGetCurrentTaskHandle(),
                                5, NULL, 1) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    for (int g = 0; g < NPINS; g++) {
        io_history_arm(g);
    }
    xSemaphoreTake(s_cfg, portMAX_DELAY);
    s_want = IO_HISTORY_PERIOD_DEF;
    reconfigure();
    xSemaphoreGive(s_cfg);
    ESP_LOGI(TAG, "%d pins, %u bytes of ring; timer on core 1; hardware sampling %s",
             __builtin_popcountll(pins), (unsigned) (IO_HISTORY_COLS * sizeof(snap_t)),
             s_clock >= 0 ? "at the fast periods" : "off (no scope_clock)");
    return ESP_OK;
}

uint32_t io_history_period_min(void)
{
    return s_clock >= 0 ? IO_CAPTURE_PERIOD_MIN : IO_HISTORY_PERIOD_MIN;
}

esp_err_t io_history_set_period(uint32_t period_us)
{
    if (period_us < io_history_period_min()) {
        period_us = io_history_period_min();
    }
    if (period_us > IO_HISTORY_PERIOD_MAX) {
        period_us = IO_HISTORY_PERIOD_MAX;
    }
    if (s_cfg == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_cfg, portMAX_DELAY);
    s_want = period_us;
    reconfigure();
    xSemaphoreGive(s_cfg);
    return ESP_OK;
}

void io_history_set_channels(const int *gpios, int n)
{
    if (s_cfg == NULL) {
        return;
    }
    xSemaphoreTake(s_cfg, portMAX_DELAY);
    int k = 0;
    for (int i = 0; i < n; i++) {
        int g = gpios[i];
        if (g < 0 || g >= NPINS || !((s_pins >> g) & 1)) {
            continue;
        }
        if (k == IO_CAPTURE_PINS) {
            k++;                    /* more than the hardware takes */
            break;
        }
        s_ch[k++] = g;
    }
    s_nch = k;
    reconfigure();
    xSemaphoreGive(s_cfg);
}

uint32_t io_history_period(int gpio)
{
    if (gpio < 0 || gpio >= NPINS || !((s_pins >> gpio) & 1)) {
        return 0;
    }
    return s_tick;
}

/* Append a run of n columns of code to out. */
static size_t put_run(char *out, unsigned code, uint32_t n)
{
    size_t k = 0;
    out[k++] = (char) ('a' + code);
    if (n > 1) {
        k += (size_t) sprintf(out + k, "%u", (unsigned) n);
    }
    return k;
}

static char *read_once(const int64_t have[64], int max_cols, size_t *out_len, bool *torn);

/* A reply is whole or not at all: the ring is read while the tick goes on
 * writing, and if it wrote over any of what was read before the reading was
 * done (the task held up, a slow tick) the reply is made again. */
char *io_history_read(const int64_t have[64], int max_cols, size_t *out_len)
{
    for (int tries = 0; tries < 3; tries++) {
        bool torn = false;
        char *s = read_once(have, max_cols, out_len, &torn);
        if (!torn) {
            return s;
        }
        free(s);
        ESP_LOGW(TAG, "a reply was written over while being made; again");
    }
    return NULL;
}

static char *read_once(const int64_t have[64], int max_cols, size_t *out_len, bool *torn)
{
    int wanted = 0;
    for (int g = 0; g < NPINS; g++) {
        if (have[g] != -2 && ((s_pins >> g) & 1)) {
            wanted++;
        }
    }
    if (wanted == 0) {
        return NULL;
    }
    /* The counters at one instant. The timer counts from zero at every tick,
     * so now less its count is when the last one was; the hardware sampling
     * says when its newest sample was. */
    uint64_t since = 0;
    portENTER_CRITICAL(&s_mux);
    int64_t now = esp_timer_get_time();
    bool hw = s_hw;
    if (!hw) {
        gptimer_get_raw_count(s_timer, &since);
    }
    uint32_t count = s_count, first = s_first, tick = s_tick;
    uint32_t cap = hw ? s_hw_cap : IO_HISTORY_COLS, base = s_hw_base;
    int64_t tick_at = hw ? s_hw_at : now - (int64_t) since;
    portEXIT_CRITICAL(&s_mux);
    if (cap < 64) {
        return NULL;                    /* the hardware's first buffer to come */
    }

    /* No more than this many, so the oldest copied stays clear of what is
     * being written over it while the copy is made: the tick's next slots,
     * or the DMA's next buffer. */
    const int most = hw ? (int) (cap - cap / 4) : IO_HISTORY_COLS - 128;
    if (max_cols <= 0 || max_cols > most) {
        max_cols = most;
    }
    /* At worst a character per column per pin, and a line's numbers. */
    char *out = malloc(48 + (size_t) wanted * ((size_t) max_cols + 48));
    if (out == NULL) {
        return NULL;
    }
    uint32_t avail = count - first;
    if (avail > cap) {
        avail = cap;
    }
    /* First, for each pin, which ticks it needs: the columns since the
     * reader's, and the two before them (see pend, below). */
    struct need { uint32_t from; bool reset, send; } need[NPINS] = { 0 };
    bool any = false;
    uint32_t oldest = count;            /* the oldest tick needed by any pin */
    for (int g = 0; g < NPINS; g++) {
        int64_t c = have[g];
        if (c == -2 || !((s_pins >> g) & 1)) {
            continue;
        }
        uint32_t from;
        bool reset;
        if (c >= (int64_t) (count - avail) && c <= (int64_t) count) {
            from = (uint32_t) c;
            reset = false;
        } else {
            from = count - (avail < (uint32_t) max_cols ? avail : (uint32_t) max_cols);
            reset = true;
        }
        if (from == count && !reset) {
            continue;
        }
        if (count - from > (uint32_t) max_cols) {
            from = count - max_cols;
            reset = true;
        }
        need[g] = (struct need) { from, reset, true };
        any = true;
        uint32_t lo = from >= first + 2 ? from - 2 : from > first ? from - 1 : from;
        if (lo < oldest) {
            oldest = lo;
        }
    }
    if (!any) {
        free(out);
        return NULL;
    }
    /* Then those ticks, copied out of the ring in one go, and checked at once:
     * torn if the tick has since written over the oldest copied (tick n goes
     * when tick n + IO_HISTORY_COLS is stored). Copying is well under a
     * millisecond; making the answer from the ring itself took long enough,
     * with several channels at a fast tick, for the ring to come round --
     * the answer was made again 67 times in a few minutes at 22 us. */
    uint32_t span = count - oldest;
    snap_t *cp = malloc((size_t) (span ? span : 1) * sizeof(snap_t));
    if (cp == NULL) {
        free(out);
        return NULL;
    }
    if (hw) {
        /* The hardware's samples, made into snapshots as the timer's are:
         * the channels' levels, and moved where a level changed. Only for
         * the columns sent, so the cost is a reply's, not a sample's. */
        const volatile uint8_t *r8 = (const volatile uint8_t *) s_ring;
        uint64_t prev = 0;
        for (uint32_t i = 0; i < span; i++) {
            uint8_t b = io_capture_sample((const uint8_t *) r8, (oldest + i - base) & (cap - 1));
            uint64_t v = s_lut[b];
            cp[i].in = v;
            cp[i].moved = i ? (v ^ prev) & s_hw_mask : 0;
            prev = v;
        }
    } else {
        const volatile snap_t *ring = s_ring;
        for (uint32_t i = 0; i < span; i++) {
            const volatile snap_t *s = &ring[(oldest + i) % IO_HISTORY_COLS];
            cp[i].in = s->in;
            cp[i].moved = s->moved;
        }
    }
    portENTER_CRITICAL(&s_mux);
    if (s_wcount - oldest > cap || s_first != first || s_hw != hw) {
        *torn = true;
    }
    portEXIT_CRITICAL(&s_mux);
    if (*torn) {
        free(cp);
        free(out);
        return NULL;
    }

    /* And the answer, from the copy, however long it takes. */
    size_t len = (size_t) sprintf(out, "t %lld %u\n", (long long) tick_at, (unsigned) tick);
    for (int g = 0; g < NPINS; g++) {
        if (!need[g].send) {
            continue;
        }
        uint32_t from = need[g].from;
        bool reset = need[g].reset;
        /* A column moved if its latch says so, or if its level differs from
         * the tick before (which the latch would have caught too, except on
         * the pins without one). The tick before is read too, when there is
         * one at this period. */
        len += (size_t) sprintf(out + len, "%d 0 ", g);
#define LVL(n)   ((unsigned) ((cp[(n) - oldest].in >> g) & 1))
#define LATCH(n) ((unsigned) ((cp[(n) - oldest].moved >> g) & 1))
#define REAL(n)  (!(cp[(n) - oldest].moved & SLOT_FILLED))
        unsigned prev = from > first ? LVL(from - 1) : 2;
        /* An edge that came after a tick read the latch but before it read
         * the levels shows twice: as this column's change of level, and as
         * the next tick's latch -- a column that moved and stayed, which is
         * a pulse, right after the real edge. A trigger would take it for
         * an edge the other way. So when a column changed level with no
         * latch, the next real tick's latch is that same edge, and is let
         * go. (A real pulse in that very tick goes with it: rare, and
         * better than a pulse that wasn't there.) The column before `from`
         * is worked out from the one before it. */
        unsigned pend = 0;
        if (from >= first + 2) {
            pend = LVL(from - 2) != LVL(from - 1) && !LATCH(from - 1);
        }
        unsigned run_code = 0;
        uint32_t run = 0;
        for (uint32_t n = from; n != count; n++) {
            unsigned lvl = LVL(n), latch = LATCH(n);
            unsigned ch = prev != 2 && lvl != prev;
            unsigned mv = (latch && !pend) || ch;
            /* A filled slot (a stall) passes the pending edge on to the
             * tick after it; a real one settles it. */
            if (REAL(n)) {
                pend = ch && !latch;
            }
            unsigned code = (mv << 1) | lvl;
            prev = lvl;
            if (run > 0 && code != run_code) {
                len += put_run(out + len, run_code, run);
                run = 0;
            }
            run_code = code;
            run++;
        }
        if (run > 0) {
            len += put_run(out + len, run_code, run);
        }
        /* The period, for a reader whose columns start at or before this
         * period's first: it hasn't been told it yet. */
        if (reset || from <= first) {
            len += (size_t) sprintf(out + len, " %u %u%s", (unsigned) tick,
                                    (unsigned) count, reset ? " r" : "");
        }
        out[len++] = '\n';
    }
#undef LVL
#undef LATCH
#undef REAL
    free(cp);
    out[len] = '\0';
    *out_len = len;
    return out;
}
