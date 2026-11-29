/*
 * The offered pins' recent history, sampled on a timer, for the page to
 * draw: one column per sample period, the newest IO_HISTORY_COLS kept.
 *
 * One period for every pin, which the page asks for: the timebase's span
 * divided by the scope's width in pixels. Each tick of a hardware timer
 * stores the GPIO block's registers as they are -- every pin's level, and
 * which pins moved since the last tick -- in one ring: 16 bytes a tick for
 * all the pins at once, so the tick's cost doesn't grow with how many pins
 * are followed. Each pin's columns are pulled out of those when the page
 * asks, in a task, and only for the pins it asks for.
 *
 * "Moved" comes from the GPIO block's interrupt status, which latches an
 * edge in hardware even with the pin's interrupt never routed to a CPU
 * (measured on the ESP32: a pulse of two back-to-back register writes, tens
 * of nanoseconds, latched). So a pulse far shorter than a column still
 * shows -- as a column that moved and came back -- though the column can't
 * say how many times. The exception is the ESP32's GPIO 36 and 39, whose
 * inputs the chip itself pulls low for about 80 ns whenever Wi-Fi or the
 * ADC powers up (the ESP32's errata, 3.11): their latch would always be set,
 * so they show only a change of level between samples.
 *
 * Every tick is numbered from boot. A reader says the number it has
 * reached; io_history_read gives it the columns since. When the period
 * changes the numbering carries on, but the ticks before the change are
 * dropped, since they were a different length.
 *
 * At the fast periods, when the board has a pin for it (the scope_clock
 * setting), the scope's channels are sampled by hardware instead
 * (io_capture.h): up to IO_CAPTURE_PINS of them, at the crystal's pace with
 * no interrupt per sample, so a core held off moves no column. The DMA
 * writes the ring's memory itself, a byte or two a sample, and the samples
 * are made into columns only for a reply; the same answers. Only the
 * channels have history while it runs (any other pin reads low), and a
 * column moved if its level changed, with no latch. Switching between the
 * two starts the columns again, as a new period does.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "io_capture.h"

/* Ticks kept: two screens and some, so a reader that fell behind gets a
 * whole capture's worth in one piece -- a trigger anywhere in the first
 * screen with the window after it. 16 bytes each, in internal RAM: 32 KB
 * (io_history.c says why not PSRAM). */
#define IO_HISTORY_COLS        2048
#define IO_HISTORY_PERIOD_MIN  20             /* us: the timer's fastest tick (being
                                               * measured: see io_history_stats) */
#define IO_HISTORY_PERIOD_MAX  3600000000u    /* us: 1 h, 5 h/div across 50
                                               * pixels; 85 days of history */
#define IO_HISTORY_PERIOD_DEF  10000          /* us, until the page asks */

/* The pins to follow, as a mask of GPIO numbers. Turns on each one's input
 * (nothing is driven) and its latch, and starts the timer. clock_gpio is the
 * hardware sampling's clock pin, or -1 for the timer alone. Once. */
esp_err_t io_history_init(uint64_t pins, int clock_gpio);

/* The scope's channels, in its order: the pins the hardware sampling takes,
 * when there are no more than IO_CAPTURE_PINS of them. */
void io_history_set_channels(const int *gpios, int n);

/* Again after anything that reconfigures a followed pin (gpio_config
 * clears the latch's setting, and the LED controller turns the pin's input
 * off). */
void io_history_arm(int gpio);

/* Sample every followed pin every period_us, clamped to the limits above --
 * or, with a clock pin for the hardware sampling, down to
 * IO_CAPTURE_PERIOD_MIN, which it takes when it can (at most
 * IO_CAPTURE_PINS channels) and the timer's 20 us when it can't. */
esp_err_t io_history_set_period(uint32_t period_us);

/* The fastest period io_history_set_period takes, us: what the page may
 * offer. */
uint32_t io_history_period_min(void);

/* The tick's cost since the last call, in CPU cycles: its work once it has
 * the lock, and its wait for the lock (the reader holds it briefly). From
 * the handler's first line, so the interrupt's entry and exit, and the timer
 * driver's own handling, are on top. */
