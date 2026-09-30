/*
 * Every element of the settings vocabulary, declared once.
 *
 * This is the whole point of the example: a device whose settings page is the
 * renderer's test surface. Open the settings meta-page against it and every
 * widget, flag and refusal path the wire format can express is on screen at
 * the same time.
 *
 * It lives in an example of its own rather than inside a working sketch,
 * because there is one settings page per device. A comprehensive table bolted
 * into the camera would put a tab of inert controls next to that device's real
 * ones, on the same page, with nothing distinguishing them -- and the camera
 * example is what someone copies to start their own. This device has no
 * camera and nothing to stream, so nothing here is pretending.
 *
 * Every value is backed by a plain variable and admits it. Nothing reaches
 * hardware. What is being tested is the declaration, the widget, the write
 * path and the reply -- not what any of these would control.
 *
 * It replaces a Python script in the server repo that stood in for a device
 * and answered /__bitbang/settings by hand. That was a second implementation
 * of this protocol that nobody flashed, so it drifted: by the end it was
 * declaring settings the firmware had renamed and tabs it no longer had.
 * A declaration comes from a device. This is the device.
 */
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "bitbang_settings.h"

static const char *TAG = "settings_table";

/* A refine hook reads across sections by nature -- what makes a setting
 * conditional is another setting -- so the state it consults is often declared
 * further down. Forward-declared through its getter rather than by hoisting the
 * variable, which would put `mode`'s storage a hundred lines from the two
 * functions that own it. */
static const char *mode_get(void);

/* -- Basics: the four types with a widget, and their modifiers -- */

static bool s_enabled = true;

static bool enabled_get(void) { return s_enabled; }

static esp_err_t enabled_set(bool v, char *err, size_t errlen)
{
    (void) err; (void) errlen;
    s_enabled = v;
    return ESP_OK;
}

static long s_quality = 12;

static long quality_get(void) { return s_quality; }

static esp_err_t quality_set(long v, char *err, size_t errlen)
{
    (void) err; (void) errlen;
    s_quality = v;   /* step is 1, so nothing to quantize */
    return ESP_OK;
}

/* The case a `depends` field could not express at any length, and the reason
 * refine is a hook rather than a pair of declarative fields: a range moving
 * under an enum. This is the camera's framesize narrowing quality, which is
 * what the removed `reload` fields were reaching for and could not reach,
 * because a fixed field on a static declaration cannot say "sometimes".
 *
 * dispatch_value validates against this same narrowed range, so 40 is refused
 * in eco mode rather than accepted after being announced as impossible. */
#define ECO_QUALITY_MAX 20

static void quality_refine(bitbang_setting_view_t *v)
{
    if (strcmp(mode_get(), "eco") == 0) {
        v->max = ECO_QUALITY_MAX;
        v->unit = "eco";
    }
}

static long s_interval = 1000;

static long interval_get(void) { return s_interval; }

/* Quantizes rather than refusing, and the reply carries what was stored. The
 * page shows what came back rather than what it sent, so a slider dragged to
 * 1150 lands on 1100 and says so. `step` already told the caller this is
 * coarse; rejecting would be pedantry. */
static esp_err_t interval_set(long v, char *err, size_t errlen)
{
    (void) err; (void) errlen;
    s_interval = (v / 100) * 100;
    if (s_interval < 100) {
        s_interval = 100;
    }
    return ESP_OK;
}

/* An int with no range at all: min, max and step left zero. describe() then
 * sends no min/max, and the page has to render a bare number field rather than
 * a slider it cannot bound. Nothing else on any device covers this. */
static long s_budget = 1048576;

static long budget_get(void) { return s_budget; }

static esp_err_t budget_set(long v, char *err, size_t errlen)
{
    if (v < 0) {
        snprintf(err, errlen, "a budget cannot be negative");
        return ESP_FAIL;
    }
    s_budget = v;
    return ESP_OK;
}

static char s_label[32] = "demo";

static const char *label_get(void) { return s_label; }

/* maxlen is checked by the registry before this runs, so what is left is this
 * device's own rule. The message is the whole guidance a caller gets -- there
 * is no pattern in the declaration for a page to have checked first. */
static esp_err_t label_set(const char *v, char *err, size_t errlen)
{
    if (v[0] == '\0') {
        snprintf(err, errlen, "a label cannot be empty");
        return ESP_FAIL;
    }
    if (strchr(v, ' ') != NULL) {
        snprintf(err, errlen, "no spaces -- try a dash");
        return ESP_FAIL;
    }
    strlcpy(s_label, v, sizeof(s_label));
    return ESP_OK;
}

