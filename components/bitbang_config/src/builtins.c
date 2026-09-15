/*
 * BitBang's own settings. Everything here is real today -- nothing is
 * declared that a device cannot actually do, because a setting that renders
 * and then does nothing is worse than one that is missing.
 */
#include <string.h>
#include "esp_log.h"
#include "bitbang_config.h"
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
static const char *s_log_level = "error";

static const char *log_level_get(void) { return s_log_level; }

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
    esp_log_level_set("*", lvl);
    return ESP_OK;
}

/* -- identity, which is read-only by construction -- */

static const char *uid_get(void)    { return bitbang_identity_uid(); }
static const char *server_get(void) { return CONFIG_BITBANG_SERVER; }

static const bitbang_config_setting_t BUILTINS[] = {
    {
        .key = "uid", .type = BITBANG_CFG_STR, .group = "Device",
        .name = "Identity", .get_str = uid_get,
        .readonly = true,
        .ro_reason = "derived from the device's key",
    },
    {
        .key = "log_level", .type = BITBANG_CFG_ENUM, .group = "Logging",
        .choices = LOG_LEVELS,
        .get_str = log_level_get, .set_str = log_level_set,
    },
    {
        .key = "server", .type = BITBANG_CFG_STR, .group = "Network",
        .name = "Signaling server", .get_str = server_get,
        .readonly = true,
        .ro_reason = "set at build time",
    },
};

esp_err_t bitbang_config_register_builtins(void)
{
    return bitbang_config_register(BUILTINS,
                                   sizeof(BUILTINS) / sizeof(BUILTINS[0]));
}