typedef struct {
    uint32_t ticks, tick_us;
    uint32_t work_avg, work_max, wait_avg, wait_max;
    uint32_t late;          /* slots filled in for ticks the interrupt missed */
    uint32_t gap_max;       /* the longest gap between two, cycles */
    bool hardware;          /* sampled by hardware: then only these below */
    uint32_t expected;      /* ticks the time since the last call holds */
    uint32_t buffers;       /* buffers the hardware sampling filled */
    uint32_t laps;          /* times its interrupt was held off so long the
                             * DMA may have come round: the columns started
                             * again */} io_history_stats_t;
void io_history_stats(io_history_stats_t *st);

/* The period a pin is sampled at, us; 0 for a pin not followed. */
uint32_t io_history_period(int gpio);

/* Each wanted pin's columns since the reader's: have[gpio] is the number of
 * the next column it lacks, -1 for none yet, or -2 for a pin it doesn't
 * want; at most max_cols per pin. A reader further behind than that (at a
 * fast tick its round trip is longer than the ring) gets the newest
 * max_cols, in one piece, marked to start again: there is a gap before
 * them, and it takes them as a capture of its own. Text, a line each, kept
 * small because it is asked for many times a second:
 *
 *   t 351266104 15773           when the last tick was (us since boot) and
 *                               the tick (us)
 *   13 0 a37                    a pin with new columns: its GPIO, how many
 *                               ticks ago its newest column was (always 0
 *                               now that every pin is sampled every tick),
 *                               and the columns since the reader's
 *   4 0 cdcdcd 15773 1234 r     the same, with the period (us) and the number
 *                               after the newest column, when the reader
 *                               doesn't know the period yet; "r" when the
 *                               reader's columns don't continue into these
 *                               (it fell behind, or had none) and it should
 *                               start the channel again
 *
 * Columns run-length coded: a letter, a low, b high, c moved and ending low,
 * d moved and ending high, then how many if more than one. A pin with
 * nothing new has no line. The tick time puts each column on the device's
 * clock. A reply is whole: if the tick wrote over any column while it was
 * being made, it is made again. The caller frees it; NULL if no pin has
 * anything new. */
char *io_history_read(const int64_t have[64], int max_cols, size_t *len);

/* The trigger, in the device: every sample of gpio looked at as it comes,
 * for the first edge after it is armed, and the window around it kept --
 * pre columns before the trigger's and the rest of cols after -- as the
 * newest capture. Once per arming; the page arms it again for the next.
 * For the page's normal and single modes: its own trigger sees only what
 * it is sent, at a fast period a sliver of the signal (io_history.c). */
#define IO_TRIGGER_COLS_MAX 1024
typedef enum { IO_EDGE_RISING, IO_EDGE_FALLING, IO_EDGE_EITHER } io_edge_t;
/* from: the sample to look from, the newest the page had when it armed --
 * so an edge between then and the arming's arriving, the network's 50-100
 * ms, still counts -- or -1 for from now. Clamped to what the ring still
 * holds, and to after the last capture's window, so normal's arming again
 * at once doesn't catch the same edge twice. */
esp_err_t io_history_trigger(int gpio, io_edge_t edge, uint32_t pre, uint32_t cols,
                             int64_t from);
void io_history_trigger_off(void);

/* The newest capture's number, 0 for none yet: a capture newer than this
 * answers an arming made now. */
uint32_t io_history_capture_id(void);

/* The newest capture, if it isn't number `after` (0: none yet), with lines
 * for those of `pins` it has:
 *
 *   c 7 351266104.5 351267000.0 1 90 896
 *                             its number; the trigger's instant and when
 *                             the last column ended (us since boot, on the
 *                             device's clock); the period (us); columns
 *                             before the trigger's; columns in all
 *   k 13 a90db12...           a pin: its GPIO, then its columns, coded as
 *                             in io_history_read
 *
 * The caller frees it; NULL if there is no newer one. */
char *io_history_capture(uint32_t after, uint64_t pins, size_t *len);
