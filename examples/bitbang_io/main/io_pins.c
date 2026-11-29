/*
 * See io_pins.h for which pins are offered and why.
 */
#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_log.h"
#include "esp_private/esp_gpio_reserve.h"
#include "sdkconfig.h"
#include "soc/soc_caps.h"

#include "io_history.h"
#include "io_pins.h"

static const char *TAG = "io_pins";

#define NPINS 64

typedef struct {
    const char *why;        /* shown but not offered, and why */
    const char *strap;      /* a strapping pin: what it does at reset */
    bool        wired;      /* in `reserved`: input only, never driven */
    bool        watch;      /* has a why, but is watched: an input, never set */
    io_mode_t   mode;
    bool        set;        /* someone set it since boot */
    bool        shown;      /* the chip has it and ESP-IDF didn't take it */
    bool        idf;        /* the chip has it and ESP-IDF took it */
    int8_t      ch;         /* its LEDC channel while PWM, else -1 */
    int8_t      tm;         /* and its timer */
    uint8_t     duty;       /* PWM, percent */
    uint32_t    freq;       /* PWM, Hz */
} pin_t;

static pin_t s_pins[NPINS];
static SemaphoreHandle_t s_lock;
static int s_scope_clock = -1;

/* -- PWM: the LED controller's low-speed half, on both chips -- */

#define PWM_MODE      LEDC_LOW_SPEED_MODE
#define PWM_CHANNELS  8
#define PWM_TIMERS    4
/* Duty resolution at most 13 bits: 8192 steps is far finer than a percent,
 * and at 13 bits the divider still reaches 10 Hz from the 80 MHz clock. */
#define PWM_RES_MAX   13

static int8_t s_ch_gpio[PWM_CHANNELS];     /* which pin has each channel */
static struct {
    uint32_t freq;                          /* 0: free */
    uint32_t res;                           /* duty resolution, bits */
    int      users;
} s_tm[PWM_TIMERS];

/* -- this chip -- */

/* A pin the chip needs, and why; watch: its use still leaves it worth
 * watching -- shown as an input and offered to the scope, but never set. */
typedef struct { int gpio; const char *text; bool watch; } use_t;

/* The strapping pins, from the chip's datasheet (Strapping Pins), which the
 * chip reads at reset to choose how it boots. One note for all of them,
 * pointing at the datasheet, which says what each does better than a
 * tooltip can. Setting one from the page can't affect a boot: a reset puts
 * every pin back before the chip reads them, and nothing here is saved.
 * What can is something wired to it that holds it the wrong way while the
 * board resets. */
#if CONFIG_IDF_TARGET_ESP32S3
#define STRAP_NOTE "Strapping pin for selecting boot mode -- check ESP32-S3 documentation."
static const int STRAPS[] = { 0, 3, 45, 46 };
#elif CONFIG_IDF_TARGET_ESP32
#define STRAP_NOTE "Strapping pin for selecting boot mode -- check ESP32 documentation."
static const int STRAPS[] = { 0, 2, 5, 12, 15 };
#else
#error "bitbang_io knows the ESP32 and the ESP32-S3: add this chip's strapping pins"
#endif

/* Pins the chip needs that ESP-IDF doesn't reserve. */
static const use_t CHIP_USES[] = {
#if CONFIG_IDF_TARGET_ESP32S3
    /* The USB pins, whichever console is on: the web installer and idf.py
     * both flash through them on boards without a USB-serial chip. Not
     * watched: USB is far faster than the scope, and a slip here would take
     * the console and the flashing with it. */
    { 19, "USB (D-)", false },
    { 20, "USB (D+)", false },
#endif
#if CONFIG_IDF_TARGET_ESP32
    /* In the chip's mask, but bonded out only on the ESP32-PICO packages. */
    { 20, "Not on this chip's package", false },
#endif
/* The serial console's pins, watched: its own traffic on the scope. Their
 * input is turned on, which drives nothing and leaves the UART on them;
 * setting a mode would make them plain GPIOs and cut the console off, so
 * they have none. */
#if CONFIG_ESP_CONSOLE_UART_DEFAULT || CONFIG_ESP_CONSOLE_UART_CUSTOM
#if CONFIG_IDF_TARGET_ESP32S3
    { 43, "Serial console (TX)", true },
    { 44, "Serial console (RX)", true },
#elif CONFIG_IDF_TARGET_ESP32
    { 1,  "Serial console (TX)", true },
    { 3,  "Serial console (RX)", true },
#endif
#endif
};

/* Why ESP-IDF took a pin, as far as the chip says: it reserves the flash's
 * and PSRAM's pins (and a driver's, if one asks), and says only that they
 * are taken. On these chips the flash and PSRAM are on fixed pins. */
