/*
 * The settings tour: every kind of setting BitBang can put on a page, in the
 * order you would want to learn them.
 *
 * Read this file top to bottom alongside the page. Each tab teaches one idea,
 * and each row carries a `hint` naming the field that produces what you see.
 * A real table uses hints sparingly -- they are the one field nothing checks,
 * so they drift from what the code does -- but here the hints are the point.
 *
 * The shape is the same for every setting:
 *
 *   - storage: a variable, or the hardware register it stands for
 *   - a getter that reads it and a setter that writes it, or refuses with a
 *     reason the page shows as is
 *   - one entry in TABLE at the bottom, which says how to render it
 *
 * Nothing here reaches hardware, and a few values show up beside the settings
 * on the device's page (web/index.html) so you can see a write take effect.
 * Everything else is a plain variable standing in for whatever your own device
 * would control.
 *
 * Every setter and action logs what it was given and what it did, so the
 * serial console shows each callback as it runs. Getters and refine hooks do
 * not: they run on every read of the page, and the page re-reads on its own,
 * so they would flood the console.
 *
 * This is also the device the settings page is tested against, so every case
 * the page can render is declared somewhere below. Keep it that way when
 * adding to it.
 */
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "cJSON.h"
#include "bitbang_settings.h"

static const char *TAG = "settings_tour";

/* `quality` on the first tab depends on `mode` on the third, so its refine hook
 * needs mode's getter before mode is defined. */
static const char *mode_get(void);

/* Writing another setting from a setter goes through bitbang_settings_set
 * rather than straight into its variable: that checks the value against the
 * declaration, runs its setter and saves it to flash, exactly as if it had come
 * from the page. A direct write would be lost at the next reboot. */
static void set_int(const char *key, long v)
{
    char err[BITBANG_SETTINGS_ERR_MAX];
    cJSON *n = cJSON_CreateNumber((double) v);
    if (bitbang_settings_set(key, n, err, sizeof(err)) != ESP_OK) {
        ESP_LOGW(TAG, "%s = %ld refused: %s", key, v, err);
    }
    cJSON_Delete(n);
}

static void set_str(const char *key, const char *v)
{
    char err[BITBANG_SETTINGS_ERR_MAX];
    cJSON *s = cJSON_CreateString(v);
    if (bitbang_settings_set(key, s, err, sizeof(err)) != ESP_OK) {
        ESP_LOGW(TAG, "%s = %s refused: %s", key, v, err);
    }
    cJSON_Delete(s);
}

/* -- Basics: the four value types, ranges, steps and refusals -- */

/* A bool: a getter and a setter, nothing more. The registry has already
 * checked the type, so a bool setter rarely has anything to refuse. */
static bool s_enabled = true;

static bool enabled_get(void) { return s_enabled; }

static esp_err_t enabled_set(bool v, char *err, size_t errlen)
{
    (void) err; (void) errlen;
    ESP_LOGI(TAG, "enabled_set(%s)", v ? "true" : "false");
    s_enabled = v;
    return ESP_OK;
}

/* An int with a range. The registry refuses anything outside min..max before
 * the setter runs, so the setter never sees an out-of-range value. */
static long s_quality = 12;

static long quality_get(void) { return s_quality; }

static esp_err_t quality_set(long v, char *err, size_t errlen)
{
    (void) err; (void) errlen;
    ESP_LOGI(TAG, "quality_set(%ld)", v);
    s_quality = v;
    return ESP_OK;
}

/* A range that depends on another setting. A declaration is static, so it
 * cannot say "20 in eco mode, 63 otherwise". A refine hook can: it is called
 * every time the page asks, and adjusts this moment's copy of the declaration.
 * Writes are checked against the refined range too, so 40 is refused in eco
 * mode rather than accepted. */
#define ECO_QUALITY_MAX 20

static void quality_refine(bitbang_setting_view_t *v)
{
    if (strcmp(mode_get(), "eco") == 0) {
        v->max = ECO_QUALITY_MAX;
        v->unit = "eco";
    }
}

/* An int with a step. The registry checks the range but not the step, so the
 * setter rounds -- and the reply carries what it stored. The page shows what
 * came back, so a slider dragged to 1150 lands on 1100 and says so. Rounding
 * is kinder than refusing: `step` already told the page the value is coarse. */
static long s_interval = 1000;

static long interval_get(void) { return s_interval; }