/* -- Conditional: a setting that turns another one off -- */

/* The pattern the camera's hand-written panel implements four times over: a
 * manual control is meaningless while its automatic counterpart is on. Nothing
 * on any device declared it until now, and the camera's version hides the
 * dependent control, which leaves someone hunting for a slider that was there a
 * moment ago. Disabled with the reason beside it says more.
 *
 * The condition lives in one place and answers twice: describe() sends
 * `en:false` and `why`, and dispatch_value refuses a write with the same
 * sentence -- so a page that has not polled since `auto_gain` went on gets an
 * explanation rather than a control that silently does nothing. */
static bool s_auto_gain = true;

static bool auto_gain_get(void) { return s_auto_gain; }

static esp_err_t auto_gain_set(bool v, char *err, size_t errlen)
{
    (void) err; (void) errlen;
    s_auto_gain = v;
    /* The rows that just changed are not this one, and the page has no way to
     * know which. NULL rather than a group because `ceiling` is on this tab and
     * `gain` is too -- but a hook can span tabs and a group would miss it. */
    bitbang_settings_invalidate(NULL);
    return ESP_OK;
}

static long s_gain = 8;

static long gain_get(void) { return s_gain; }

static esp_err_t gain_set(long v, char *err, size_t errlen)
{
    (void) err; (void) errlen;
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

/* The other polarity, which is the half a naive `depends` field gets wrong. A
 * ceiling *for* automatic gain is meaningful only while automatic gain is on --
 * it is a parameter of the mode, not an alternative to it. The camera's panel
 * has two of each and the comment above it describes only one. */
static long s_ceiling = 16;

static long ceiling_get(void) { return s_ceiling; }

static esp_err_t ceiling_set(long v, char *err, size_t errlen)
{
    (void) err; (void) errlen;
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

/* -- Choices: enum both ways, and a setter that moves its siblings -- */

static const char *const MODES[] = { "eco", "balanced", "turbo", NULL };

static char s_mode[16] = "balanced";

static const char *mode_get(void) { return s_mode; }

static esp_err_t mode_set(const char *v, char *err, size_t errlen)
{
    (void) err; (void) errlen;   /* the registry already checked the choices */
    strlcpy(s_mode, v, sizeof(s_mode));

    /* Narrowing a range leaves whatever was already there possibly outside it.
     * The declaration would then say max 20 next to a value of 50, and the page
     * would render a slider pinned at its end showing a number it cannot
     * produce. Clamping here is the owner's job: refine reports what is true,
     * it does not enforce it on values that were legal when they were set. */
    if (strcmp(s_mode, "eco") == 0 && s_quality > ECO_QUALITY_MAX) {
        s_quality = ECO_QUALITY_MAX;
    }

    /* quality's range and value both just moved, and it is on another tab. */
    bitbang_settings_invalidate(NULL);
    return ESP_OK;
}

/* The same type, rendered as radios instead of a select. The only difference
 * is `render`, which is the point: a renderer that ignored the hint fell
 * through to a select here and looked correct while doing it. */
static const char *const ALIGNMENTS[] = { "left", "center", "right", NULL };

static char s_alignment[16] = "center";

static const char *alignment_get(void) { return s_alignment; }

static esp_err_t alignment_set(const char *v, char *err, size_t errlen)
{
    (void) err; (void) errlen;
    strlcpy(s_alignment, v, sizeof(s_alignment));
    return ESP_OK;
}

/* The invalidate case, which nothing else declares anywhere.
 *
 * Choosing a preset writes three other settings, two of them on another tab.
 * Without the invalidate call the page would show the preset changing and the
 * settings it moved still holding their old values, until something else made
 * it refetch. */
static const char *const PRESETS[] = { "custom", "portrait", "landscape", NULL };

static char s_preset[16] = "custom";

static const char *preset_get(void) { return s_preset; }

static esp_err_t preset_set(const char *v, char *err, size_t errlen)
{
    (void) err; (void) errlen;
    strlcpy(s_preset, v, sizeof(s_preset));

    if (strcmp(v, "portrait") == 0) {
        s_quality = 8;
        s_interval = 2000;
        strlcpy(s_alignment, "center", sizeof(s_alignment));
    } else if (strcmp(v, "landscape") == 0) {
        s_quality = 20;
        s_interval = 500;
        strlcpy(s_alignment, "left", sizeof(s_alignment));
    } else {
        return ESP_OK;              /* "custom" moves nothing */
    }

    /* NULL rather than a group name, because the settings this moved are on
     * two different tabs -- quality and interval are Basics, alignment is
     * Choices. A group would refresh one and leave the other stale. */
    bitbang_settings_invalidate(NULL);
    return ESP_OK;
}

/* -- Guarded: the flags that change what a page is allowed to do -- */

/* A secret's value never leaves the device. The declaration carries `secret`
 * and `set` -- whether there is one -- and no value, which is what lets a page
 * say "leave blank to keep" instead of showing an empty box that reads as
 * unconfigured. Export leaves it out entirely, so a round trip through a
 * backup file cannot restore it. */
static char s_token[64];

static const char *token_get(void) { return s_token; }

static esp_err_t token_set(const char *v, char *err, size_t errlen)
{
    if (v[0] != '\0' && strlen(v) < 8) {
        snprintf(err, errlen, "at least 8 characters");
        return ESP_FAIL;
    }
    strlcpy(s_token, v, sizeof(s_token));
    ESP_LOGI(TAG, "token %s", s_token[0] ? "set" : "cleared");
    return ESP_OK;
}

/* `reboot` does not restart anything. It tells the page this write will not
 * take effect until the device restarts, so it can say so next to the row
 * rather than leaving someone to wonder why nothing happened. */
static bool s_usb_console;

static bool usb_console_get(void) { return s_usb_console; }

static esp_err_t usb_console_set(bool v, char *err, size_t errlen)
{
    (void) err; (void) errlen;
    s_usb_console = v;
    return ESP_OK;
}

static esp_err_t beep_run(char *err, size_t errlen)
{
    (void) err; (void) errlen;
    ESP_LOGI(TAG, "beep");
    return ESP_OK;
}

/* An action the page must ask about first. Destructive here only in the
 * telling -- it logs and returns -- because an example that really erased
 * something would be tiresome to test twice. */
static esp_err_t wipe_run(char *err, size_t errlen)
{
    (void) err; (void) errlen;
    ESP_LOGW(TAG, "wipe: pretending to erase everything");
    return ESP_OK;
}

/* One that refuses, so the error path has a row of its own. A verb's failure
 * has nowhere to go but the reply, and a page that only ever saw actions
 * succeed would not be showing it. */
static esp_err_t calibrate_run(char *err, size_t errlen)
{
    snprintf(err, errlen, "no sensor on this board");
    return ESP_FAIL;
}

/* -- Readonly: values that report rather than configure -- */

static const char *built_get(void) { return __DATE__ " " __TIME__; }

/* A readonly bool. Rendered as a value, not as a disabled checkbox -- this is
 * the row that used to display the literal string "false". */
static bool psram_get(void) { return true; }

static long uptime_get(void) { return (long) (esp_timer_get_time() / 1000000); }

/*
 * Four tabs, because `group` is the tab label and the tab bar itself is worth
 * exercising -- a single group renders no bar at all.
 *
 * Readonly is deliberately a tab with no defaults on it. The page offers
 * "Restore defaults" only where there is something to restore, and a tab of
 * pure readings is the case that proves it: a button there would do nothing
 * and should not be present to press.
 *
 * Defaults repeat the initializers above, which is what a real table wants --
 * what reset goes back to and what the variable starts as are the same claim.
 * Declared as text because a static table cannot hold a parsed value, and read
 * back through the same dispatch as any other write, so a default outside its
 * own range is refused rather than quietly applied.
 */
static const bitbang_setting_t TABLE[] = {
    /* -- Basics, which also carries the section headings --
     *
     * Three cases on one tab, which is the only way to see that they compose:
     * `enabled` declares no section and so sits above any heading, then Picture
     * and Limits take two rows each. A tab with no sections anywhere renders as
     * it always did, which is every other tab here. */
    {
        .key = "enabled", .type = BITBANG_SETTING_BOOL, .group = "Basics",
        .name = "Enabled", .defval = "true",
        .get_bool = enabled_get, .set_bool = enabled_set,
    },
    {
        .key = "quality", .type = BITBANG_SETTING_INT, .group = "Basics",
        .section = "Picture",
        .name = "Quality", .render = "slider",
        .min = 1, .max = 63, .step = 1, .defval = "12",
        .get_int = quality_get, .set_int = quality_set,
        /* Its maximum depends on the mode over on Choices. */
        .refine = quality_refine,
    },
    {
        .key = "interval", .type = BITBANG_SETTING_INT, .group = "Basics",
        .section = "Picture",
        .name = "Interval", .unit = "ms",
        .min = 100, .max = 10000, .step = 100, .defval = "1000",
        .get_int = interval_get, .set_int = interval_set,
    },
    {
        .key = "budget", .type = BITBANG_SETTING_INT, .group = "Basics",
        .section = "Limits",
        .name = "Budget", .unit = "bytes", .defval = "1048576",
        .get_int = budget_get, .set_int = budget_set,
    },
    {
        .key = "label", .type = BITBANG_SETTING_STR, .group = "Basics",
        .section = "Limits",
        .name = "Label", .maxlen = 31, .defval = "demo",
        .get_str = label_get, .set_str = label_set,
    },

    /* -- Conditional: the two polarities, on one tab so both are on screen -- */
    {
        .key = "auto_gain", .type = BITBANG_SETTING_BOOL, .group = "Conditional",
        .name = "Automatic gain", .defval = "true",
        .get_bool = auto_gain_get, .set_bool = auto_gain_set,
    },
    {
        .key = "gain", .type = BITBANG_SETTING_INT, .group = "Conditional",
        .name = "Gain", .render = "slider",
        .min = 0, .max = 30, .step = 1, .defval = "8",
        .get_int = gain_get, .set_int = gain_set,
        /* Off while automatic gain is on: a manual alternative to the mode. */
        .refine = gain_refine,
    },
    {
        .key = "ceiling", .type = BITBANG_SETTING_INT, .group = "Conditional",
        .name = "Gain ceiling", .unit = "x",
        .min = 2, .max = 128, .step = 2, .defval = "16",
        .get_int = ceiling_get, .set_int = ceiling_set,
        /* On only while automatic gain is on: a parameter of the mode. The
         * opposite polarity to `gain`, which is the pair worth seeing together
         * -- a dependency field without a direction gets one of them wrong. */
        .refine = ceiling_refine,
    },

    /* -- Choices -- */
    {
        .key = "mode", .type = BITBANG_SETTING_ENUM, .group = "Choices",
        .name = "Mode", .choices = MODES, .defval = "balanced",
        .get_str = mode_get, .set_str = mode_set,
    },
    {
        .key = "alignment", .type = BITBANG_SETTING_ENUM, .group = "Choices",
        .name = "Alignment", .choices = ALIGNMENTS, .render = "radio",
        .defval = "center",
        .get_str = alignment_get, .set_str = alignment_set,
    },
    {
        .key = "preset", .type = BITBANG_SETTING_ENUM, .group = "Choices",
        .name = "Preset", .choices = PRESETS, .defval = "custom",
        .get_str = preset_get, .set_str = preset_set,
    },

    /* -- Guarded -- */
    {
        .key = "api_token", .type = BITBANG_SETTING_STR, .group = "Guarded",
        .name = "API token", .maxlen = 63, .secret = true,
        .get_str = token_get, .set_str = token_set,
    },
    {
        .key = "usb_console", .type = BITBANG_SETTING_BOOL, .group = "Guarded",
        .name = "Console on USB", .defval = "false", .reboot = true,
        .get_bool = usb_console_get, .set_bool = usb_console_set,
    },
    {
        .key = "beep", .type = BITBANG_SETTING_ACTION, .group = "Guarded",
        .name = "Beep",
        .run = beep_run,
    },
    {
        .key = "calibrate", .type = BITBANG_SETTING_ACTION, .group = "Guarded",
        .name = "Calibrate the sensor",
        .run = calibrate_run,
    },
    {
        .key = "wipe", .type = BITBANG_SETTING_ACTION, .group = "Guarded",
        .name = "Erase everything",
        .confirm = "Erase every setting on this device?",
        .run = wipe_run,
    },

    /* -- Readonly -- */
    {
        .key = "built", .type = BITBANG_SETTING_STR, .group = "Readonly",
        .name = "Built", .get_str = built_get,
        .readonly = true, .ro_reason = "baked in at build time",
    },
    {
        .key = "psram", .type = BITBANG_SETTING_BOOL, .group = "Readonly",
        .name = "PSRAM present", .get_bool = psram_get,
        .readonly = true,
    },
    {
        .key = "uptime", .type = BITBANG_SETTING_INT, .group = "Readonly",
        .name = "Uptime", .unit = "s", .get_int = uptime_get,
        /* The clearest test of `live` there is: if the page is honoring it,
         * this counts up while you watch, and if it is not, it sits still. No
         * other row on any device says so as plainly. */
        .readonly = true, .live = true,
    },
};

esp_err_t settings_table_register(void)
{
    /* INIT_DEFAULTS, because these settings back nothing but their own static
       variables -- there is no hardware whose state could be a better authority
       than the declaration. It also means the example shows the mode a table
       usually wants, which is part of what an example is for. */
    return bitbang_settings_register(TABLE, sizeof(TABLE) / sizeof(TABLE[0]),
                                     BITBANG_SETTINGS_INIT_DEFAULTS);
}