static const char *idf_why(int g)
{
#if CONFIG_IDF_TARGET_ESP32
    if (g >= 6 && g <= 11) {
        return "The flash chip's bus: in use by ESP-IDF, never offered";
    }
    if (g == 16 || g == 17) {
        return "The PSRAM's: in use by ESP-IDF, never offered";
    }
#elif CONFIG_IDF_TARGET_ESP32S3
    if (g >= 26 && g <= 32) {
        return "The flash and PSRAM bus: in use by ESP-IDF, never offered";
    }
    if (g >= 33 && g <= 37) {
        return "The octal PSRAM's: in use by ESP-IDF, never offered";
    }
#endif
    return "In use by ESP-IDF, never offered";
}

/* Whether the chip can drive the pin at all. */
static bool chip_can_drive(int g)
{
    return (SOC_GPIO_VALID_OUTPUT_GPIO_MASK >> g) & 1;
}

/* Whether the page may: not a pin the board has wired to something, which
 * is input only -- watched, never driven. */
static bool can_drive(int g)
{
    return chip_can_drive(g) && !s_pins[g].wired;
}

/* The ESP32's input-only pins have no pulls either, and a wired pin gets
 * none, which would be a second thing pulling on what the board has there;
 * every other pin has both. */
static bool has_pulls(int g)
{
    return can_drive(g);
}

/* -- setup -- */

esp_err_t io_pins_init(const io_pins_config_t *cfg)
{
    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }
    for (int c = 0; c < PWM_CHANNELS; c++) {
        s_ch_gpio[c] = -1;
    }
    int shown = 0, idf = 0;
    for (int g = 0; g < NPINS; g++) {
        s_pins[g].ch = -1;
        s_pins[g].tm = -1;
        if (!((SOC_GPIO_VALID_GPIO_MASK >> g) & 1)) {
            continue;
        }
        if (esp_gpio_is_reserved(BIT64(g))) {
            s_pins[g].idf = true;
            idf++;
            continue;
        }
        s_pins[g].shown = true;
        shown++;
    }
    for (size_t i = 0; i < sizeof(STRAPS) / sizeof(STRAPS[0]); i++) {
        s_pins[STRAPS[i]].strap = STRAP_NOTE;
    }
    for (size_t i = 0; i < sizeof(CHIP_USES) / sizeof(CHIP_USES[0]); i++) {
        s_pins[CHIP_USES[i].gpio].why = CHIP_USES[i].text;
        s_pins[CHIP_USES[i].gpio].watch = CHIP_USES[i].watch;
    }
    /* The board's wired pins: offered as inputs only, so what is on them
     * can be watched but nothing here drives it. */
    for (int g = 0; g < NPINS; g++) {
        if (s_pins[g].why == NULL && ((cfg->board_reserved >> g) & 1)) {
            s_pins[g].wired = true;
        }
    }
    /* Chosen for the scope's clock, so whatever the board has on it was
     * thought of -- a wired pin too; but not a pin the chip uses or one
     * that can't drive. */
    int c = cfg->scope_clock;
    if (c >= 0) {
        if (c >= NPINS || !s_pins[c].shown || !chip_can_drive(c) || s_pins[c].why != NULL) {
            ESP_LOGW(TAG, "scope_clock GPIO %d can't be the scope's clock; none", c);
        } else {
            s_pins[c].why = "The scope's clock, for its fast timebases (the scope_clock "
                            "setting): a square wave at the sample rate";
            s_pins[c].wired = false;
            s_pins[c].watch = false;
            s_scope_clock = c;
        }
    }
    ESP_LOGI(TAG, "%d pins shown, %d taken by ESP-IDF (flash, PSRAM, drivers)",
             shown, idf);
    return ESP_OK;
}

/* -- names -- */

static const char *const MODE_NAMES[] = {
    [IO_MODE_OFF]            = "off",
    [IO_MODE_INPUT]          = "input",
    [IO_MODE_INPUT_PULLUP]   = "input_pullup",
    [IO_MODE_INPUT_PULLDOWN] = "input_pulldown",
    [IO_MODE_OUTPUT]         = "output",
    [IO_MODE_PWM]            = "pwm",
};

const char *io_mode_name(io_mode_t mode)
{
    return (unsigned) mode < sizeof(MODE_NAMES) / sizeof(MODE_NAMES[0])
           ? MODE_NAMES[mode] : "?";
}

