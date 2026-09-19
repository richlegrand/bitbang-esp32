/*
 * Step 0 of bringing audio up: prove the microphone works, alone.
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
 * The first block of raw samples is dumped in hex once, because the
 * wrong-half-of-the-word case is obvious there and easy to miss in a
 * summary: 0x1200 0x3400 reads very differently from 0x0012 0x0034.
 */

#include "audio_probe.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "board_config.h"

#if defined(CONFIG_BITBANG_AUDIO_PROBE) && defined(MIC_I2S_DIN_GPIO)
#define AUDIO_PROBE_SUPPORTED 1
#include "driver/i2s_std.h"
#endif

static const char *TAG = "audio_probe";

#if AUDIO_PROBE_SUPPORTED

/* 16 kHz because echo cancellation needs it and two-way audio is the obvious
 * next thing to want -- not because listening does. Picking 8 kHz now means
 * picking again later. See av-streaming-api.md. */
#define SAMPLE_RATE 16000

/* 20 ms per read, which is the frame size every codec under consideration
 * wants. Reading in the unit we will eventually send in means this step is
 * measuring the same thing the next one will. */
#define FRAME_SAMPLES (SAMPLE_RATE / 50)

static i2s_chan_handle_t s_rx;

/* Dump the first samples that are not all zero, rather than the first samples
 * full stop. The opening frame arrives before the DMA has filled and reads as
 * a row of 0x0000, which says nothing about how samples sit in their word --
 * and this dump exists for precisely that question. Returns true once it has
 * printed something worth looking at. */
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
        return false;
    }

    for (size_t i = 0; i < n && used + 7 < sizeof(line); i++) {
        used += snprintf(line + used, sizeof(line) - used, "0x%04x ",
                         (unsigned) (uint16_t) s[i]);
    }
    /* Arbitrary values are the healthy answer. All multiples of 256 means the
     * samples are sitting in the wrong half of their word. */
    ESP_LOGW(TAG, "first samples: %s", line);
    return true;
}

static void probe_task(void *arg)
{
    (void) arg;

    int16_t *frame = malloc(FRAME_SAMPLES * sizeof(int16_t));
    if (frame == NULL) {
        ESP_LOGE(TAG, "no memory for a capture frame");
        vTaskDelete(NULL);
        return;
    }

    bool dumped = false;
    int64_t sumsq = 0, sum = 0;
    int32_t peak = 0, lo = INT16_MAX, hi = INT16_MIN;
    uint32_t n = 0;

    for (;;) {
        size_t got = 0;
        esp_err_t err = i2s_channel_read(s_rx, frame,
                                         FRAME_SAMPLES * sizeof(int16_t),
                                         &got, pdMS_TO_TICKS(1000));
        if (err != ESP_OK) {
            /* Timing out here means the peripheral is enabled but no clock is
             * reaching the microphone, which is a wiring answer rather than a
             * signal one. */
            ESP_LOGE(TAG, "read failed: %s", esp_err_to_name(err));
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }

        size_t count = got / sizeof(int16_t);
        if (!dumped && count > 0) {
            dumped = dump_samples(frame, count);
        }

        for (size_t i = 0; i < count; i++) {
            int32_t v = frame[i];
            sum += v;
            sumsq += (int64_t) v * v;
            if (v < lo) lo = v;
            if (v > hi) hi = v;
            if (v < 0) v = -v;
            if (v > peak) peak = v;
        }
        n += count;

        if (n < SAMPLE_RATE) {
            continue;
        }

        double rms = sqrt((double) sumsq / (double) n);
        /* Referenced to full-scale amplitude, so a full-scale sine reads about
         * -3 rather than 0. The absolute number does not matter here; what is
         * being watched is whether it moves when you speak. Floored so silence
         * prints a bound instead of -inf. */
        double dbfs = rms > 0.0 ? 20.0 * log10(rms / 32768.0) : -120.0;

        ESP_LOGW(TAG, "%u samples: peak %d, rms %.0f (%.1f dBFS), "
                      "min %d, max %d, mean %.1f",
                 (unsigned) n, (int) peak, rms, dbfs,
                 (int) lo, (int) hi, (double) sum / (double) n);

        sumsq = sum = 0;
        peak = 0;
        lo = INT16_MAX;
        hi = INT16_MIN;
        n = 0;
    }
}

esp_err_t audio_probe_start(void)
{
    i2s_chan_config_t chan = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);

    esp_err_t err = i2s_new_channel(&chan, NULL, &s_rx);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_new_channel: %s", esp_err_to_name(err));
        return err;
    }

    i2s_std_config_t cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(SAMPLE_RATE),
        /* Mono takes the left slot. A MEMS microphone picks which slot it
         * drives from its L/R pin, so if this board strapped it right, a
         * correctly wired part reads as perfect silence. That is the first
         * thing to try if the numbers never move. */
        .slot_cfg = I2S_STD_PHILIP_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                       I2S_SLOT_MODE_MONO),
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

    ESP_LOGW(TAG, "microphone on bclk %d, ws %d, din %d at %d Hz mono",
             MIC_I2S_BCLK_GPIO, MIC_I2S_WS_GPIO, MIC_I2S_DIN_GPIO, SAMPLE_RATE);

    /* Low priority on purpose: this must not be what makes the camera miss a
     * frame, or the first measurement taken with it running is confounded. */
    if (xTaskCreate(probe_task, "audio_probe", 4096, NULL, 3, NULL) != pdPASS) {
        ESP_LOGE(TAG, "could not start the probe task");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

#else /* !AUDIO_PROBE_SUPPORTED */

esp_err_t audio_probe_start(void)
{
#ifndef CONFIG_BITBANG_AUDIO_PROBE
    return ESP_OK;              /* not asked for */
#else
    ESP_LOGW(TAG, "no microphone pins declared for this board; probe skipped");
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

#endif /* AUDIO_PROBE_SUPPORTED */
