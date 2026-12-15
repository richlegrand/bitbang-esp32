/*
 * BitBang's own settings. Everything here is real today -- nothing is
 * declared that a device cannot actually do, because a setting that renders
 * and then does nothing is worse than one that is missing.
 */
#include <string.h>
#include "esp_log.h"
#include "bitbang_settings.h"
#include "bitbang_identity.h"
#include "bitbang_verify.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include <stdio.h>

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
    /* A ceiling only ever lowers a tag. Setting the tag to it outright made a
     * pin louder than the device when the global level was below it: on a
     * device booted at error, pinning a tag at warn turned its warnings back
     * on (2026-10-02). apply_pins already took the lower of the two. */
    esp_log_level_t lvl = (esp_log_level_t) ceiling < s_global_level
                              ? (esp_log_level_t) ceiling : s_global_level;

    if (at < s_pin_count) {
        s_pins[at].ceiling = ceiling;
        esp_log_level_set(tag, lvl);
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
    esp_log_level_set(tag, lvl);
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

/* -- what the device is and where it is, read-only by construction -- */

static const char *server_get(void) { return CONFIG_BITBANG_SERVER; }

/* The share link, whole, because that is the thing anyone actually wants to
 * copy. Only an owner sees the row (BB_ACCESS_CODES): this is where the owner
 * goes to let someone else in, and a guest has no use for a copy of their
 * own link (device-access.md, *One link at a time*). The owner link is never
 * on the page: the serial port and the installer have it. */
static const char *url_get(void)
{
    static char url[160];
    const char *code = bitbang_identity_access_code();      /* NULL while it's off */
    if (code == NULL) {
        return "";
    }
    snprintf(url, sizeof(url), "https://%s/%s#%s",
             CONFIG_BITBANG_SERVER, bitbang_identity_uid(), code);
    return url;
}

#if CONFIG_BITBANG_SHARE_LINK
/* The share link's switch, right under the link: owner-only, like everything
 * that decides who gets in. Off closes every session that came in on it and
 * refuses the share code until it's on again; the code itself is kept, so the
 * same link works again then. Saved, so it outlives a restart. */
static bool share_get(void)
{
    return bitbang_identity_share_on();
}

static esp_err_t share_set(bool on, char *err, size_t errlen)
{
    (void) err;
    (void) errlen;
    bool was = bitbang_identity_share_on();
    bitbang_identity_set_share(on);
    if (was && !on) {
        bitbang_verify_close_share_sessions();
    }
    return ESP_OK;
}
#endif

static void url_refine(bitbang_setting_view_t *v)
{
    if (!bitbang_identity_share_on()) {
        v->enabled = false;
#if CONFIG_BITBANG_SHARE_LINK
        v->why = "The share link is off";
#else
        v->why = "No share link in this build";
#endif
    }
}

/* Empty rather than "0.0.0.0" before there is one: a blank field reads as
 * "not yet", where an address that is not an address reads as a fault. */
static const char *ip_get(void)
{
    static char ip[16];
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t info;
    if (sta == NULL || esp_netif_get_ip_info(sta, &info) != ESP_OK ||
        info.ip.addr == 0) {
        return "";
    }
    snprintf(ip, sizeof(ip), IPSTR, IP2STR(&info.ip));
    return ip;
}

/* -- the Wi-Fi link, whoever brought it up -- */

/* Asked of the driver rather than of BitBang, so these answer the same on the
 * owned path and on an app's own network (device-wifi.md, *Who owns the
 * radio*). Three calls per declaration rather than one cached, because the
 * call is a copy out of the driver and the page asks every few seconds at
 * most -- not worth a cache that could disagree with itself. */
static const char *wifi_network_get(void)
{
    static char ssid[33];
    wifi_ap_record_t ap;
    esp_err_t err = esp_wifi_sta_get_ap_info(&ap);
    if (err == ESP_OK) {
        snprintf(ssid, sizeof(ssid), "%s", (const char *) ap.ssid);
        return ssid;
    }
    /* No driver, or no station interface: an Ethernet board, or an app that
     * runs the radio as an access point only. Different from a station that
     * is trying and hasn't got there, which is worth telling apart when the
     * question is why a device is unreachable. */
    if (err == ESP_ERR_WIFI_NOT_INIT || err == ESP_ERR_WIFI_CONN) {
        return "not on Wi-Fi";
    }
    return "not connected";
}

static long wifi_rssi_get(void)
{
    wifi_ap_record_t ap;
    return esp_wifi_sta_get_ap_info(&ap) == ESP_OK ? ap.rssi : 0;
}

static long wifi_channel_get(void)
{
    wifi_ap_record_t ap;
    return esp_wifi_sta_get_ap_info(&ap) == ESP_OK ? ap.primary : 0;
}

/* Signal and channel only mean something while associated. Hidden rather than
 * disabled: there is nothing to bring back by doing something on this page,
 * and a 0 dBm signal would read as a measurement. */
static void wifi_link_refine(bitbang_setting_view_t *v)
{
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK) {
        v->visible = false;
    }
}