static esp_err_t interval_set(long v, char *err, size_t errlen)
{
    (void) err; (void) errlen;
    s_interval = (v / 100) * 100;
    ESP_LOGI(TAG, "interval_set(%ld): stored %ld", v, s_interval);
    return ESP_OK;
}

/* An int with no range: min, max and step all left at zero. The page renders a
 * plain number field, since it has nothing to bound a slider with, and the
 * setter enforces what rules there are. */
static long s_budget = 1048576;

static long budget_get(void) { return s_budget; }

static esp_err_t budget_set(long v, char *err, size_t errlen)
{
    ESP_LOGI(TAG, "budget_set(%ld)", v);
    if (v < 0) {
        snprintf(err, errlen, "a budget cannot be negative");
        ESP_LOGW(TAG, "  refused: %s", err);
        return ESP_FAIL;
    }
    s_budget = v;
    return ESP_OK;
}

/* A string. `maxlen` is checked before the setter runs; anything else is the
 * setter's to refuse, and its message is all the guidance the person typing
 * gets, so make it say what to do instead. This one is the device page's
 * heading. */
static char s_label[32] = "tour";

static const char *label_get(void) { return s_label; }

static esp_err_t label_set(const char *v, char *err, size_t errlen)
{
    ESP_LOGI(TAG, "label_set(\"%s\")", v);
    if (v[0] == '\0') {
        snprintf(err, errlen, "a label cannot be empty");
        ESP_LOGW(TAG, "  refused: %s", err);
        return ESP_FAIL;
    }
    if (strchr(v, ' ') != NULL) {
        snprintf(err, errlen, "no spaces -- try a dash");
        ESP_LOGW(TAG, "  refused: %s", err);
        return ESP_FAIL;
    }
    strlcpy(s_label, v, sizeof(s_label));
    return ESP_OK;
}

/* -- Conditional: a setting that switches others on and off -- */

/* A manual gain means nothing while automatic gain is on, and a ceiling for
 * automatic gain means nothing while it is off. Both are refine hooks that set
 * `enabled = false` with a reason: the row stays on the page, greyed, with the
 * reason beside it, so nobody hunts for a control that vanished.
 *
 * Disabled is advice, not a lock. A write to a disabled row is still accepted
 * and stored, because the stored manual gain is what takes effect the moment
 * automatic gain goes off. A setting that really must refuse returns
 * ESP_ERR_INVALID_STATE from its own setter. */
static bool s_auto_gain = true;

static bool auto_gain_get(void) { return s_auto_gain; }

static esp_err_t auto_gain_set(bool v, char *err, size_t errlen)
{
    (void) err; (void) errlen;
    ESP_LOGI(TAG, "auto_gain_set(%s)", v ? "true" : "false");
    s_auto_gain = v;
    /* The rows that change are the other two, and the page cannot know that.
     * invalidate tells it to re-read. NULL re-reads every tab; a group name
     * would re-read only that one. */
    bitbang_settings_invalidate(NULL);
    return ESP_OK;
}

static long s_gain = 8;

static long gain_get(void) { return s_gain; }

static esp_err_t gain_set(long v, char *err, size_t errlen)
{
    (void) err; (void) errlen;
    ESP_LOGI(TAG, "gain_set(%ld)%s", v,
             s_auto_gain ? ": stored, used when automatic gain goes off" : "");
    s_gain = v;
    return ESP_OK;
}

static void gain_refine(bitbang_setting_view_t *v)
{
    if (s_auto_gain) {
        v->enabled = false;
        v->why = "automatic gain is on";
    }
}

static long s_ceiling = 16;

static long ceiling_get(void) { return s_ceiling; }

static esp_err_t ceiling_set(long v, char *err, size_t errlen)
{
    (void) err; (void) errlen;
    ESP_LOGI(TAG, "ceiling_set(%ld)", v);
    s_ceiling = v;
    return ESP_OK;
}

static void ceiling_refine(bitbang_setting_view_t *v)
{
    if (!s_auto_gain) {
        v->enabled = false;
        v->why = "only applies while automatic gain is on";
    }
}

/* -- Choices: enums, and a setter that moves other settings -- */

/* An enum: a NULL-terminated list of strings. The registry refuses anything
 * not on the list, so the setter only stores. */
static const char *const MODES[] = { "eco", "balanced", "turbo", NULL };

