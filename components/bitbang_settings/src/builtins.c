/*
 * BitBang's own settings. Everything here is real today -- nothing is
 * declared that a device cannot actually do, because a setting that renders
 * and then does nothing is worse than one that is missing.
 */
#include <string.h>
#include "esp_log.h"
#include "bitbang_settings.h"
#include "bitbang_identity.h"

/* -- log level -- */

/* The runtime level, which is not the compiled one. Anything above
 * CONFIG_LOG_MAXIMUM_LEVEL was discarded when its translation unit was built
 * and cannot be turned back on here; raising this only unmasks what is
 * already in the image. On the Arduino package that ceiling is ERROR for the
 * precompiled libraries, so this moves the sketch's own logging and not the
 * stack's. */
static const char *const LOG_LEVELS[] = {
    "none", "error", "warn", "info", "debug", "verbose", NULL
};
/* The level the device actually boots at, not a guess.
 *
 * This said "error" while CONFIG_LOG_DEFAULT_LEVEL is info on this build, so
 * the page reported a level the device was not at -- and a declaration whose
 * value is wrong is worse than one that is missing, because nothing looks
 * broken. The indices line up with esp_log_level_t by construction. */
#define LOG_DEFAULT_NAME \
    (CONFIG_LOG_DEFAULT_LEVEL < (int)(sizeof(LOG_LEVELS)/sizeof(LOG_LEVELS[0])) - 1 \
        ? LOG_LEVELS[CONFIG_LOG_DEFAULT_LEVEL] : "error")

static const char *s_log_level = LOG_DEFAULT_NAME;

/* The global level as a number, kept beside the name because unpinning has to
 * hand a tag back to it and cannot get there from a string. */
static esp_log_level_t s_global_level = (esp_log_level_t) CONFIG_LOG_DEFAULT_LEVEL;

static const char *log_level_get(void) { return s_log_level; }

/* Tags held below the global level. Small and fixed: a device has a handful of
 * components worth silencing, and a growable list would outlive its usefulness
 * the moment someone pinned a tag from a task. */
#define MAX_PINS 8
static struct { const char *tag; int ceiling; } s_pins[MAX_PINS];
static size_t s_pin_count;

/* Matched by string rather than pointer. Tags are literals in practice, but a
 * caller that builds one has every right to expect the same name to mean the
 * same pin. */
static size_t find_pin(const char *tag)
{
    for (size_t i = 0; i < s_pin_count; i++) {
        if (strcmp(s_pins[i].tag, tag) == 0) {
            return i;
        }
    }
    return s_pin_count;
}

static void apply_pins(esp_log_level_t global)
{
    for (size_t i = 0; i < s_pin_count; i++) {
        int lvl = (int) global;
        if (lvl > s_pins[i].ceiling) {
            lvl = s_pins[i].ceiling;
        }
        esp_log_level_set(s_pins[i].tag, (esp_log_level_t) lvl);
    }
}

esp_err_t bitbang_settings_log_pin(const char *tag, int ceiling)
{
    if (tag == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    size_t at = find_pin(tag);

    /* Negative lifts the pin and hands the tag back to the global level.
     * Without this a caller that quietens something for a while has no way to
     * stop: re-pinning at the old ceiling would leave the tag capped there
     * forever, unable to follow the level someone picks on the config page. */
    if (ceiling < 0) {
        if (at == s_pin_count) {
            return ESP_ERR_NOT_FOUND;
        }
        s_pins[at] = s_pins[s_pin_count - 1];
        s_pin_count--;
        esp_log_level_set(tag, s_global_level);
        return ESP_OK;
    }

    /* Re-pinning a tag moves its ceiling rather than adding a second entry.
     * Appending would spend a slot per call and start failing on the ninth,
     * which turns a pin taken and released around some operation into a
     * component that stops working after eight of them. */
    if (at < s_pin_count) {
        s_pins[at].ceiling = ceiling;
        esp_log_level_set(tag, (esp_log_level_t) ceiling);
        return ESP_OK;
    }

    if (s_pin_count >= MAX_PINS) {
        return ESP_ERR_NO_MEM;
    }
    /* The tag is kept by reference: these are string literals in practice,
     * and copying would put a second authority on the heap for no gain. */
    s_pins[s_pin_count].tag = tag;
    s_pins[s_pin_count].ceiling = ceiling;
    s_pin_count++;
    esp_log_level_set(tag, (esp_log_level_t) ceiling);
    return ESP_OK;
}

static esp_err_t log_level_set(const char *v, char *err, size_t errlen)
{
    (void) err; (void) errlen;
    esp_log_level_t lvl = ESP_LOG_ERROR;
    for (int i = 0; LOG_LEVELS[i]; i++) {
        if (strcmp(LOG_LEVELS[i], v) == 0) {
            lvl = (esp_log_level_t) i;
            s_log_level = LOG_LEVELS[i];
            break;
        }
    }
    s_global_level = lvl;
    esp_log_level_set("*", lvl);
    /* After the wildcard, never before: "*" overwrites every per-tag level. */
    apply_pins(lvl);
    return ESP_OK;
}

/* -- identity, which is read-only by construction -- */

static const char *uid_get(void)    { return bitbang_identity_uid(); }
static const char *server_get(void) { return CONFIG_BITBANG_SERVER; }

static const bitbang_setting_t BUILTINS[] = {
    {
        .key = "uid", .type = BITBANG_SETTING_STR, .group = "Device",
        .name = "Identity", .get_str = uid_get,
        .readonly = true,
        .ro_reason = "derived from the device's key",
    },
    {
        .key = "log_level", .type = BITBANG_SETTING_ENUM, .group = "Logging",
        .choices = LOG_LEVELS,
        .get_str = log_level_get, .set_str = log_level_set,
    },
    {
        .key = "server", .type = BITBANG_SETTING_STR, .group = "Network",
        .name = "Signaling server", .get_str = server_get,
        .readonly = true,
        .ro_reason = "set at build time",
    },
};

esp_err_t bitbang_settings_register_builtins(void)
{
    return bitbang_settings_register(BUILTINS,
                                   sizeof(BUILTINS) / sizeof(BUILTINS[0]));
}
