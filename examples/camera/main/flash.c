/*
 * The flash LED: a perceived brightness from 0 to 100 percent, by PWM.
 *
 * A brightness rather than a switch, because full power is the wrong default
 * for almost anything: the AI-Thinker's is a bright white LED behind a
 * transistor, blinding up close and hot when left on, and a dim fill is what
 * a camera on a shelf usually wants.
 *
 * Kept across a restart like the camera's other settings: a fill light set
 * for a camera on a shelf is part of how that camera is set up.
 *
 * LEDC timer 1 and channel 1: the camera driver's XCLK has timer 0 and
 * channel 0 (camera_server.c), in the same low-speed group.
 */
#include <math.h>
#include <stdio.h>

#include "driver/ledc.h"
#include "esp_log.h"

#include "bitbang_settings.h"
#include "flash.h"

static const char *TAG = "flash";

#define FLASH_TIMER     LEDC_TIMER_1
#define FLASH_CHANNEL   LEDC_CHANNEL_1
#define FLASH_MODE      LEDC_LOW_SPEED_MODE
/* 20 kHz, above hearing, so the LED and its driver can't whine. 11 bits is the
 * most the 80 MHz clock gives at that rate (80 MHz / 20 kHz = 4000 counts),
 * and the low end needs them: see duty_for. */
#define FLASH_BITS      LEDC_TIMER_11_BIT
#define FLASH_HZ        20000
#define FLASH_GAMMA     2.2f

static long s_percent;

static long flash_get(void) { return s_percent; }

/* The shortest pulse that lights the LED. Its transistor needs time to turn
 * on: on the AI-Thinker a duty of 3 (73 ns at 20 kHz) gave no light and 13
 * (317 ns) did (Nov 26). */
#define FLASH_FLOOR     10

/* The duty for a percent of perceived brightness. An LED's light is close to
 * linear in duty but the eye's response is not -- linear duty made the slider
 * do nearly everything in its first quarter -- so the percent goes through a
 * gamma of 2.2, the usual perceptual curve, from the floor to full: every
 * setting above 0 lights. 5 % comes out at 13 of 2047. */
static uint32_t duty_for(long percent)
{
    const uint32_t top = (1u << FLASH_BITS) - 1;
    if (percent <= 0) {
        return 0;
    }
    float x = powf((float) percent / 100.0f, FLASH_GAMMA);
    return FLASH_FLOOR + (uint32_t) lroundf(x * (float) (top - FLASH_FLOOR));
}

static esp_err_t flash_set(long v, char *err, size_t n)
{
    uint32_t duty = duty_for(v);
    esp_err_t e = ledc_set_duty(FLASH_MODE, FLASH_CHANNEL, duty);
    if (e == ESP_OK) {
        e = ledc_update_duty(FLASH_MODE, FLASH_CHANNEL);
    }
    if (e != ESP_OK) {
        snprintf(err, n, "the LED driver refused it: %s", esp_err_to_name(e));
        return e;
    }
    s_percent = v;
    return ESP_OK;
}

static const bitbang_setting_t FLASH[] = {
    {
        .key = "camera.flash", .type = BITBANG_SETTING_INT, .group = "Camera",
        /* A light to see by, for whoever is watching. */
        .guest = true,
        .section = "Flash", .name = "Flash", .unit = "%", .render = "slider",
        .hint = "The board's white LED, as a light for the picture. Bright and "
                "warm at full power",
        .min = 0, .max = 100, .step = 5, .defval = "0",
        .get_int = flash_get, .set_int = flash_set,
    },
};

esp_err_t flash_register(const camera_board_t *board)
{
    if (board->flash < 0) {
        return ESP_OK;
    }
    ledc_timer_config_t timer = {
        .speed_mode = FLASH_MODE, .timer_num = FLASH_TIMER,
        .duty_resolution = FLASH_BITS, .freq_hz = FLASH_HZ,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    esp_err_t e = ledc_timer_config(&timer);
    if (e != ESP_OK) {
        return e;
    }
    ledc_channel_config_t ch = {
        .gpio_num = board->flash, .speed_mode = FLASH_MODE,
        .channel = FLASH_CHANNEL, .timer_sel = FLASH_TIMER, .duty = 0,
    };
    e = ledc_channel_config(&ch);
    if (e != ESP_OK) {
        return e;
    }
    ESP_LOGI(TAG, "on GPIO %d", board->flash);
    return bitbang_settings_register_component(FLASH, sizeof(FLASH) / sizeof(FLASH[0]),
                                               BITBANG_SETTINGS_INIT_AS_FOUND);
}