int io_mode_parse(const char *name)
{
    for (size_t i = 0; name && i < sizeof(MODE_NAMES) / sizeof(MODE_NAMES[0]); i++) {
        if (strcmp(name, MODE_NAMES[i]) == 0) {
            return (int) i;
        }
    }
    return -1;
}

esp_err_t io_pins_parse_list(const char *list, uint64_t *mask)
{
    *mask = 0;
    const char *p = list ? list : "";
    while (*p) {
        while (isspace((unsigned char) *p) || *p == ',') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        char *end;
        long a = strtol(p, &end, 10), b = a;
        if (end == p) {
            return ESP_ERR_INVALID_ARG;
        }
        p = end;
        while (isspace((unsigned char) *p)) {
            p++;
        }
        if (*p == '-') {
            p++;
            b = strtol(p, &end, 10);
            if (end == p) {
                return ESP_ERR_INVALID_ARG;
            }
            p = end;
        }
        if (a < 0 || b >= NPINS || a > b) {
            return ESP_ERR_INVALID_ARG;
        }
        for (long g = a; g <= b; g++) {
            *mask |= BIT64(g);
        }
        while (isspace((unsigned char) *p)) {
            p++;
        }
        if (*p != '\0' && *p != ',') {
            return ESP_ERR_INVALID_ARG;
        }
    }
    return ESP_OK;
}

/* -- state -- */

cJSON *io_pins_state(void)
{
    cJSON *arr = cJSON_CreateArray();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int g = 0; g < NPINS; g++) {
        const pin_t *p = &s_pins[g];
        if (p->idf) {
            /* A run of them with the same reason is one row: "6-11". */
            const char *why = idf_why(g);
            int to = g;
            while (to + 1 < NPINS && s_pins[to + 1].idf && idf_why(to + 1) == why) {
                to++;
            }
            cJSON *o = cJSON_CreateObject();
            cJSON_AddNumberToObject(o, "gpio", g);
            if (to > g) {
                cJSON_AddNumberToObject(o, "to", to);
            }
            cJSON_AddStringToObject(o, "why", why);
            cJSON_AddItemToArray(arr, o);
            g = to;
            continue;
        }
        if (!p->shown) {
            continue;
        }
        cJSON *o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "gpio", g);
        /* A watched pin is an input, whatever else it is: never set here. */
        cJSON_AddStringToObject(o, "mode", io_mode_name(p->watch ? IO_MODE_INPUT : p->mode));
        if (p->mode == IO_MODE_PWM) {
            cJSON_AddNumberToObject(o, "freq", p->freq);
            cJSON_AddNumberToObject(o, "duty", p->duty);
        }
        if (p->why == NULL || p->watch) {
            /* Every offered or watched pin's input is on (io_history_init),
             * so this is the pad, set or not. */
            cJSON_AddNumberToObject(o, "level", gpio_get_level(g));
            cJSON_AddNumberToObject(o, "period", io_history_period(g));
        }
        cJSON_AddBoolToObject(o, "out", can_drive(g));
        cJSON_AddBoolToObject(o, "pulls", has_pulls(g));
        if (p->wired) {
            cJSON_AddBoolToObject(o, "wired", true);
        }
        if (p->watch) {
            cJSON_AddBoolToObject(o, "watch", true);
        }
        if (p->strap) {
            cJSON_AddStringToObject(o, "strap", p->strap);
        }
        if (p->why) {
            cJSON_AddStringToObject(o, "why", p->why);
        }
        cJSON_AddItemToArray(arr, o);
    }
    xSemaphoreGive(s_lock);
    return arr;
}

/* -- setting -- */

static bool offered(int g)
{
    return g >= 0 && g < NPINS && s_pins[g].shown && s_pins[g].why == NULL;
}

int io_pins_scope_clock(void)
{
    return s_scope_clock;
}

uint64_t io_pins_offered(void)
{
    uint64_t m = 0;
    for (int g = 0; g < NPINS; g++) {
        if (offered(g) || (g < NPINS && s_pins[g].shown && s_pins[g].watch)) {
            m |= BIT64(g);
        }
    }
    return m;
}

/* All below run with s_lock held. */

/* Duty in timer counts. 1 << res is the whole period, which the LED
 * controller takes as always high, so 100% is fully on. */
static uint32_t duty_counts(int t, int duty)
{
    return (uint32_t) (((uint64_t) 1 << s_tm[t].res) * (uint32_t) duty / 100);
}

/* A pin's share of its timer goes; a timer nobody uses is free again, and
 * is reconfigured when next taken. */
static void timer_drop(pin_t *p)
{
    if (p->tm >= 0 && --s_tm[p->tm].users == 0) {
        s_tm[p->tm].freq = 0;
    }
    p->tm = -1;
}