static char s_mode[16] = "balanced";

static const char *mode_get(void) { return s_mode; }

static esp_err_t mode_set(const char *v, char *err, size_t errlen)
{
    (void) err; (void) errlen;
    ESP_LOGI(TAG, "mode_set(\"%s\")", v);
    strlcpy(s_mode, v, sizeof(s_mode));

    /* Eco narrows quality's range, and its current value may now be outside
     * it. Bringing it back inside is this setter's job: refine describes the
     * range, it does not change values. */
    if (strcmp(s_mode, "eco") == 0 && s_quality > ECO_QUALITY_MAX) {
        set_int("quality", ECO_QUALITY_MAX);
    }

    /* quality's range, and maybe its value, just changed on another tab. */
    bitbang_settings_invalidate(NULL);
    return ESP_OK;
}

/* The same type shown as radio buttons. The only difference is `render`. This
 * one aligns the device page's heading. */
static const char *const ALIGNMENTS[] = { "left", "center", "right", NULL };

static char s_alignment[16] = "left";

static const char *alignment_get(void) { return s_alignment; }

static esp_err_t alignment_set(const char *v, char *err, size_t errlen)
{
    (void) err; (void) errlen;
    ESP_LOGI(TAG, "alignment_set(\"%s\")", v);
    strlcpy(s_alignment, v, sizeof(s_alignment));
    return ESP_OK;
}

/* A preset: choosing one writes three other settings, two of them on another
 * tab, then calls invalidate so the page shows their new values at once. */
static const char *const PRESETS[] = { "custom", "portrait", "landscape", NULL };

static char s_preset[16] = "custom";

static const char *preset_get(void) { return s_preset; }

static esp_err_t preset_set(const char *v, char *err, size_t errlen)
{
    (void) err; (void) errlen;
    ESP_LOGI(TAG, "preset_set(\"%s\")", v);
    strlcpy(s_preset, v, sizeof(s_preset));

    if (strcmp(v, "portrait") == 0) {
        set_int("quality", 8);
        set_int("interval", 2000);
        set_str("alignment", "center");
    } else if (strcmp(v, "landscape") == 0) {
        set_int("quality", 20);
        set_int("interval", 500);
        set_str("alignment", "left");
    } else {
        return ESP_OK;              /* "custom" moves nothing */
    }

    bitbang_settings_invalidate(NULL);
    return ESP_OK;
}

/* -- Guarded: flags that change what the page will do -- */

/* `secret`: the page masks the value, and export leaves it out, so a backup
 * file cannot leak it. */
static char s_token[64];

static const char *token_get(void) { return s_token; }

static esp_err_t token_set(const char *v, char *err, size_t errlen)
{
    /* A secret's value is never logged either, only its length. */
    ESP_LOGI(TAG, "token_set(%u characters)", (unsigned) strlen(v));
    if (v[0] != '\0' && strlen(v) < 8) {
        snprintf(err, errlen, "at least 8 characters");
        ESP_LOGW(TAG, "  refused: %s", err);
        return ESP_FAIL;
    }
    strlcpy(s_token, v, sizeof(s_token));
    ESP_LOGI(TAG, "  token %s", s_token[0] ? "set" : "cleared");
    return ESP_OK;
}

/* `reboot`: the page says the change waits for a restart. It restarts nothing
 * itself; reading the stored value at boot is the setting's own business. */
static bool s_usb_console;

static bool usb_console_get(void) { return s_usb_console; }

static esp_err_t usb_console_set(bool v, char *err, size_t errlen)
{
    (void) err; (void) errlen;
    ESP_LOGI(TAG, "usb_console_set(%s): takes effect after a restart",
             v ? "true" : "false");
    s_usb_console = v;
    return ESP_OK;
}

/* An action: a button that calls run(). It has no value, so there is no
 * getter, nothing saved and nothing to restore. Watch the serial console. */
static esp_err_t beep_run(char *err, size_t errlen)
{
    (void) err; (void) errlen;
    ESP_LOGI(TAG, "beep_run(): beep");
    return ESP_OK;
}

/* An action that fails, to show where its message goes: the page shows it
 * beside the button. */
static esp_err_t calibrate_run(char *err, size_t errlen)
{
    snprintf(err, errlen, "no sensor on this board");
    ESP_LOGW(TAG, "calibrate_run(): refused: %s", err);
    return ESP_FAIL;
}