/* Free of total, for the two pools that behave differently: internal is the
 * scarce one and is where a connection fails, PSRAM is megabytes and mostly
 * beside the point. Seeing them side by side is what says which is which.
 *
 * Two buffers alternated, because the declaration asks every getter for its
 * value while building one document, and a single static would have the
 * second row overwrite the first before either was read. */
static const char *mem_str(uint32_t caps)
{
    static char both[2][40];
    static int  which;
    which = !which;
    snprintf(both[which], sizeof(both[0]), "%u KB free of %u KB",
             (unsigned) (heap_caps_get_free_size(caps) / 1024),
             (unsigned) (heap_caps_get_total_size(caps) / 1024));
    return both[which];
}

static const char *mem_internal_get(void) { return mem_str(MALLOC_CAP_INTERNAL); }
static const char *mem_psram_get(void)    { return mem_str(MALLOC_CAP_SPIRAM); }

/* Time since boot, to the coarsest unit that still says something: seconds
 * only in the first minute, and no seconds once there are hours, since the
 * page refreshes it every few seconds and a ticking number is noise. */
static const char *uptime_get(void)
{
    static char buf[24];
    uint32_t s = (uint32_t) (esp_timer_get_time() / 1000000);
    uint32_t d = s / 86400, h = s / 3600 % 24, m = s / 60 % 60;
    if (d > 0) {
        snprintf(buf, sizeof(buf), "%u d %u h", (unsigned) d, (unsigned) h);
    } else if (h > 0) {
        snprintf(buf, sizeof(buf), "%u h %u min", (unsigned) h, (unsigned) m);
    } else if (m > 0) {
        snprintf(buf, sizeof(buf), "%u min", (unsigned) m);
    } else {
        snprintf(buf, sizeof(buf), "%u s", (unsigned) s);
    }
    return buf;
}

/* -- restart --
 *
 * For the settings that take effect only at one (.reboot), which every device
 * can have, so the button is every device's rather than each app's. Answered
 * first, then half a second for the answer to reach the browser, with every
 * setting written out before the chip goes down. */

static void restart_now(void *arg)
{
    (void) arg;
    bitbang_settings_flush();
    esp_restart();
}

static esp_err_t restart_run(char *err, size_t errlen)
{
    static esp_timer_handle_t t;
    if (t == NULL) {
        esp_timer_create_args_t a = { .callback = restart_now, .name = "bb_restart" };
        if (esp_timer_create(&a, &t) != ESP_OK) {
            snprintf(err, errlen, "no timer for it");
            return ESP_FAIL;
        }
    }
    ESP_LOGW("bitbang_settings", "restarting, as asked on the Device tab");
    /* A second press before it fires is the same restart, not an error. */
    if (!esp_timer_is_active(t)) {
        esp_timer_start_once(t, 500 * 1000);
    }
    return ESP_OK;
}

/* One tab. Logging and Network were tabs of their own holding a single row
 * each, which is a tab bar describing how the code is organized rather than
 * anything a reader came for.
 *
 * Every key is <protocol>.<key>, like any component's, so none can meet an
 * application's -- an app with a setting called `ip` or `url` would otherwise
 * find its own unreachable. `device.` for what describes the device, and
 * `console.` for the log level, which is the console's whatever tab it sits
 * in. */