/* Give back a PWM pin's channel and timer, leaving the pin low and the LED
 * controller off it. */
static void pwm_release(pin_t *p)
{
    if (p->ch < 0) {
        return;
    }
    ledc_stop(PWM_MODE, p->ch, 0);
    /* The LED controller reserved the pin and nothing of its gives it back;
     * without this, PWM on the same pin again warns of a conflict with
     * itself. */
    esp_gpio_revoke(BIT64(s_ch_gpio[p->ch]));
    timer_drop(p);
    s_ch_gpio[p->ch] = -1;
    p->ch = -1;
}

/* Which timer a pin would get for freq, without taking it: one already at
 * that frequency, else a free one, else the pin's own if it is alone on it.
 * -1 for none. */
static int timer_find(uint32_t freq, const pin_t *p)
{
    for (int t = 0; t < PWM_TIMERS; t++) {
        if (s_tm[t].freq == freq) {
            return t;
        }
    }
    for (int t = 0; t < PWM_TIMERS; t++) {
        if (s_tm[t].freq == 0) {
            return t;
        }
    }
    return p->tm >= 0 && s_tm[p->tm].users == 1 ? p->tm : -1;
}

/* Set timer t to freq, if it isn't already. */
static esp_err_t timer_set(int t, uint32_t freq)
{
    if (s_tm[t].freq == freq) {
        return ESP_OK;
    }
    {
        uint32_t res = ledc_find_suitable_duty_resolution(80000000, freq);
        if (res > PWM_RES_MAX) {
            res = PWM_RES_MAX;
        }
        ledc_timer_config_t tc = {
            .speed_mode = PWM_MODE,
            .duty_resolution = res,
            .timer_num = t,
            .freq_hz = freq,
            .clk_cfg = LEDC_USE_APB_CLK,
        };
        esp_err_t err = ledc_timer_config(&tc);
        if (err != ESP_OK) {
            return err;
        }
        s_tm[t].freq = freq;
        s_tm[t].res = res;
    }
    return ESP_OK;
}

static esp_err_t pwm_apply(int gpio, uint32_t freq, int duty)
{
    pin_t *p = &s_pins[gpio];
    bool was = p->mode == IO_MODE_PWM;
    if (freq == 0) {
        freq = was ? p->freq : IO_PWM_FREQ_DEFAULT;
    }
    if (duty < 0) {
        duty = was ? p->duty : IO_PWM_DUTY_DEFAULT;
    }
    if (freq < IO_PWM_FREQ_MIN || freq > IO_PWM_FREQ_MAX || duty > 100) {
        return ESP_ERR_INVALID_ARG;
    }

    /* Only the duty: no new timer or channel. */
    if (was && freq == p->freq) {
        ledc_set_duty(PWM_MODE, p->ch, duty_counts(p->tm, duty));
        ledc_update_duty(PWM_MODE, p->ch);
        p->duty = duty;
        return ESP_OK;
    }

    /* A new frequency, or a pin new to PWM. Find a timer and a channel
     * before changing anything, so a pin that can't be given them is left
     * as it was. A PWM pin keeps its channel. */
    int t = timer_find(freq, p);
    int ch = was ? p->ch : -1;
    for (int c = 0; c < PWM_CHANNELS && ch < 0; c++) {
        if (s_ch_gpio[c] < 0) {
            ch = c;
        }
    }
    if (t < 0 || ch < 0) {
        return ESP_ERR_NOT_FOUND;
    }
    if (was) {
        timer_drop(p);          /* frees its timer if it was alone on it */
    }
    esp_err_t err = timer_set(t, freq);
    if (err == ESP_OK) {
        ledc_channel_config_t cc = {
            .gpio_num = gpio,
            .speed_mode = PWM_MODE,
            .channel = ch,
            .timer_sel = t,
            .duty = duty_counts(t, duty),
            .hpoint = 0,
        };
        err = ledc_channel_config(&cc);
    }
    if (err != ESP_OK) {
        /* Out of the LED controller altogether; the caller sees the error. */
        if (was) {
            ledc_stop(PWM_MODE, ch, 0);
            esp_gpio_revoke(BIT64(gpio));
            s_ch_gpio[ch] = -1;
            p->ch = -1;
            p->mode = IO_MODE_OFF;
        }
        return err;
    }
    io_history_arm(gpio);       /* the LED controller turned its input off */
    s_tm[t].users++;
    s_ch_gpio[ch] = gpio;
    p->ch = ch;
    p->tm = t;
    p->freq = freq;
    p->duty = duty;
    p->mode = IO_MODE_PWM;
    p->set = true;
    return ESP_OK;
}