/* `confirm`: the page asks this question first. Destructive only in name --
 * it logs and returns -- so you can press it as often as you like. */
static esp_err_t wipe_run(char *err, size_t errlen)
{
    (void) err; (void) errlen;
    ESP_LOGW(TAG, "wipe_run(): pretending to erase everything");
    return ESP_OK;
}

/* -- Readonly: values that report rather than configure -- */

static const char *built_get(void) { return __DATE__ " " __TIME__; }

static bool psram_get(void)
{
    return heap_caps_get_total_size(MALLOC_CAP_SPIRAM) > 0;
}

static long uptime_get(void) { return (long) (esp_timer_get_time() / 1000000); }

/*
 * The declarations. `group` is the tab, and tabs appear in the order their
 * first row does. `section` puts a heading inside a tab. `defval` is what
 * "Restore defaults" goes back to, written as the page would send it.
 *
 * Keys are what gets saved, so changing one loses its saved value. They are at
 * most 15 characters, NVS's limit, and contain no dot, which is reserved for
 * BitBang's own settings.
 *
 * Who may change what: a row is the owner link's unless it says `guest`.
 * Here the guest's are the ones a visitor can see land on the device page --
 * Enabled, Label, Alignment -- and Beep. A link that may not change a row
 * doesn't see it at all, so the share link's page is those four, plus the
 * Readonly tab, which every link sees. Open both links side by side to
 * compare.
 */