static const bitbang_setting_t BUILTINS[] = {
    {
        .key = "device.url", .type = BITBANG_SETTING_STR, .group = "Device",
        .name = "Shareable link, no admin", .get_str = url_get, .refine = url_refine,
        /* A copy button beside it: being copied is what the row is for. */
        .render = "copy",
        .hint = "Lets someone use the device without changing it: no settings, "
                "console, restart or updates",
        .see = BB_ACCESS_CODES,
        .readonly = true,
    },
#if CONFIG_BITBANG_SHARE_LINK
    {
        .key = "device.share", .type = BITBANG_SETTING_BOOL, .group = "Device",
        .name = "Share link",
        .hint = "Off closes the sessions using it and refuses it until it's on again",
        .see = BB_ACCESS_CODES,
        .access = BB_ACCESS_CODES,
        .get_bool = share_get, .set_bool = share_set,
    },
#endif
    {
        .key = "device.ip", .type = BITBANG_SETTING_STR, .group = "Device",
        .name = "IP address", .get_str = ip_get,
        /* Empty until DHCP answers, and it moves when a roaming device
         * reassociates. Nobody writes it, so nothing bumps the version. */
        .readonly = true, .live = true,
    },
    {
        .key = "wifi.network", .type = BITBANG_SETTING_STR, .group = "Device",
        .name = "Wi-Fi network", .get_str = wifi_network_get,
        /* What is connected, not what is configured -- during an outage the
         * two differ, and this one is the answer to "why can't I reach it". */
        .readonly = true, .live = true,
    },
    {
        .key = "wifi.rssi", .type = BITBANG_SETTING_INT, .group = "Device",
        .name = "Signal", .unit = "dBm", .get_int = wifi_rssi_get,
        .refine = wifi_link_refine,
        /* The reason to leave the tab open while moving a board around. */
        .readonly = true, .live = true,
    },
    {
        .key = "wifi.channel", .type = BITBANG_SETTING_INT, .group = "Device",
        .name = "Channel", .get_int = wifi_channel_get,
        .refine = wifi_link_refine,
        /* Live too: a mesh moves a station between nodes on other channels. */
        .readonly = true, .live = true,
    },
    {
        .key = "device.server", .type = BITBANG_SETTING_STR, .group = "Device",
        .name = "Signaling server", .get_str = server_get,
        /* Not live: a build-time constant, the same for this image's life. */
        .readonly = true,
    },
    {
        .key = "device.uptime", .type = BITBANG_SETTING_STR, .group = "Device",
        .name = "Uptime", .get_str = uptime_get,
        /* Short after a restart nobody asked for: the first thing to look at
         * when a device seems to have forgotten something. */
        .readonly = true, .live = true,
    },
    {
        .key = "device.mem_internal", .type = BITBANG_SETTING_STR,
        .group = "Device",
        .name = "Internal RAM", .get_str = mem_internal_get,
        /* The reason anyone leaves this tab open. A frozen number here reads as
         * a device that stopped allocating rather than a page that stopped
         * asking, which is the worse of the two to be wrong about. */
        .readonly = true, .live = true,
    },
    {
        .key = "device.mem_psram", .type = BITBANG_SETTING_STR, .group = "Device",
        .name = "PSRAM", .get_str = mem_psram_get,
        .readonly = true, .live = true,
    },
    {
        .key = "device.restart", .type = BITBANG_SETTING_ACTION, .group = "Device",
        .name = "Restart",
        .confirm = "Restart the device now?",
        .done = "restarting...",
        .hint = "Applies the settings marked \"requires restart\"",
        .run = restart_run,
        /* Its own bit, so an app can make a link that may restart the board
         * and not reflash it. */
        .access = BB_ACCESS_RESTART,
    },
    {
        .key = "console.log_level", .type = BITBANG_SETTING_ENUM,
        .group = "Device",
        .name = "Log level", .choices = LOG_LEVELS,
        /* Rendered on the console, beside the log it changes, rather than on
         * the Device tab. With it gone from there the tab is all readonly, so
         * the page offers no "Restore defaults" on it -- it offers one only
         * where there is something to restore. The group stays, because a
         * reset or an export still finds it by group. Without the console
         * built in there is no such panel, so it goes back to the Device tab,
         * where it still sets what the serial port shows. */
#if CONFIG_BITBANG_CONSOLE
        .panel = "console",
#else
        .panel = NULL,
#endif
        /* The only builtin with a default, because it is the only one here that
         * can be written -- a readonly value has nothing to go back to. */
        .defval = LOG_DEFAULT_NAME,
        .get_str = log_level_get, .set_str = log_level_set,
    },
};

esp_err_t bitbang_settings_register_builtins(void)
{
    /* AS_FOUND, and the one writable builtin is the reason. The log level's
     * setter calls esp_log_level_set("*", ...), which overwrites every per-tag
     * level -- including the ceilings bitbang_settings_log_pin installs to keep
     * a chatty component quiet. Applying its default at startup would undo them
     * on a device that had asked for nothing. Everything else in this table is
     * readonly and unaffected either way. */
    return bitbang_settings_register_component(BUILTINS,
                                             sizeof(BUILTINS) / sizeof(BUILTINS[0]),
                                             BITBANG_SETTINGS_INIT_AS_FOUND);
}