esp_err_t io_pins_set_pwm(int gpio, uint32_t freq, int duty)
{
    if (!offered(gpio) || !can_drive(gpio)) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = pwm_apply(gpio, freq, duty);
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "GPIO %d: pwm %u Hz %u%%%s", gpio, (unsigned) s_pins[gpio].freq,
             (unsigned) s_pins[gpio].duty, err == ESP_OK ? "" : " failed");
    return err;
}

esp_err_t io_pins_set_mode(int gpio, io_mode_t mode)
{
    if (!offered(gpio) || (unsigned) mode > IO_MODE_PWM) {
        return ESP_ERR_INVALID_ARG;
    }
    if (((mode == IO_MODE_OUTPUT || mode == IO_MODE_PWM) && !can_drive(gpio)) ||
        ((mode == IO_MODE_INPUT_PULLUP || mode == IO_MODE_INPUT_PULLDOWN) &&
         !has_pulls(gpio))) {
        return ESP_ERR_INVALID_ARG;
    }
    if (mode == IO_MODE_PWM) {
        return io_pins_set_pwm(gpio, 0, -1);
    }
    gpio_config_t c = {
        .pin_bit_mask = BIT64(gpio),
        /* Input always, so every pin reads back from the pad -- an output
         * what it is, not what was asked of it -- and off is an input with
         * no pull: not driven, and still drawn. */
        .mode = mode == IO_MODE_OUTPUT ? GPIO_MODE_INPUT_OUTPUT : GPIO_MODE_INPUT,
        .pull_up_en = mode == IO_MODE_INPUT_PULLUP,
        .pull_down_en = mode == IO_MODE_INPUT_PULLDOWN,
        .intr_type = GPIO_INTR_DISABLE,
    };
    xSemaphoreTake(s_lock, portMAX_DELAY);
    /* Off the LED controller first; gpio_config then routes the pin back to
     * plain GPIO. */
    pwm_release(&s_pins[gpio]);
    /* An output starts low: whatever the pin did before, it doesn't jump
     * high on becoming one. */
    if (mode == IO_MODE_OUTPUT) {
        gpio_set_level(gpio, 0);
    }
    esp_err_t err = gpio_config(&c);
    io_history_arm(gpio);       /* gpio_config cleared the latch's setting */
    if (err == ESP_OK) {
        s_pins[gpio].mode = mode;
        s_pins[gpio].set = true;
    }
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "GPIO %d: %s%s", gpio, io_mode_name(mode),
             err == ESP_OK ? "" : " failed");
    return err;
}

void io_pins_describe(int g, char *buf, size_t size)
{
    buf[0] = '\0';
    if (!offered(g)) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const pin_t *p = &s_pins[g];
    if (p->set && p->mode == IO_MODE_PWM) {
        snprintf(buf, size, "pwm:%u:%u", (unsigned) p->freq, (unsigned) p->duty);
    } else if (p->set && p->mode == IO_MODE_OUTPUT) {
        snprintf(buf, size, "output:%d", gpio_get_level(g));
    } else if (p->set && p->mode != IO_MODE_OFF) {
        snprintf(buf, size, "%s", io_mode_name(p->mode));
    }
    xSemaphoreGive(s_lock);
}

esp_err_t io_pins_restore(int g, const char *text)
{
    if (text == NULL || text[0] == '\0') {
        return ESP_OK;
    }
    char one[IO_PIN_TEXT_MAX];
    if (strlen(text) >= sizeof one) {
        return ESP_ERR_INVALID_ARG;
    }
    strcpy(one, text);
    char *save = NULL;
    char *m_s = strtok_r(one, ":", &save);
    char *a_s = strtok_r(NULL, ":", &save);
    char *b_s = strtok_r(NULL, ":", &save);
    int mode = io_mode_parse(m_s);
    if (mode == IO_MODE_PWM && a_s && b_s) {
        return io_pins_set_pwm(g, (uint32_t) strtoul(a_s, NULL, 10), atoi(b_s));
    }
    if (mode < 0 || mode == IO_MODE_PWM) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = io_pins_set_mode(g, (io_mode_t) mode);
    if (err == ESP_OK && mode == IO_MODE_OUTPUT && a_s) {
        err = io_pins_write(g, atoi(a_s));
    }
    return err;
}

esp_err_t io_pins_write(int gpio, int level)
{
    if (!offered(gpio)) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = s_pins[gpio].mode == IO_MODE_OUTPUT
                    ? gpio_set_level(gpio, level ? 1 : 0)
                    : ESP_ERR_INVALID_STATE;
    xSemaphoreGive(s_lock);
    return err;
}