static const bitbang_setting_t TABLE[] = {
    /* -- Basics -- */
    {
        .key = "enabled", .type = BITBANG_SETTING_BOOL, .group = "Basics",
        .name = "Enabled", .defval = "true", .guest = true,
        .hint = "A bool: a getter and a setter. No section, so it sits above"
                " the headings. Dims the device page when off. guest = true:"
                " the share link may change it too.",
        .get_bool = enabled_get, .set_bool = enabled_set,
    },
    {
        .key = "quality", .type = BITBANG_SETTING_INT, .group = "Basics",
        .section = "Picture",
        .name = "Quality", .render = "slider",
        .min = 1, .max = 63, .step = 1, .defval = "12",
        .hint = "An int with min, max and render = slider. Eco mode on the"
                " Choices tab lowers its max to 20, through refine.",
        .get_int = quality_get, .set_int = quality_set,
        .refine = quality_refine,
    },
    {
        .key = "interval", .type = BITBANG_SETTING_INT, .group = "Basics",
        .section = "Picture",
        .name = "Interval", .unit = "ms",
        .min = 100, .max = 10000, .step = 100, .defval = "1000",
        .hint = "step = 100, and the setter rounds down: send 1150 and 1100"
                " comes back.",
        .get_int = interval_get, .set_int = interval_set,
    },
    {
        .key = "budget", .type = BITBANG_SETTING_INT, .group = "Basics",
        .section = "Limits",
        .name = "Budget", .unit = "bytes", .defval = "1048576",
        .hint = "An int with no range, so a plain number field. The setter"
                " refuses negative numbers.",
        .get_int = budget_get, .set_int = budget_set,
    },
    {
        .key = "label", .type = BITBANG_SETTING_STR, .group = "Basics",
        .section = "Limits",
        .name = "Label", .maxlen = 31, .defval = "tour", .guest = true,
        .hint = "A string with maxlen = 31. The setter refuses spaces with its"
                " own message. The device page's heading. guest = true.",
        .get_str = label_get, .set_str = label_set,
    },

    /* -- Conditional -- */
    {
        .key = "auto_gain", .type = BITBANG_SETTING_BOOL, .group = "Conditional",
        .name = "Automatic gain", .defval = "true",
        .hint = "Its setter calls bitbang_settings_invalidate, so the two rows"
                " below re-read when it changes.",
        .get_bool = auto_gain_get, .set_bool = auto_gain_set,
    },
    {
        .key = "gain", .type = BITBANG_SETTING_INT, .group = "Conditional",
        .name = "Gain", .render = "slider",
        .min = 0, .max = 30, .step = 1, .defval = "8",
        .hint = "refine disables this while automatic gain is on, and says"
                " why.",
        .get_int = gain_get, .set_int = gain_set,
        .refine = gain_refine,
    },
    {
        .key = "ceiling", .type = BITBANG_SETTING_INT, .group = "Conditional",
        .name = "Gain ceiling", .unit = "x",
        .min = 2, .max = 128, .step = 2, .defval = "16",
        .hint = "The opposite: refine disables this while automatic gain is"
                " off.",
        .get_int = ceiling_get, .set_int = ceiling_set,
        .refine = ceiling_refine,
    },

    /* -- Choices -- */
    {
        .key = "mode", .type = BITBANG_SETTING_ENUM, .group = "Choices",
        .name = "Mode", .choices = MODES, .defval = "balanced",
        .hint = "An enum, shown as a list. Eco narrows Quality on the Basics"
                " tab.",
        .get_str = mode_get, .set_str = mode_set,
    },
    {
        .key = "alignment", .type = BITBANG_SETTING_ENUM, .group = "Choices",
        .name = "Alignment", .choices = ALIGNMENTS, .render = "radio",
        .defval = "left", .guest = true,
        .hint = "The same type with render = radio. Aligns the device page's"
                " heading. guest = true.",
        .get_str = alignment_get, .set_str = alignment_set,
    },
    {
        .key = "preset", .type = BITBANG_SETTING_ENUM, .group = "Choices",
        .name = "Preset", .choices = PRESETS, .defval = "custom",
        .hint = "Its setter writes Quality, Interval and Alignment, then calls"
                " invalidate.",
        .get_str = preset_get, .set_str = preset_set,
    },

    /* -- Guarded -- */
    {
        .key = "api_token", .type = BITBANG_SETTING_STR, .group = "Guarded",
        .name = "API token", .maxlen = 63, .secret = true,
        .hint = "secret = true: the page masks it, and export skips it. At"
                " least 8 characters.",
        .get_str = token_get, .set_str = token_set,
    },
    {
        .key = "usb_console", .type = BITBANG_SETTING_BOOL, .group = "Guarded",
        .name = "Console on USB", .defval = "false", .reboot = true,
        .hint = "reboot = true: the page says the change waits for a restart."
                " Nothing restarts.",
        .get_bool = usb_console_get, .set_bool = usb_console_set,
    },
    {
        .key = "beep", .type = BITBANG_SETTING_ACTION, .group = "Guarded",
        .name = "Beep", .guest = true,
        .hint = "An action: a button that calls run(). Logs a line on the"
                " serial console. guest = true, so the share link may press"
                " it.",
        .run = beep_run,
    },
    {
        .key = "calibrate", .type = BITBANG_SETTING_ACTION, .group = "Guarded",
        .name = "Calibrate the sensor",
        .hint = "An action that always fails, to show where its message goes.",
        .run = calibrate_run,
    },
    {
        .key = "wipe", .type = BITBANG_SETTING_ACTION, .group = "Guarded",
        .name = "Erase everything",
        .confirm = "Erase every setting on this device?",
        .hint = "confirm asks first. It only logs; nothing is erased.",
        .run = wipe_run,
    },

    /* -- Readonly. No defaults on this tab, so it has no Restore defaults
     * button: the page offers one only where there is something to restore. */
    {
        .key = "built", .type = BITBANG_SETTING_STR, .group = "Readonly",
        .name = "Built", .get_str = built_get,
        .readonly = true, .ro_reason = "baked in at build time",
        .hint = "readonly, with ro_reason saying why.",
    },
    {
        .key = "psram", .type = BITBANG_SETTING_BOOL, .group = "Readonly",
        .name = "PSRAM present", .get_bool = psram_get,
        .readonly = true,
        .hint = "A readonly bool, shown as text rather than a checkbox.",
    },
    {
        .key = "uptime", .type = BITBANG_SETTING_INT, .group = "Readonly",
        .name = "Uptime", .unit = "s", .get_int = uptime_get,
        .readonly = true, .live = true,
        .hint = "live = true: the page re-reads it while you watch.",
    },
};

esp_err_t settings_table_register(void)
{
    /* INIT_DEFAULTS puts every setting with a defval into it at boot, unless a
     * value was saved; then the saved value is applied. Right for a table
     * whose values are its own variables. A table that is a window onto
     * hardware something else already set up wants INIT_AS_FOUND, which runs
     * no setter and takes what the getters report. */
    return bitbang_settings_register(TABLE, sizeof(TABLE) / sizeof(TABLE[0]),
                                     BITBANG_SETTINGS_INIT_DEFAULTS);
}
