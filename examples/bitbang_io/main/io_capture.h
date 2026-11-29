/*
 * Up to 8 pins sampled by hardware, for the scope's fast timebases: a
 * parallel capture peripheral, clocked by an MCPWM output at the period,
 * and DMA straight into a ring the caller owns. No interrupt per sample and
 * no copying: a core held off (Wi-Fi, a critical section) moves no sample,
 * and the CPU does nothing per sample at all. An interrupt at the end of
 * each of the ring's buffers says how far the DMA has got.
 *
 *   ESP32     I2S0 in camera mode, 8 data lines, two bytes a sample
 *   ESP32-S3  LCD_CAM's camera side, 8 data lines, one byte a sample
 *
 * Measured against the timer interrupt (bitbang_io used that alone before):
 * a 1 kHz PWM sampled at 20 us, with a 25 us critical section every 2 ms on
 * core 1 and flash reads on core 0. The capture's edges were 50 samples
 * apart every time, 16.7 million samples on the ESP32 with none lost; the
 * timer lost 66 ticks in 100,000 and drew edges a column off. (A first
 * version copied each buffer into the history by a task: about 0.28 us of a
 * core a sample, 21-28% at 1 us, and buffers lost while the task waited.)
 *
 * The clock needs a pad: the MCPWM output goes out on it and is read back
 * in as the capture's pixel clock, so whatever is wired to that pin sees a
 * square wave at the sample rate while a capture runs, and low otherwise.
 * Driven at the weakest drive strength, so a button to ground on it (the
 * BOOT button on GPIO 0) is a few milliamps, not a short. Which pin is a
 * setting (scope_clock).
 *
 * A pulse between two samples isn't seen: no latch, unlike the timer's
 * sampling. At the periods this is for, a column is one sample anyway.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "sdkconfig.h"

#define IO_CAPTURE_PINS        8
#define IO_CAPTURE_PERIOD_MIN  1         /* us: the history's unit */
#define IO_CAPTURE_PERIOD_MAX  1000      /* us: slower is the timer's, with
                                          * every pin's history and the latch */

#if CONFIG_IDF_TARGET_ESP32
#define IO_CAPTURE_BYTES_PER_SAMPLE 2
/* I2S camera mode puts two samples in a word: bits 16-23, then 0-7. */
static inline uint8_t io_capture_sample(const uint8_t *ring, uint32_t i)
{
    return ring[(i >> 1) * 4 + ((i & 1) ? 0 : 2)];
}
#else
#define IO_CAPTURE_BYTES_PER_SAMPLE 1
static inline uint8_t io_capture_sample(const uint8_t *ring, uint32_t i)
{
    return ring[i];
}
#endif

/* From the interrupt (IRAM), at the end of each buffer, or of several when
 * it was held off: `samples` more have been written, and the next sample
 * goes at ring position `next` (in samples). `lapped`: held off so long the
 * DMA may have come round on samples not yet counted, so what is in the
 * ring before `next` doesn't continue what was counted before. */
typedef void (*io_capture_filled_t)(uint32_t samples, uint32_t next, int64_t at_us,
                                    bool lapped);

/* The clock on clock_gpio, which must be able to drive; the samples into
 * ring (ring_bytes, internal DMA-capable RAM, word aligned). Once. */
esp_err_t io_capture_init(int clock_gpio, uint8_t *ring, size_t ring_bytes,
                          io_capture_filled_t filled);

/* Sample gpios[0..n-1] (n at most IO_CAPTURE_PINS; bit k of a sample is
 * gpios[k]) every period_us, from ring position 0, until io_capture_stop.
 * *ring_samples is how many samples the ring holds at this period: a power
 * of two, at least 4096. A capture running is stopped first. */
esp_err_t io_capture_start(uint32_t period_us, const int *gpios, int n,
                           uint32_t *ring_samples);

void io_capture_stop(void);

/* Since the last call: buffers filled, and times the DMA may have lapped. */
typedef struct {
    uint32_t buffers, laps;
} io_capture_load_t;
void io_capture_load(io_capture_load_t *ld);
