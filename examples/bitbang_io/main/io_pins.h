/*
 * The board's free pins: which they are, and setting and reading them.
 *
 * Which pins are offered is four layers, each only taking pins away (or,
 * the last, their outputs):
 *
 *   the chip      the GPIOs it has (SOC_GPIO_VALID_GPIO_MASK), and which can
 *                 drive (the ESP32's 34 to 39 are inputs only, without pulls)
 *   ESP-IDF       what it reserved by the time io_pins_init runs: flash and
 *                 PSRAM above all, and any driver already started
 *                 (esp_gpio_is_reserved). Not offered, not even shown.
 *   this file     what ESP-IDF doesn't reserve but the chip needs: the S3's
 *                 USB pins, the console's serial pins. Shown, with the reason.
 *   the board     what the caller says the board has wired (a camera, an SD
 *                 card). Offered as inputs only, with no pulls, as the
 *                 ESP32's 34 to 39 are: watched, never driven ("wired" in
 *                 the state).
 *
 * The board's LED is an ordinary pin here; the program leaves out BitBang's
 * LED switch, so the page is its only owner. A board whose LED a push-pull
 * high would burn (the ESP32-S3-EYE v2.1's, on GPIO 3, which must be open
 * drain) belongs in `reserved` for that board.
 *
 * Strapping pins are offered, with a note that the chip reads them at reset
 * to choose how it boots, pointing at its documentation. Setting one can't
 * affect a boot -- a reset puts every pin back before the chip reads them,
 * and nothing is saved -- but something wired to it that holds it the wrong
 * way at reset can.
 *
 * Nothing is driven until it is asked for: a pin no one has set stays as
 * reset left it, pulls and all, except that its input is turned on so it can
 * be read and drawn (io_history.h); and every pin is that way again after a
 * restart. An output that turns itself on at power-up is how something gets
 * damaged.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "cJSON.h"

typedef enum {
    IO_MODE_OFF = 0,        /* not driven: as at reset, or once set, an input
                             * with no pull */
    IO_MODE_INPUT,
    IO_MODE_INPUT_PULLUP,
    IO_MODE_INPUT_PULLDOWN,
    IO_MODE_OUTPUT,
    IO_MODE_PWM,            /* a square wave: frequency and duty cycle */
} io_mode_t;

/* PWM is the LED controller (LEDC) in low-speed mode, which both chips have:
 * 8 channels, so 8 PWM pins at once, and 4 timers, so 4 frequencies at once
 * -- pins at the same frequency share one. 10 Hz to 40 kHz: below 10 the
 * timer's divider runs out at the duty resolution used; above 40 kHz fewer
 * than 10 bits are left for the duty. */
#define IO_PWM_FREQ_MIN      10
#define IO_PWM_FREQ_MAX      40000
#define IO_PWM_FREQ_DEFAULT  1000
#define IO_PWM_DUTY_DEFAULT  50

typedef struct {
    /* Pins the board has wired to something, as a mask of GPIO numbers:
     * input only. */
    uint64_t    board_reserved;
    /* The scope's hardware sampling clock (io_capture.h), -1 none: shown,
     * not offered. Refused, with a warning, if it can't drive or ESP-IDF has
     * it. */
    int         scope_clock;
} io_pins_config_t;

esp_err_t io_pins_init(const io_pins_config_t *cfg);

/* The scope's clock pin as accepted by io_pins_init, -1 none. */
int io_pins_scope_clock(void);

/* Every pin the chip has and ESP-IDF didn't take, in GPIO order:
 *
 *   [{"gpio":4,"mode":"input_pullup","level":1,"period":10000,"out":true,
 *     "pulls":true, "strap":"...", "why":"..."}, ...]
 *
 * "level" and "period" (its history's, us) for an offered or watched pin;
 * "freq" (Hz) and "duty" (percent) for a PWM pin; "strap" for a strapping
 * pin; "why" for a pin shown but not offered; "wired" for one in `reserved`
 * (input only); "watch" for one with a why that can still be watched -- the
 * serial console's -- whose mode is always "input" and can't be set. The
 * caller frees it. */
cJSON *io_pins_state(void);

/* The pins the scope can show, as a mask of GPIO numbers: the offered ones
 * and the watched ones. After io_pins_init. */
uint64_t io_pins_offered(void);

/* ESP_ERR_INVALID_ARG for a pin that isn't offered, or a mode it can't take
 * (an output or PWM on an input-only pin, a pull on a pin without one).
 * IO_MODE_PWM starts at IO_PWM_FREQ_DEFAULT and IO_PWM_DUTY_DEFAULT, or
 * keeps what the pin had if it is PWM already. */
esp_err_t io_pins_set_mode(int gpio, io_mode_t mode);

/* Make the pin PWM at this frequency and duty, or change them on a PWM pin.
 * freq 0 keeps the pin's frequency, duty < 0 its duty. ESP_ERR_INVALID_ARG
 * for a frequency out of range or a duty above 100; ESP_ERR_NOT_FOUND when
 * all 8 channels are in use, or all 4 timers at other frequencies. */
esp_err_t io_pins_set_pwm(int gpio, uint32_t freq, int duty);

/* ESP_ERR_INVALID_STATE unless the pin is an output. */
esp_err_t io_pins_write(int gpio, int level);

/* "off", "input", "input_pullup", "input_pulldown", "output", "pwm"; and back, -1
 * for a name that isn't one. */
const char *io_mode_name(io_mode_t mode);
int io_mode_parse(const char *name);

/* "2,4,12-15" into a mask; ESP_ERR_INVALID_ARG for anything else, with the
 * mask as far as it got. Spaces are allowed around the numbers. */
esp_err_t io_pins_parse_list(const char *list, uint64_t *mask);

/* How a pin is set, as short text to keep and give back to io_pins_restore:
 * "output:1" (an output and its level), "pwm:1000:50" (frequency and duty),
 * "input_pullup" and the like, or "" for a pin that is off or not offered.
 * At most IO_PIN_TEXT_MAX bytes with the NUL. */
#define IO_PIN_TEXT_MAX 24
void io_pins_describe(int gpio, char *buf, size_t size);

/* Set a pin as io_pins_describe wrote it, as from the page: so one that
 * isn't offered here is refused (ESP_ERR_INVALID_ARG). An output starts low
 * and is then written, so it is never high for longer than asked. "" does
 * nothing. */
esp_err_t io_pins_restore(int gpio, const char *text);
