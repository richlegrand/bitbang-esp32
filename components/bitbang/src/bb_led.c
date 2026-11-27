/*
 * The board's LED, on the Device tab: which pin it is on, which way round it
 * lights, whether the pin may only be pulled low, and a switch. Every BitBang
 * device has the four settings; with no pin, the default, nothing is driven
 * and the switch says why.
 *
 * The pin and its polarity are settings so that one image serves every board
 * of a chip: the web installer stores them from the board picked by its photo
 * (led.pin, led.active_low in its board profile), and an idf.py build takes
 * them from menuconfig (BITBANG_LED_GPIO, BITBANG_LED_ACTIVE_LOW), which are
 * the defaults. A pin change applies at once.
 *
 * Two halves: drive() and attach() know a pin and a polarity and nothing
 * else; the settings below are what hand them one.
 */
#include <stdio.h>

#include "driver/gpio.h"
#include "esp_log.h"
#include "sdkconfig.h"
#include "soc/soc_caps.h"

#include "bitbang_settings.h"
#include "bb_led.h"

static const char *TAG = "bb_led";

static long s_pin = CONFIG_BITBANG_LED_GPIO;
#if CONFIG_BITBANG_LED_ACTIVE_LOW
static bool s_low = true;
#else
static bool s_low = false;
#endif
static bool s_on;
static bool s_od;               /* open drain: high is let go, never driven */

/* -- the LED -- */

static void drive(void)
{
    if (s_pin >= 0) {
        gpio_set_level((gpio_num_t) s_pin, s_on != s_low);
    }
}

/* Push-pull, or open drain for an LED that a pin driven high could burn. The
 * ESP32-S3-EYE's, on GPIO 3, is one: it lights when the pin is let go and
 * goes dark when the pin pulls it low, and Espressif's guide says GPIO 3
 * "must be set up in open-drain mode. Pulling GPIO3 up may burn the LED"
 * (v2.1 boards have no resistor in its way; v2.2 added R83). Espressif's own
 * firmware drives it open drain, 1 for on. So this is a third fact about the
 * wiring, beside the pin and which way round, not a consequence of either. */
static void set_mode(void)
{
    if (s_pin >= 0) {
        gpio_set_direction((gpio_num_t) s_pin,
                           s_od ? GPIO_MODE_OUTPUT_OD : GPIO_MODE_OUTPUT);
    }
}

/* Lets go of the old pin, takes the new one as an output, and lights it as
 * the switch says. -1 is no LED. */
static void attach(long pin)
{
    if (s_pin >= 0) {
        gpio_reset_pin((gpio_num_t) s_pin);
    }
    s_pin = pin;
    if (s_pin >= 0) {
        gpio_reset_pin((gpio_num_t) s_pin);
        /* The level before the mode, so the pin never drives the old level
         * for a moment in the new mode. */
        drive();
        set_mode();
    }
}

/* -- the settings -- */

static long pin_get(void) { return s_pin; }
static bool low_get(void) { return s_low; }
static bool on_get(void)  { return s_on; }
static bool od_get(void)  { return s_od; }

static esp_err_t pin_set(long v, char *err, size_t n)
{
    if (v >= 0 && !GPIO_IS_VALID_OUTPUT_GPIO(v)) {
        snprintf(err, n, "GPIO %ld can't drive an LED on this chip", v);
        return ESP_ERR_INVALID_ARG;
    }
    if (v != s_pin) {
        attach(v);
        if (v >= 0) {
            ESP_LOGI(TAG, "on GPIO %ld", v);
        } else {
            ESP_LOGI(TAG, "none");
        }
    }
    return ESP_OK;
}

static esp_err_t low_set(bool v, char *err, size_t n)
{
    (void) err;
    (void) n;
    s_low = v;
    drive();
    return ESP_OK;
}

static esp_err_t od_set(bool v, char *err, size_t n)
{
    (void) err;
    (void) n;
    s_od = v;
    set_mode();
    return ESP_OK;
}

static esp_err_t on_set(bool v, char *err, size_t n)
{
    (void) err;
    (void) n;
    s_on = v;
    drive();
    return ESP_OK;
}

static void needs_pin(bitbang_setting_view_t *v)
{
    if (s_pin < 0) {
        v->enabled = false;
        v->why = "no LED pin set";
    }
}

/* Declaration order is application order at registration: the pin, then
 * which way round, then how it's driven, then on or off. The switch is last
 * and starts off, so until open drain is in place the pin can only be driven
 * to off -- low for an LED that doesn't light when low, which is the safe
 * level for the S3-EYE's. */
static const bitbang_setting_t LED[] = {
    {
        .key = "led.pin", .type = BITBANG_SETTING_INT, .group = "Device",
        .section = "LED", .name = "LED pin",
        .hint = "The GPIO the board's LED is on, or -1 for none. A wrong one "
                "drives a pin that may be wired to something else",
        .min = -1, .max = SOC_GPIO_PIN_COUNT - 1, .step = 1, .config = true,
        .get_int = pin_get, .set_int = pin_set,
    },
    {
        .key = "led.active_low", .type = BITBANG_SETTING_BOOL, .group = "Device",
        .section = "LED", .name = "Lights when low",
        .hint = "On for an LED wired to the supply, which lights when its pin "
                "is driven low (the XIAO's, the ESP32-CAM's red one)",
        .config = true,
        .get_bool = low_get, .set_bool = low_set, .refine = needs_pin,
    },
    {
        .key = "led.open_drain", .type = BITBANG_SETTING_BOOL, .group = "Device",
        .section = "LED", .name = "Open drain",
        .hint = "Never drive the pin high, only let it go: for an LED that a "
                "pin driven high could burn (the ESP32-S3-EYE's)",
        .config = true,
        .get_bool = od_get, .set_bool = od_set, .refine = needs_pin,
    },
    {
        .key = "led.on", .type = BITBANG_SETTING_BOOL, .group = "Device",
        .section = "LED", .name = "LED",
        .get_bool = on_get, .set_bool = on_set, .refine = needs_pin,
    },
};

esp_err_t bb_led_register_settings(void)
{
    /* The build's pin first, so that a stored one replacing it at
     * registration lets go of a pin that was really taken. */
    long pin = s_pin;
    s_pin = -1;
    attach(pin);
    return bitbang_settings_register_component(LED, sizeof(LED) / sizeof(LED[0]),
                                               BITBANG_SETTINGS_INIT_AS_FOUND);
}
