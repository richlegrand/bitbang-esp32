/*
 * BitBang's own settings on a device -- log level, console, OTA -- declared by
 * the device and rendered by whatever is asking.
 *
 * The device sends what it has. Nothing on the other end remembers a key
 * between requests, so a firmware that adds a choice, widens a range, renames
 * a label or drops a setting entirely just sends its current declaration and
 * the renderer follows. There is no version negotiation and no migration.
 *
 * This is BitBang's settings, not the application's. A sketch's own
 * parameters -- a camera's framesize, a motor's trim -- stay on the sketch's
 * own page, because only the sketch knows they exist.
 *
 * See device-config.md for the wire format and the reasoning.
 */
#ifndef BITBANG_SETTINGS_H
#define BITBANG_SETTINGS_H

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The path this answers on. Everything under /__bitbang/ belongs to BitBang;
 * every other path goes to the application untouched. */
#define BITBANG_SETTINGS_PATH "/__bitbang/settings"

typedef enum {
    BITBANG_SETTING_BOOL,
    BITBANG_SETTING_INT,
    BITBANG_SETTING_ENUM,   /* values are strings, never the underlying number */
    BITBANG_SETTING_STR,
    BITBANG_SETTING_ACTION, /* a verb: no value, no range */
} bitbang_setting_type_t;

/* Setters report why they refused, because for a string that message is the
 * only guidance a caller gets -- there is no pattern in the declaration to
 * check against first. "expected a hostname, no spaces or scheme" earns its
 * bytes; "invalid" sends someone back to guess again. */
#define BITBANG_SETTINGS_ERR_MAX 96

typedef struct bitbang_setting {
    const char *key;            /* names the setting in requests; never shown */
    bitbang_setting_type_t type;
    const char *group;          /* tab label, used verbatim */
    const char *name;           /* NULL: derived from key, '_' to ' ', capitalized */
    const char *unit;           /* "bytes", "hours" -- shown beside the value */
    const char *render;         /* "slider", "radio"; NULL for the type default */
    const char *confirm;        /* ACTION: the question to ask first */

    long min, max, step;        /* INT. All zero means unbounded */
    const char *const *choices; /* ENUM, NULL-terminated */
    int maxlen;                 /* STR */

    bool secret;                /* STR: never send the value back */
    bool reboot;                /* takes effect after a restart */
    bool readonly;              /* not editable; ro_reason says why */
    const char *ro_reason;

    /* Exactly one pair is used, chosen by type. A NULL setter means the
     * setting is readonly whatever `readonly` says -- the two cannot
     * disagree because the absent function is the authority. */
    bool        (*get_bool)(void);
    esp_err_t   (*set_bool)(bool v, char *err, size_t errlen);
    long        (*get_int)(void);
    esp_err_t   (*set_int)(long v, char *err, size_t errlen);
    const char *(*get_str)(void);   /* ENUM and STR */
    esp_err_t   (*set_str)(const char *v, char *err, size_t errlen);
    esp_err_t   (*run)(char *err, size_t errlen);  /* ACTION */

    /* Set by a setter that changed what other settings are, so the reply
     * carries "reload". Naming a group re-renders only that tab; use NULL for
     * the whole declaration, and NULL is also right whenever a setting moved
     * between tabs or a tab appeared. */
    const char *reload_group;
    bool reload;
} bitbang_setting_t;

/* Register a table. The table must outlive the call -- it is kept by
 * reference, not copied, because these are static in practice and copying
 * would put a second authority on the heap. Tables register in order and
 * render in order, which is how tab order is decided. */
esp_err_t bitbang_settings_register(const bitbang_setting_t *settings,
                                  size_t count);

/* Hold a tag at or below `ceiling`, and keep it there when the log level
 * setting later raises everything.
 *
 * esp_log_level_set("*", ...) overwrites every per-tag level, so a component
 * deliberately quietened at boot comes roaring back the first time someone
 * picks a higher level on the config page. That is not only noise: kvs_webrtc
 * logs two lines per data-channel message, which was measured at a 14.2 ms
 * average frame gap on a 115200 console -- most of the time a 40 KB image took
 * to send.
 *
 * Applied immediately, and re-applied after every later change. */
esp_err_t bitbang_settings_log_pin(const char *tag, int ceiling);

/* BitBang's own: log level, identity, signaling server. Call once at init. */
esp_err_t bitbang_settings_register_builtins(void);

/* Answer a request. `query` is what followed '?', or NULL. `body` is the
 * request body for POST. On return *status is the HTTP status and the value
 * is a malloc'd JSON document the caller frees; NULL means out of memory. */
char *bitbang_settings_handle(const char *method, const char *query,
                            const char *body, size_t body_len, int *status);

#ifdef __cplusplus
}
#endif
#endif /* BITBANG_SETTINGS_H */
